#include "core/InputManager.hpp"
#include "core/FilterClipboard.hpp"
#include "core/I18n.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/ObsCompat.hpp"
#include "core/PlaylistController.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"

#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEvent>
#include <QKeyEvent>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QWidget>

#include <algorithm>
#include <cstring>

namespace {

constexpr const char *kSaveRootKey = "inputswitcher_inputs";
constexpr const char *kCategoriesKeyLegacy = "categories";
constexpr const char *kCategoriesKeyV2 = "categories_v2";
constexpr const char *kInputOrderKey = "input_order";
constexpr const char *kTagColorsKey = "tag_colors";
constexpr const char *kCollapsedInputsKey = "collapsed_inputs";
constexpr const char *kVirtualInputsKey = "virtual_inputs";
constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kCustomCategoriesKey = "categories/customList";
constexpr int kSaveDebounceMs = 400;

bool s_earlySaveRegistered = false;
InputManager *s_activeInputManager = nullptr;
QByteArray s_pendingLoadedJson;

QString currentObsCollectionName()
{
    char *raw = obs_frontend_get_current_scene_collection();
    const QString col = (raw && *raw) ? QString::fromUtf8(raw) : QStringLiteral("default");
    if (raw) {
        bfree(raw);
    }
    return col;
}

QString currentObsCollectionKey()
{
    return obs_inputswitcher::hashCollectionKeySha256(currentObsCollectionName());
}

QString legacyObsCollectionKey()
{
    return QString::fromLatin1(currentObsCollectionName().toUtf8().toHex());
}

struct PrimaryItemSearch {
    OBSSceneItem firstItem;
    OBSSceneItem firstVisibleItem;
};

OBSSceneItem findPrimarySceneItem(obs_scene_t *scene)
{
    if (!scene) {
        return {};
    }

    PrimaryItemSearch ctx;
    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("InputManager::findPrimarySceneItem", true, [&]() {
            if (!item) {
                return true;
            }
            auto *search = static_cast<PrimaryItemSearch *>(param);
            if (!search->firstItem) {
                search->firstItem = item;
            }
            if (!search->firstVisibleItem && obs_sceneitem_visible(item)) {
                search->firstVisibleItem = item;
                return false;
            }
            return true;
        });
    };

    obs_scene_enum_items(scene, enumCb, &ctx);
    return ctx.firstVisibleItem ? ctx.firstVisibleItem : ctx.firstItem;
}

obs_source_t *unwrapLeafPrimarySource(obs_source_t *sceneOrSource, int depth = 0)
{
    if (!sceneOrSource || depth >= 4) {
        return sceneOrSource;
    }
    obs_scene_t *sc = obs_scene_from_source(sceneOrSource);
    if (!sc) {
        return sceneOrSource;
    }
    OBSSceneItem primary = findPrimarySceneItem(sc);
    obs_source_t *inner = primary ? obs_sceneitem_get_source(primary) : nullptr;
    if (!inner || inner == sceneOrSource) {
        return nullptr;
    }
    if (obs_scene_from_source(inner)) {
        return unwrapLeafPrimarySource(inner, depth + 1);
    }
    return inner;
}

bool shouldScaleInnerOnCreate(const QString &typeId, const QString &catId)
{
    if (catId == QLatin1String(InputManager::kCatCamera) ||
        catId == QLatin1String(InputManager::kCatMedia)) {
        return true;
    }
    return typeId.contains(QStringLiteral("browser")) ||
           typeId.contains(QStringLiteral("color_source"));
}

QString legacyCategoryIdFromInt(int raw)
{
    switch (raw) {
    case 1:
        return QString::fromLatin1(InputManager::kCatCamera);
    case 2:
        return QString::fromLatin1(InputManager::kCatMedia);
    case 3:
        return QString::fromLatin1(InputManager::kCatGraphics);
    case 4:
        return QString::fromLatin1(InputManager::kCatAudio);
    default:
        return {};
    }
}

struct SceneSummaryScan {
    OBSSceneItem firstItem;
    OBSSceneItem firstVisibleItem;
    bool hasVideo = false;
    bool hasAudio = false;
};

void scanSceneSummarySinglePass(obs_scene_t *sc, SceneSummaryScan &out, int depth = 0)
{
    if (!sc || depth > 3) {
        return;
    }
    struct Ctx {
        SceneSummaryScan *out;
        int depth;
    } ctx{&out, depth};

    auto aggCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("InputManager::scanSceneSummarySinglePass", true, [&]() {
            auto *c = static_cast<Ctx *>(param);
            if (!item) {
                return true;
            }
            const bool vis = obs_sceneitem_visible(item);
            if (c->depth == 0) {
                if (!c->out->firstItem) {
                    c->out->firstItem = item;
                }
                if (!c->out->firstVisibleItem && vis) {
                    c->out->firstVisibleItem = item;
                }
            }
            if (obs_sceneitem_is_group(item)) {
                if (obs_scene_t *grp = obs_sceneitem_group_get_scene(item)) {
                    scanSceneSummarySinglePass(grp, *c->out, c->depth + 1);
                }
                return true;
            }
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            if (obs_scene_t *nested = obs_scene_from_source(src)) {
                if (vis) {
                    scanSceneSummarySinglePass(nested, *c->out, c->depth + 1);
                }
                return true;
            }
            const uint32_t f = obs_source_get_output_flags(src);
            if ((f & OBS_SOURCE_VIDEO) != 0) {
                c->out->hasVideo = true;
            }
            if ((f & OBS_SOURCE_AUDIO) != 0) {
                c->out->hasAudio = true;
            }
            return true;
        });
    };
    obs_scene_enum_items(sc, aggCb, &ctx);
}

class ScopedTransformResetFilter : public QObject {
public:
    ScopedTransformResetFilter(obs_source_t *sceneSource,
                               obs_sceneitem_t *item,
                               QDialog *dialog,
                               QPushButton *button)
        : QObject(dialog)
        , targetSceneWeak_(OBSGetWeakRef(sceneSource))
        , targetItemId_(item ? obs_sceneitem_get_id(item) : 0)
        , dialog_(dialog)
        , button_(button)
    {
    }

    void detachAndDelete();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void resetTargetItemTransform();

    OBSWeakSource targetSceneWeak_;
    int64_t targetItemId_ = 0;
    QPointer<QDialog> dialog_;
    QPointer<QPushButton> button_;
    bool detached_ = false;
};

QPointer<ScopedTransformResetFilter> s_activeTransformResetFilter;

void ScopedTransformResetFilter::detachAndDelete()
{
    if (detached_) {
        return;
    }
    detached_ = true;

    if (button_) {
        button_->removeEventFilter(this);
    }
    if (dialog_) {
        dialog_->removeEventFilter(this);
    }
    if (s_activeTransformResetFilter == this) {
        s_activeTransformResetFilter.clear();
    }
    deleteLater();
}

void ScopedTransformResetFilter::resetTargetItemTransform()
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc.Get()) : nullptr;
    obs_sceneitem_t *item = scene ? obs_scene_find_sceneitem_by_id(scene, targetItemId_) : nullptr;
    if (!item) {
        return;
    }

    struct vec2 zeroPos = { 0.0f, 0.0f };
    struct vec2 oneScale = { 1.0f, 1.0f };
    struct vec2 zeroBounds = { 0.0f, 0.0f };
    obs_sceneitem_crop zeroCrop = { 0, 0, 0, 0 };

    obs_sceneitem_defer_update_begin(item);
    obs_sceneitem_set_crop(item, &zeroCrop);
    obs_sceneitem_set_rot(item, 0.0f);
    obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
    obs_sceneitem_set_pos(item, &zeroPos);
    obs_sceneitem_set_scale(item, &oneScale);
    obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_NONE);
    obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
    obs_inputswitcher::compat::sceneItemSetBoundsCrop(item, false);
    obs_sceneitem_set_bounds(item, &zeroBounds);
    obs_sceneitem_defer_update_end(item);
    obs_sceneitem_force_update_transform(item);
}

bool ScopedTransformResetFilter::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == dialog_ &&
        (event->type() == QEvent::Hide || event->type() == QEvent::Close)) {
        detachAndDelete();
        return false;
    }

    if (watched == button_ && button_) {
        if (event->type() == QEvent::MouseButtonRelease) {
            auto *me = static_cast<QMouseEvent *>(event);
            if (me->button() == Qt::LeftButton && button_->isEnabled() &&
                button_->rect().contains(me->position().toPoint())) {
                button_->setDown(false);
                resetTargetItemTransform();
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            auto *ke = static_cast<QKeyEvent *>(event);
            if (button_->isEnabled() &&
                (ke->key() == Qt::Key_Space || ke->key() == Qt::Key_Return ||
                 ke->key() == Qt::Key_Enter)) {
                resetTargetItemTransform();
                return true;
            }
        } else if (event->type() == QEvent::KeyRelease) {
            auto *ke = static_cast<QKeyEvent *>(event);
            if (ke->key() == Qt::Key_Space || ke->key() == Qt::Key_Return ||
                ke->key() == Qt::Key_Enter) {
                button_->setDown(false);
                return true;
            }
        }
    }

    return QObject::eventFilter(watched, event);
}

QDialog *findVisibleTransformDialog()
{
    auto isTargetDialog = [](QWidget *w) -> QDialog * {
        auto *dlg = qobject_cast<QDialog *>(w);
        if (dlg && dlg->isVisible() &&
            QString::fromLatin1(dlg->metaObject()->className()) == QLatin1String("OBSBasicTransform")) {
            return dlg;
        }
        return nullptr;
    };

    for (QWidget *w : QApplication::topLevelWidgets()) {
        if (QDialog *dlg = isTargetDialog(w)) {
            return dlg;
        }
    }

    if (auto *mainWin = static_cast<QWidget *>(obs_frontend_get_main_window())) {
        const auto dialogs = mainWin->findChildren<QDialog *>();
        for (QDialog *dlg : dialogs) {
            if (QDialog *found = isTargetDialog(dlg)) {
                return found;
            }
        }
    }

    return nullptr;
}

void installScopedTransformResetFilter(obs_source_t *sceneSource, obs_sceneitem_t *item)
{
    if (s_activeTransformResetFilter) {
        s_activeTransformResetFilter->detachAndDelete();
    }
    if (!sceneSource || !item) {
        return;
    }

    QDialog *dlg = findVisibleTransformDialog();
    if (!dlg) {
        return;
    }

    QPushButton *resetBtn = nullptr;
    const auto buttonBoxes = dlg->findChildren<QDialogButtonBox *>();
    for (QDialogButtonBox *box : buttonBoxes) {
        if (QPushButton *btn = box->button(QDialogButtonBox::Reset)) {
            resetBtn = btn;
            break;
        }
    }
    if (!resetBtn) {
        resetBtn = dlg->findChild<QPushButton *>(QStringLiteral("resetButton"));
    }
    if (!resetBtn) {
        return;
    }

    auto *filter = new ScopedTransformResetFilter(sceneSource, item, dlg, resetBtn);
    s_activeTransformResetFilter = filter;
    dlg->installEventFilter(filter);
    resetBtn->installEventFilter(filter);
    QObject::connect(dlg, &QDialog::finished, filter, [filter]() {
        filter->detachAndDelete();
    });
}

} // namespace

void InputManager::registerEarlySaveCallback()
{
    if (!s_earlySaveRegistered) {
        s_earlySaveRegistered = true;
        obs_frontend_add_save_callback(onEarlySaveCallback, nullptr);
    }
}

void InputManager::unregisterEarlySaveCallback()
{
    if (s_earlySaveRegistered) {
        s_earlySaveRegistered = false;
        obs_frontend_remove_save_callback(onEarlySaveCallback, nullptr);
    }
    s_activeInputManager = nullptr;
    s_pendingLoadedJson.clear();
}

InputManager::InputManager(QObject *parent)
    : QObject(parent)
{
    registerEarlySaveCallback();
    s_activeInputManager = this;

    saveDebounceTimer_ = new QTimer(this);
    saveDebounceTimer_->setSingleShot(true);
    saveDebounceTimer_->setInterval(kSaveDebounceMs);
    connect(saveDebounceTimer_, &QTimer::timeout, this, [this]() {
        flushPendingSave();
    });

    playlistController_ = new PlaylistController(this);
    connect(playlistController_, &PlaylistController::playlistChanged,
            this, [this](const QString &) {
                scheduleSaveState();
            });

    loadCustomCategories();
    loadStateFromSettings();
    if (!s_pendingLoadedJson.isEmpty()) {
        QString parseErr;
        OBSDataAutoRelease pendingRoot = obs_inputswitcher::parseObsJsonBounded(
            s_pendingLoadedJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
        s_pendingLoadedJson.clear();
        if (pendingRoot) {
            applyLoadedRootData(pendingRoot.Get());
        } else if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid pending input JSON: %s",
                 parseErr.toUtf8().constData());
        }
    }

    obs_frontend_add_event_callback(onFrontendEvent, this);

    if (signal_handler_t *handler = obs_get_signal_handler()) {
        renameSignal_.Connect(handler, "source_rename", onSourceRenamed, this);
    }
}

InputManager::~InputManager()
{
    if (s_activeTransformResetFilter) {
        s_activeTransformResetFilter->detachAndDelete();
    }
    if (saveDebounceTimer_) {
        saveDebounceTimer_->stop();
    }
    flushPendingSave();
    shutDown_.store(true, std::memory_order_release);
    if (s_activeInputManager == this) {
        s_activeInputManager = nullptr;
    }
    renameSignal_.Disconnect();
    obs_frontend_remove_event_callback(onFrontendEvent, this);
}

std::vector<InputCategoryInfo> InputManager::categories() const
{
    namespace i18n = obs_inputswitcher::i18n;
    std::vector<InputCategoryInfo> list;
    list.reserve(4 + customCategories_.size());
    list.push_back({QString::fromLatin1(kCatCamera), i18n::tr("Category.Cameras"), true});
    list.push_back({QString::fromLatin1(kCatMedia), i18n::tr("Category.Media"), true});
    list.push_back({QString::fromLatin1(kCatGraphics), i18n::tr("Category.Graphics"), true});
    list.push_back({QString::fromLatin1(kCatAudio), i18n::tr("Category.Audio"), true});
    for (const auto &custom : customCategories_) {
        list.push_back(custom);
    }
    return list;
}

QString InputManager::categoryDisplayName(const QString &categoryId) const
{
    namespace i18n = obs_inputswitcher::i18n;
    if (categoryId.isEmpty() || categoryId == QLatin1String(kCatAll)) {
        return i18n::tr("Category.All");
    }
    if (categoryId == QLatin1String(kCatCamera)) {
        return i18n::tr("Category.Cameras");
    }
    if (categoryId == QLatin1String(kCatMedia)) {
        return i18n::tr("Category.Media");
    }
    if (categoryId == QLatin1String(kCatGraphics)) {
        return i18n::tr("Category.Graphics");
    }
    if (categoryId == QLatin1String(kCatAudio)) {
        return i18n::tr("Category.Audio");
    }
    for (const auto &custom : customCategories_) {
        if (custom.id == categoryId) {
            return custom.name;
        }
    }
    return i18n::tr("Category.Other");
}

bool InputManager::isValidCategoryId(const QString &categoryId) const
{
    if (categoryId == QLatin1String(kCatCamera) ||
        categoryId == QLatin1String(kCatMedia) ||
        categoryId == QLatin1String(kCatGraphics) ||
        categoryId == QLatin1String(kCatAudio)) {
        return true;
    }
    for (const auto &custom : customCategories_) {
        if (custom.id == categoryId) {
            return true;
        }
    }
    return false;
}

QString InputManager::addCustomCategory(const QString &name)
{
    const QString trimmed = obs_inputswitcher::sanitizeDisplayName(name, 64);
    if (trimmed.isEmpty()) {
        return {};
    }

    for (const auto &cat : categories()) {
        if (cat.name.compare(trimmed, Qt::CaseInsensitive) == 0) {
            return cat.id;
        }
    }

    QString slug = trimmed.toLower();
    slug.replace(QRegularExpression(QStringLiteral("[^a-z0-9]+")), QStringLiteral("_"));
    slug.remove(QRegularExpression(QStringLiteral("^_+|_+$")));
    if (slug.isEmpty()) {
        slug = QStringLiteral("cat");
    }

    QString id = QStringLiteral("custom_%1").arg(slug);
    int suffix = 2;
    while (isValidCategoryId(id)) {
        id = QStringLiteral("custom_%1_%2").arg(slug).arg(suffix++);
    }

    customCategories_.push_back({id, trimmed, false});
    saveCustomCategories();
    emit categoriesChanged();
    return id;
}

bool InputManager::renameCustomCategory(const QString &categoryId, const QString &newName)
{
    const QString trimmed = obs_inputswitcher::sanitizeDisplayName(newName, 64);
    if (trimmed.isEmpty()) {
        return false;
    }

    for (const auto &cat : categories()) {
        if (cat.id != categoryId && cat.name.compare(trimmed, Qt::CaseInsensitive) == 0) {
            return false;
        }
    }

    for (auto &custom : customCategories_) {
        if (custom.id == categoryId) {
            custom.name = trimmed;
            saveCustomCategories();
            emit categoriesChanged();
            refreshInputs();
            return true;
        }
    }
    return false;
}

bool InputManager::removeCustomCategory(const QString &categoryId)
{
    auto it = std::find_if(customCategories_.begin(), customCategories_.end(),
                           [&categoryId](const InputCategoryInfo &info) {
                               return info.id == categoryId;
                           });
    if (it == customCategories_.end()) {
        return false;
    }

    customCategories_.erase(it);
    saveCustomCategories();

    for (auto mapIt = categoryOverrides_.begin(); mapIt != categoryOverrides_.end();) {
        if (mapIt.value() == categoryId) {
            mapIt = categoryOverrides_.erase(mapIt);
        } else {
            ++mapIt;
        }
    }

    emit categoriesChanged();
    refreshInputs();
    return true;
}

void InputManager::loadCustomCategories()
{
    customCategories_.clear();
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QList<QVariant> stored = settings.value(QString::fromLatin1(kCustomCategoriesKey)).toList();
    const size_t maxCats = 128;
    for (const QVariant &v : stored) {
        if (customCategories_.size() >= maxCats) {
            break;
        }
        const QStringList pair = v.toStringList();
        if (pair.size() >= 2) {
            const QString catId = obs_inputswitcher::sanitizeDisplayName(pair[0], 64);
            const QString catName = obs_inputswitcher::sanitizeDisplayName(pair[1], 64);
            if (!catId.isEmpty() && !catName.isEmpty()) {
                customCategories_.push_back({catId, catName, false});
            }
        }
    }
}

void InputManager::saveCustomCategories() const
{
    QList<QVariant> toStore;
    toStore.reserve(static_cast<qsizetype>(customCategories_.size()));
    for (const auto &custom : customCategories_) {
        toStore.append(QStringList{custom.id, custom.name});
    }
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kCustomCategoriesKey), toStore);
}

QString InputManager::classifySourceType(const QString &typeId, uint32_t outputFlags)
{
    if (typeId.isEmpty()) {
        return QString::fromLatin1(kCatGraphics);
    }

    if ((outputFlags & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0 ||
        typeId.contains(QStringLiteral("ffmpeg_source")) ||
        typeId.contains(QStringLiteral("vlc_source"))) {
        return QString::fromLatin1(kCatMedia);
    }

    if (typeId.contains(QStringLiteral("v4l2")) ||
        typeId.contains(QStringLiteral("dshow")) ||
        typeId.contains(QStringLiteral("av_capture")) ||
        typeId.contains(QStringLiteral("decklink")) ||
        typeId.contains(QStringLiteral("ndi")) ||
        typeId.contains(QStringLiteral("pipewire")) ||
        typeId.contains(QStringLiteral("xshm")) ||
        typeId.contains(QStringLiteral("xcomposite")) ||
        typeId.contains(QStringLiteral("monitor_capture")) ||
        typeId.contains(QStringLiteral("window_capture")) ||
        typeId.contains(QStringLiteral("game_capture")) ||
        typeId.contains(QStringLiteral("screen_capture"))) {
        return QString::fromLatin1(kCatCamera);
    }

    if ((outputFlags & OBS_SOURCE_AUDIO) != 0 && (outputFlags & OBS_SOURCE_VIDEO) == 0) {
        return QString::fromLatin1(kCatAudio);
    }

    return QString::fromLatin1(kCatGraphics);
}

QString InputManager::makeUniqueName(const QString &baseName)
{
    QString clean = obs_inputswitcher::sanitizeDisplayName(baseName);
    if (clean.isEmpty()) {
        clean = obs_inputswitcher::i18n::tr("Common.Input");
    }

    auto nameExists = [](const QString &candidate) -> bool {
        const QByteArray utf8 = candidate.toUtf8();
        OBSSourceAutoRelease existing = obs_get_source_by_name(utf8.constData());
        return existing != nullptr;
    };

    if (!nameExists(clean)) {
        return clean;
    }

    for (int suffix = 2; suffix < 1000; ++suffix) {
        const QString candidate = QStringLiteral("%1 (%2)").arg(clean).arg(suffix);
        if (!nameExists(candidate)) {
            return candidate;
        }
    }

    return QStringLiteral("%1 (%2)").arg(
        clean, QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));
}

InputEntry InputManager::buildEntry(int index, obs_source_t *sceneSource) const
{
    InputEntry entry;
    entry.index = index;

    const char *rawName = obs_source_get_name(sceneSource);
    entry.name = QString::fromUtf8(rawName ? rawName : "");
    entry.weakSource = OBSGetWeakRef(sceneSource);

    obs_scene_t *scene = obs_scene_from_source(sceneSource);
    SceneSummaryScan scan;
    if (scene) {
        scanSceneSummarySinglePass(scene, scan, 0);
    }
    OBSSceneItem primaryItem = scan.firstVisibleItem ? scan.firstVisibleItem : scan.firstItem;
    obs_source_t *directPrimary = primaryItem ? obs_sceneitem_get_source(primaryItem) : nullptr;
    obs_source_t *leafPrimary = directPrimary
        ? (obs_scene_from_source(directPrimary) ? unwrapLeafPrimarySource(directPrimary, 1) : directPrimary)
        : nullptr;
    if (!leafPrimary) {
        leafPrimary = directPrimary;
    }

    if (leafPrimary) {
        entry.hasPrimarySource = true;
        const char *uid = obs_source_get_unversioned_id(leafPrimary);
        entry.primarySourceTypeId = QString::fromUtf8(uid ? uid : "");
        const uint32_t flags = obs_source_get_output_flags(leafPrimary);
        entry.hasVideo = (flags & OBS_SOURCE_VIDEO) != 0;
        entry.hasAudio = (flags & OBS_SOURCE_AUDIO) != 0;
        entry.supportsInteraction = (flags & OBS_SOURCE_INTERACTION) != 0;
        entry.categoryId = classifySourceType(entry.primarySourceTypeId, flags);
    }

    if (virtualInputOrigins_.contains(entry.name)) {
        entry.isVirtualInput = true;
        entry.virtualSourceName = virtualInputOrigins_.value(entry.name);
    } else if (directPrimary && obs_source_is_scene(directPrimary)) {
        entry.isVirtualInput = true;
        const char *origRaw = obs_source_get_name(directPrimary);
        entry.virtualSourceName = origRaw ? QString::fromUtf8(origRaw) : QString();
    }

    entry.hasVideo = entry.hasVideo || scan.hasVideo;
    entry.hasAudio = entry.hasAudio || scan.hasAudio;

    if (playlistController_ && !entry.isVirtualInput) {
        const PlaylistSnapshot plSnap = playlistController_->snapshot(entry.name);
        if (plSnap.isPlaylist) {
            entry.isPlaylist = true;
            entry.hasPrimarySource = true;
            entry.hasVideo = true;
            entry.hasAudio = true;
            entry.supportsInteraction = false;
            entry.primarySourceTypeId = QString::fromLatin1(kPlaylistSourceTypeId);
            entry.categoryId = QString::fromLatin1(kCatMedia);
            entry.playlistTotalCount = static_cast<int>(plSnap.items.size());
            int enabledCount = 0;
            for (const auto &it : plSnap.items) {
                if (it.enabled) {
                    ++enabledCount;
                }
            }
            entry.playlistEnabledCount = enabledCount;
            if (plSnap.currentIndex >= 0 && plSnap.currentIndex < static_cast<int>(plSnap.items.size())) {
                entry.playlistCurrentPos = plSnap.currentIndex + 1;
                entry.playlistCurrentTitle = plSnap.items[static_cast<size_t>(plSnap.currentIndex)].displayName;
            }
        }
    }

    auto overrideIt = categoryOverrides_.constFind(entry.name);
    if (overrideIt != categoryOverrides_.constEnd() && isValidCategoryId(overrideIt.value())) {
        entry.categoryId = overrideIt.value();
    }

    entry.tagColor = tagColors_.value(entry.name);
    entry.collapsed = collapsedInputs_.contains(entry.name);
    entry.categoryName = categoryDisplayName(entry.categoryId);
    return entry;
}

QString InputManager::createInput(const QString &sourceTypeId,
                                  const QString &requestedName,
                                  const QString &preferredCategoryId,
                                  bool openProperties)
{
    const bool isPlaylist = (sourceTypeId == QLatin1String(kPlaylistSourceTypeId));
    if (isPlaylist && playlistController_ && !playlistController_->canCreateNewPlaylist()) {
        return {};
    }
    const bool isEmptyScene = sourceTypeId.isEmpty() || sourceTypeId == QLatin1String("__empty_scene__");

    QString baseName = obs_inputswitcher::sanitizeDisplayName(requestedName);
    if (baseName.isEmpty()) {
        namespace i18n = obs_inputswitcher::i18n;
        if (isPlaylist) {
            baseName = i18n::tr("Common.Playlist");
        } else if (isEmptyScene) {
            baseName = i18n::tr("Common.CompositeInput");
        } else {
            const QByteArray idUtf8 = sourceTypeId.toUtf8();
            const char *disp = obs_source_get_display_name(idUtf8.constData());
            baseName = disp ? QString::fromUtf8(disp) : i18n::tr("Common.Input");
        }
    }

    const QString sceneName = makeUniqueName(baseName);
    const QByteArray sceneUtf8 = sceneName.toUtf8();
    OBSSceneAutoRelease scene = obs_scene_create(sceneUtf8.constData());
    if (!scene) {
        return {};
    }

    obs_source_t *sceneSource = obs_scene_get_source(scene.Get());
    OBSSourceAutoRelease createdPrimarySource;

    if (isPlaylist) {
        if (playlistController_) {
            playlistController_->registerPlaylistScene(sceneName, scene.Get());
        }
    } else if (!isEmptyScene) {
        const QString sourceName = makeUniqueName(sceneName + QStringLiteral(" [Fonte]"));
        const QByteArray typeUtf8 = sourceTypeId.toUtf8();
        const QByteArray srcNameUtf8 = sourceName.toUtf8();

        createdPrimarySource = obs_source_create(typeUtf8.constData(), srcNameUtf8.constData(), nullptr, nullptr);
        if (createdPrimarySource) {
            obs_sceneitem_t *item = obs_scene_add(scene.Get(), createdPrimarySource.Get());
            const uint32_t flags = obs_source_get_output_flags(createdPrimarySource.Get());
            const QString autoCat = classifySourceType(sourceTypeId, flags);

            if (item && (flags & OBS_SOURCE_VIDEO) != 0) {
                obs_video_info ovi = {};
                if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
                    const float w = static_cast<float>(ovi.base_width);
                    const float h = static_cast<float>(ovi.base_height);
                    struct vec2 centerPos = { w * 0.5f, h * 0.5f };

                    obs_sceneitem_set_alignment(item, OBS_ALIGN_CENTER);
                    obs_sceneitem_set_pos(item, &centerPos);

                    const QString effectiveCat = isValidCategoryId(preferredCategoryId)
                        ? preferredCategoryId
                        : autoCat;
                    if (shouldScaleInnerOnCreate(sourceTypeId, effectiveCat)) {
                        struct vec2 bounds = { w, h };
                        obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
                        obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
                        obs_sceneitem_set_bounds(item, &bounds);
                    }
                }
            }
        }
    }

    if (isValidCategoryId(preferredCategoryId)) {
        categoryOverrides_.insert(sceneName, preferredCategoryId);
    } else if (isPlaylist) {
        categoryOverrides_.insert(sceneName, QString::fromLatin1(kCatMedia));
    }

    if (!inputOrder_.contains(sceneName)) {
        inputOrder_.append(sceneName);
    }

    scheduleSaveState();
    refreshInputs();

    if (sceneSource) {
        sendToPreview(OBSGetWeakRef(sceneSource));
    }

    if (openProperties) {
        if (isPlaylist && sceneSource) {
            emit openPlaylistEditorRequested(OBSGetWeakRef(sceneSource));
        } else if (createdPrimarySource) {
            obs_frontend_open_source_properties(createdPrimarySource.Get());
        }
    }

    return sceneName;
}

QString InputManager::createVirtualInput(const OBSWeakSource &sourceWeak,
                                          const QString &requestedName)
{
    if (!sourceWeak) {
        return {};
    }

    OBSSourceAutoRelease origSceneSrc = OBSGetStrongRef(sourceWeak);
    if (!origSceneSrc) {
        return {};
    }

    namespace i18n = obs_inputswitcher::i18n;
    const char *rawOrigName = obs_source_get_name(origSceneSrc.Get());
    const QString origName = rawOrigName ? QString::fromUtf8(rawOrigName) : i18n::tr("Common.Input");
    const QString sanitizedReq = obs_inputswitcher::sanitizeDisplayName(requestedName);
    const QString baseName = sanitizedReq.isEmpty()
        ? i18n::trFmt("Common.VirtualSuffix", origName)
        : sanitizedReq;

    const QString virtName = makeUniqueName(baseName);
    const QByteArray virtUtf8 = virtName.toUtf8();
    OBSSceneAutoRelease virtScene = obs_scene_create(virtUtf8.constData());
    if (!virtScene) {
        return {};
    }

    obs_sceneitem_t *item = obs_scene_add(virtScene.Get(), origSceneSrc.Get());
    if (item) {
        obs_video_info ovi = {};
        if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
            const float w = static_cast<float>(ovi.base_width);
            const float h = static_cast<float>(ovi.base_height);
            struct vec2 centerPos = { w * 0.5f, h * 0.5f };
            struct vec2 bounds = { w, h };

            obs_sceneitem_set_alignment(item, OBS_ALIGN_CENTER);
            obs_sceneitem_set_pos(item, &centerPos);
            obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
            obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
            obs_sceneitem_set_bounds(item, &bounds);
        }
    }

    const InputEntry origEntry = buildEntry(0, origSceneSrc.Get());
    if (isValidCategoryId(origEntry.categoryId)) {
        categoryOverrides_.insert(virtName, origEntry.categoryId);
    }
    virtualInputOrigins_.insert(virtName, origName);

    if (!inputOrder_.contains(virtName)) {
        inputOrder_.append(virtName);
    }

    scheduleSaveState();
    refreshInputs();

    obs_source_t *virtSceneSrc = obs_scene_get_source(virtScene.Get());
    if (virtSceneSrc) {
        sendToPreview(OBSGetWeakRef(virtSceneSrc));
    }

    return virtName;
}

QString InputManager::duplicateInput(const OBSWeakSource &sourceWeak,
                                     const QString &requestedName)
{
    if (!sourceWeak) {
        return {};
    }

    OBSSourceAutoRelease origSceneSrc = OBSGetStrongRef(sourceWeak);
    if (!origSceneSrc) {
        return {};
    }
    obs_scene_t *origScene = obs_scene_from_source(origSceneSrc.Get());
    if (!origScene) {
        return {};
    }

    namespace i18n = obs_inputswitcher::i18n;
    const char *rawOrigName = obs_source_get_name(origSceneSrc.Get());
    const QString origName = (rawOrigName && *rawOrigName)
        ? QString::fromUtf8(rawOrigName)
        : i18n::tr("Common.Input");

    const QString sanitizedReq = obs_inputswitcher::sanitizeDisplayName(requestedName);
    const QString baseName = sanitizedReq.isEmpty()
        ? i18n::trFmt("Common.CopySuffix", origName)
        : sanitizedReq;

    const QString dupName = makeUniqueName(baseName);
    const QByteArray dupUtf8 = dupName.toUtf8();
    OBSSceneAutoRelease dupScene = obs_scene_create(dupUtf8.constData());
    if (!dupScene) {
        return {};
    }

    obs_source_t *dupSceneSrc = obs_scene_get_source(dupScene.Get());
    if (dupSceneSrc) {
        obs_source_copy_filters(dupSceneSrc, origSceneSrc.Get());
    }

    auto copySceneItemProps = [](obs_sceneitem_t *dstItem, obs_sceneitem_t *srcItem) {
        if (!dstItem || !srcItem) {
            return;
        }
        struct obs_transform_info info = {};
        obs_inputswitcher::compat::sceneItemGetInfo(srcItem, &info);
        obs_inputswitcher::compat::sceneItemSetInfo(dstItem, &info);

        struct obs_sceneitem_crop crop = {};
        obs_sceneitem_get_crop(srcItem, &crop);
        obs_sceneitem_set_crop(dstItem, &crop);

        obs_sceneitem_set_visible(dstItem, obs_sceneitem_visible(srcItem));
        obs_sceneitem_set_locked(dstItem, obs_sceneitem_locked(srcItem));
        obs_sceneitem_set_scale_filter(dstItem, obs_sceneitem_get_scale_filter(srcItem));
        obs_sceneitem_set_blending_method(dstItem, obs_sceneitem_get_blending_method(srcItem));
        obs_sceneitem_set_blending_mode(dstItem, obs_sceneitem_get_blending_mode(srcItem));
    };

    const bool isPlaylist = playlistController_ && playlistController_->isPlaylistScene(origName);
    if (isPlaylist && !playlistController_->canCreateNewPlaylist()) {
        obs_source_remove(obs_scene_get_source(dupScene.Get()));
        return {};
    }
    const bool isVirtual = virtualInputOrigins_.contains(origName);

    if (isPlaylist) {
        playlistController_->duplicatePlaylist(origName, dupName, dupScene.Get());
    } else {
        std::vector<obs_sceneitem_t *> origItems;
        obs_scene_enum_items(
            origScene,
            [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
                if (item) {
                    static_cast<std::vector<obs_sceneitem_t *> *>(param)->push_back(item);
                }
                return true;
            },
            &origItems);

        bool handledSingleRegular = false;
        if (!isVirtual && origItems.size() == 1) {
            obs_sceneitem_t *onlyItem = origItems.front();
            obs_source_t *childSrc = onlyItem ? obs_sceneitem_get_source(onlyItem) : nullptr;
            if (childSrc && !obs_sceneitem_is_group(onlyItem) && !obs_scene_from_source(childSrc)) {
                const QString dupChildName = makeUniqueName(QStringLiteral("%1 [Fonte]").arg(dupName));
                const QByteArray dupChildUtf8 = dupChildName.toUtf8();
                OBSSourceAutoRelease dupChild = obs_source_duplicate(childSrc, dupChildUtf8.constData(), false);
                obs_source_t *targetChild = dupChild ? dupChild.Get() : childSrc;
                if (!dupChild) {
                    const char *srcId = obs_source_get_id(childSrc);
                    blog(LOG_WARNING,
                         "[InputSwitcher] Source '%s' (%s) could not be duplicated independently; sharing source reference in '%s'",
                         obs_source_get_name(childSrc), srcId ? srcId : "?", dupUtf8.constData());
                }
                if (obs_sceneitem_t *newItem = obs_scene_add(dupScene.Get(), targetChild)) {
                    copySceneItemProps(newItem, onlyItem);
                }
                handledSingleRegular = true;
            }
        }

        if (!handledSingleRegular) {
            for (obs_sceneitem_t *srcItem : origItems) {
                obs_source_t *childSrc = srcItem ? obs_sceneitem_get_source(srcItem) : nullptr;
                if (!childSrc) {
                    continue;
                }
                if (obs_sceneitem_t *newItem = obs_scene_add(dupScene.Get(), childSrc)) {
                    copySceneItemProps(newItem, srcItem);
                }
            }
        }
    }

    const InputEntry origEntry = buildEntry(0, origSceneSrc.Get());
    if (isValidCategoryId(origEntry.categoryId)) {
        categoryOverrides_.insert(dupName, origEntry.categoryId);
    }
    if (!origEntry.tagColor.isEmpty()) {
        tagColors_.insert(dupName, origEntry.tagColor);
    }
    if (isVirtual) {
        virtualInputOrigins_.insert(dupName, virtualInputOrigins_.value(origName));
    }

    inputOrder_.removeAll(dupName);
    const int origOrderIdx = inputOrder_.indexOf(origName);
    if (origOrderIdx >= 0) {
        inputOrder_.insert(origOrderIdx + 1, dupName);
    } else {
        inputOrder_.append(dupName);
    }

    scheduleSaveState();
    refreshInputs();

    if (dupSceneSrc) {
        sendToPreview(OBSGetWeakRef(dupSceneSrc));
    }

    return dupName;
}

bool InputManager::renameInput(const OBSWeakSource &weakSource, const QString &newName)
{
    const QString trimmed = obs_inputswitcher::sanitizeDisplayName(newName);
    if (trimmed.isEmpty() || !weakSource) {
        return false;
    }

    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return false;
    }

    const QByteArray newUtf8 = trimmed.toUtf8();
    OBSSourceAutoRelease collision = obs_get_source_by_name(newUtf8.constData());
    if (collision && collision.Get() != sceneSource.Get()) {
        return false;
    }

    const QString oldName = QString::fromUtf8(obs_source_get_name(sceneSource.Get()));
    if (oldName == trimmed) {
        return true;
    }

    obs_source_set_name(sceneSource.Get(), newUtf8.constData());
    if (categoryOverrides_.contains(oldName)) {
        categoryOverrides_.insert(trimmed, categoryOverrides_.take(oldName));
    }
    if (tagColors_.contains(oldName)) {
        tagColors_.insert(trimmed, tagColors_.take(oldName));
    }
    if (collapsedInputs_.remove(oldName)) {
        collapsedInputs_.insert(trimmed);
    }
    if (virtualInputOrigins_.contains(oldName)) {
        virtualInputOrigins_.insert(trimmed, virtualInputOrigins_.take(oldName));
    }
    for (auto it = virtualInputOrigins_.begin(); it != virtualInputOrigins_.end(); ++it) {
        if (it.value() == oldName) {
            it.value() = trimmed;
        }
    }
    const int orderIdx = inputOrder_.indexOf(oldName);
    if (orderIdx >= 0) {
        inputOrder_[orderIdx] = trimmed;
    }
    if (playlistController_) {
        playlistController_->onSceneRenamed(oldName, trimmed);
    }
    scheduleSaveState();
    return true;
}

bool InputManager::removeInput(const OBSWeakSource &weakSource, QString *errorOut)
{
    if (!weakSource) {
        return false;
    }

    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return false;
    }

    const char *rawName = obs_source_get_name(sceneSource.Get());
    const QString name = rawName ? QString::fromUtf8(rawName) : QString();

    obs_frontend_source_list list = {};
    obs_frontend_get_scenes(&list);
    const size_t sceneCount = list.sources.num;

    if (sceneCount <= 1) {
        obs_frontend_source_list_free(&list);
        if (errorOut) {
            *errorOut = obs_inputswitcher::i18n::tr("Category.MinOneInputError");
        }
        return false;
    }

    obs_source_t *neighborScene = nullptr;
    QHash<QString, obs_source_t *> scenesByName;
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *src = list.sources.array[i];
        if (!src || src == sceneSource.Get() || obs_source_removed(src)) {
            continue;
        }
        const char *sName = obs_source_get_name(src);
        if (sName && *sName) {
            scenesByName.insert(QString::fromUtf8(sName), src);
        }
    }

    const int orderIdx = inputOrder_.indexOf(name);
    if (orderIdx >= 0) {
        for (int i = orderIdx + 1; i < inputOrder_.size() && !neighborScene; ++i) {
            neighborScene = scenesByName.value(inputOrder_.at(i), nullptr);
        }
        for (int i = orderIdx - 1; i >= 0 && !neighborScene; --i) {
            neighborScene = scenesByName.value(inputOrder_.at(i), nullptr);
        }
    }
    if (!neighborScene) {
        for (size_t i = 0; i < list.sources.num; ++i) {
            obs_source_t *src = list.sources.array[i];
            if (src && src != sceneSource.Get() && !obs_source_removed(src)) {
                neighborScene = src;
                break;
            }
        }
    }

    const bool studioMode = obs_frontend_preview_program_mode_active();
    OBSSourceAutoRelease curProgram = obs_frontend_get_current_scene();
    OBSSourceAutoRelease curPreview = studioMode ? obs_frontend_get_current_preview_scene() : nullptr;

    OBSWeakSource fallbackProgramWeak;
    OBSWeakSource fallbackPreviewWeak;

    if (curProgram.Get() == sceneSource.Get()) {
        obs_source_t *targetPgm = (studioMode && curPreview &&
                                   curPreview.Get() != sceneSource.Get() &&
                                   !obs_source_removed(curPreview.Get()))
            ? curPreview.Get()
            : neighborScene;
        if (targetPgm) {
            fallbackProgramWeak = OBSGetWeakRef(targetPgm);
        }
    }

    if (studioMode && curPreview.Get() == sceneSource.Get()) {
        obs_source_t *targetPvw = neighborScene;
        if (!targetPvw && curProgram && curProgram.Get() != sceneSource.Get() &&
            !obs_source_removed(curProgram.Get())) {
            targetPvw = curProgram.Get();
        }
        if (targetPvw) {
            fallbackPreviewWeak = OBSGetWeakRef(targetPvw);
        }
    }

    obs_frontend_source_list_free(&list);

    if (fallbackProgramWeak) {
        cutToProgram(fallbackProgramWeak);
    }
    if (fallbackPreviewWeak) {
        sendToPreview(fallbackPreviewWeak);
    }

    categoryOverrides_.remove(name);
    tagColors_.remove(name);
    collapsedInputs_.remove(name);
    virtualInputOrigins_.remove(name);
    inputOrder_.removeAll(name);
    if (playlistController_) {
        playlistController_->removePlaylist(name);
    }
    scheduleSaveState();
    obs_source_remove(sceneSource.Get());
    return true;
}

void InputManager::setInputCategory(const OBSWeakSource &weakSource, const QString &categoryId)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    const QString name = QString::fromUtf8(obs_source_get_name(sceneSource.Get()));
    if (name.isEmpty()) {
        return;
    }

    if (categoryId.isEmpty() || categoryId == QLatin1String(kCatAll) || !isValidCategoryId(categoryId)) {
        categoryOverrides_.remove(name);
    } else {
        categoryOverrides_.insert(name, categoryId);
    }

    scheduleSaveState();
    refreshInputs();
}

void InputManager::setInputTagColor(const OBSWeakSource &weakSource, const QString &colorHex)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    const QString name = QString::fromUtf8(obs_source_get_name(sceneSource.Get()));
    if (name.isEmpty()) {
        return;
    }

    const QString clean = colorHex.trimmed();
    if (clean.isEmpty()) {
        tagColors_.remove(name);
    } else if (obs_inputswitcher::isValidHexColor(clean)) {
        tagColors_.insert(name, clean);
    } else {
        blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid tag color '%s' for input '%s'",
             clean.toUtf8().constData(),
             name.toUtf8().constData());
        return;
    }

    scheduleSaveState();
    refreshInputs();
}

void InputManager::setInputCollapsed(const OBSWeakSource &weakSource, bool collapsed)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    const QString name = QString::fromUtf8(obs_source_get_name(sceneSource.Get()));
    if (name.isEmpty()) {
        return;
    }

    if (collapsed) {
        collapsedInputs_.insert(name);
    } else {
        collapsedInputs_.remove(name);
    }
    scheduleSaveState();
}

void InputManager::moveInputOrder(const OBSWeakSource &draggedWeak,
                                  const OBSWeakSource &targetWeak,
                                  bool insertAfter)
{
    OBSSourceAutoRelease draggedSrc = OBSGetStrongRef(draggedWeak);
    OBSSourceAutoRelease targetSrc = OBSGetStrongRef(targetWeak);
    if (!draggedSrc || !targetSrc || draggedSrc.Get() == targetSrc.Get()) {
        return;
    }

    const char *rawDragged = obs_source_get_name(draggedSrc.Get());
    const char *rawTarget = obs_source_get_name(targetSrc.Get());
    const QString draggedName = rawDragged ? QString::fromUtf8(rawDragged) : QString();
    const QString targetName = rawTarget ? QString::fromUtf8(rawTarget) : QString();
    if (draggedName.isEmpty() || targetName.isEmpty() || draggedName == targetName) {
        return;
    }

    if (!inputOrder_.contains(draggedName)) {
        inputOrder_.append(draggedName);
    }
    if (!inputOrder_.contains(targetName)) {
        inputOrder_.append(targetName);
    }

    const int currentIdx = inputOrder_.indexOf(draggedName);
    if (currentIdx < 0) {
        return;
    }
    inputOrder_.removeAt(currentIdx);

    const int targetIdx = inputOrder_.indexOf(targetName);
    if (targetIdx < 0) {
        inputOrder_.append(draggedName);
    } else {
        const int insertIdx = std::clamp<int>(
            insertAfter ? (targetIdx + 1) : targetIdx,
            0,
            static_cast<int>(inputOrder_.size()));
        inputOrder_.insert(insertIdx, draggedName);
    }

    scheduleSaveState();
    refreshInputs();
}

void InputManager::openInputProperties(const OBSWeakSource &weakSource)
{
    if (playlistController_ && playlistController_->isPlaylistScene(weakSource)) {
        emit openPlaylistEditorRequested(weakSource);
        return;
    }

    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    obs_source_t *target = unwrapLeafPrimarySource(sceneSource.Get());
    if (!target) {
        OBSSceneItem item = findPrimarySceneItem(obs_scene_from_source(sceneSource.Get()));
        target = item ? obs_sceneitem_get_source(item) : sceneSource.Get();
    }
    if (target) {
        obs_frontend_open_source_properties(target);
    }
}

OBSSource InputManager::resolveFilterTargetSource(const OBSWeakSource &weakSource) const
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return {};
    }

    const char *rawName = obs_source_get_name(sceneSource.Get());
    const QString name = rawName ? QString::fromUtf8(rawName) : QString();
    OBSSceneItem item = findPrimarySceneItem(obs_scene_from_source(sceneSource.Get()));
    obs_source_t *primarySource = item ? obs_sceneitem_get_source(item) : nullptr;

    // Input Virtual ou Playlist: aplica filtros de cena sem depender de um único item interno
    const bool isVirtual = virtualInputOrigins_.contains(name) ||
        (primarySource && obs_source_is_scene(primarySource));
    const bool isPlaylist = playlistController_ && playlistController_->isPlaylistScene(name);

    obs_source_t *target = (isVirtual || isPlaylist)
        ? sceneSource.Get()
        : (primarySource ? primarySource : sceneSource.Get());
    return OBSSource(target);
}

void InputManager::openInputFilters(const OBSWeakSource &weakSource)
{
    if (OBSSource target = resolveFilterTargetSource(weakSource)) {
        obs_frontend_open_source_filters(target.Get());
    }
}

bool InputManager::copyInputFilters(const OBSWeakSource &weakSource)
{
    OBSSource target = resolveFilterTargetSource(weakSource);
    return obs_inputswitcher::FilterClipboard::copyFromSource(target.Get());
}

bool InputManager::pasteInputFilters(const OBSWeakSource &weakSource)
{
    OBSSource target = resolveFilterTargetSource(weakSource);
    return obs_inputswitcher::FilterClipboard::pasteToSource(target.Get());
}

void InputManager::takeInputScreenshot(const OBSWeakSource &weakSource)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }
    obs_frontend_take_source_screenshot(sceneSource.Get());
}

void InputManager::refreshBrowserInput(const OBSWeakSource &weakSource)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    auto refreshIfBrowser = [](obs_source_t *src) {
        if (!src) {
            return;
        }
        const char *id = obs_source_get_id(src);
        if (!id || std::strcmp(id, "browser_source") != 0) {
            return;
        }
        obs_properties_t *props = obs_source_properties(src);
        if (!props) {
            return;
        }
        if (obs_property_t *btn = obs_properties_get(props, "refreshnocache")) {
            obs_property_button_clicked(btn, src);
        }
        obs_properties_destroy(props);
    };

    if (obs_scene_t *scene = obs_scene_from_source(sceneSource.Get())) {
        obs_scene_enum_items(
            scene,
            [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
                return obs_inputswitcher::safeInvokeRet("InputManager::refreshBrowserInput", true, [&]() {
                    auto *fn = static_cast<decltype(&refreshIfBrowser)>(param);
                    if (item) {
                        (*fn)(obs_sceneitem_get_source(item));
                    }
                    return true;
                });
            },
            &refreshIfBrowser);
    } else {
        refreshIfBrowser(sceneSource.Get());
    }
}

void InputManager::openInputProjector(const OBSWeakSource &weakSource)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }
    const char *name = obs_source_get_name(sceneSource.Get());
    if (!name || !*name) {
        return;
    }
    // monitor = -1 (windowed) avoids colliding with fullscreen monitors driven by VideoOutputManager
    obs_frontend_open_projector("Source", -1, nullptr, name);
}

void InputManager::openInputInteraction(const OBSWeakSource &weakSource)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    obs_source_t *target = unwrapLeafPrimarySource(sceneSource.Get());
    if (target && (obs_source_get_output_flags(target) & OBS_SOURCE_INTERACTION) != 0) {
        obs_frontend_open_source_interaction(target);
    }
}

void InputManager::openInputTransform(const OBSWeakSource &weakSource)
{
    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(weakSource);
    if (!sceneSource) {
        return;
    }

    OBSSceneItem item = findPrimarySceneItem(obs_scene_from_source(sceneSource.Get()));
    if (item) {
        obs_frontend_open_sceneitem_edit_transform(item.Get());
        installScopedTransformResetFilter(sceneSource.Get(), item.Get());
    }
}

void InputManager::scheduleRefreshInputs()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (refreshInputsPending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QMetaObject::invokeMethod(this, &InputManager::refreshInputs, Qt::QueuedConnection);
}

void InputManager::scheduleRefreshTally()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (refreshTallyPending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QMetaObject::invokeMethod(this, &InputManager::refreshTally, Qt::QueuedConnection);
}

void InputManager::scheduleSaveState()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    savePending_ = true;
    if (saveDebounceTimer_) {
        saveDebounceTimer_->start(kSaveDebounceMs);
    } else {
        flushPendingSave();
    }
}

void InputManager::flushPendingSave()
{
    if (!savePending_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    savePending_ = false;
    if (saveDebounceTimer_ && saveDebounceTimer_->isActive()) {
        saveDebounceTimer_->stop();
    }
    saveStateToSettings();
}

void InputManager::refreshInputs()
{
    refreshInputsPending_.store(false, std::memory_order_release);
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    if (playlistController_) {
        playlistController_->rebindAllScenes();
    }

    obs_frontend_source_list sourceList = {};
    obs_frontend_get_scenes(&sourceList);

    QHash<QString, obs_source_t *> sceneByName;
    QStringList currentNames;
    currentNames.reserve(static_cast<qsizetype>(sourceList.sources.num));

    for (size_t i = 0; i < sourceList.sources.num; ++i) {
        obs_source_t *source = sourceList.sources.array[i];
        if (!source) {
            continue;
        }
        const char *rawName = obs_source_get_name(source);
        const QString name = rawName ? QString::fromUtf8(rawName) : QString();
        if (name.isEmpty() || sceneByName.contains(name)) {
            continue;
        }
        sceneByName.insert(name, source);
        currentNames.append(name);
    }

    // Não descarta inputOrder_ caso refreshInputs() execute antes de as cenas da coleção carregarem
    bool orderChanged = false;
    if (!sceneByName.isEmpty()) {
        QStringList syncedOrder;
        QSet<QString> seenOrder;
        for (const QString &name : inputOrder_) {
            if (sceneByName.contains(name) && !seenOrder.contains(name)) {
                syncedOrder.append(name);
                seenOrder.insert(name);
            }
        }
        for (const QString &name : currentNames) {
            if (!seenOrder.contains(name)) {
                syncedOrder.append(name);
                seenOrder.insert(name);
            }
        }
        if (syncedOrder != inputOrder_) {
            inputOrder_ = syncedOrder;
            orderChanged = true;
        }
    }

    std::vector<InputEntry> entries;
    entries.reserve(static_cast<size_t>(inputOrder_.size()));

    for (int i = 0; i < inputOrder_.size(); ++i) {
        obs_source_t *source = sceneByName.value(inputOrder_.at(i), nullptr);
        if (!source) {
            continue;
        }
        entries.push_back(buildEntry(static_cast<int>(entries.size() + 1), source));
    }

    obs_frontend_source_list_free(&sourceList);

    if (orderChanged) {
        scheduleSaveState();
    }

    cachedEntries_ = entries;
    emit inputsChanged(entries);
    refreshTally();
}

void InputManager::refreshTally()
{
    refreshTallyPending_.store(false, std::memory_order_release);
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    OBSSourceAutoRelease programScene = obs_frontend_get_current_scene();
    OBSSourceAutoRelease previewScene = obs_frontend_preview_program_mode_active()
        ? obs_frontend_get_current_preview_scene()
        : nullptr;

    OBSWeakSource programWeak = programScene ? OBSGetWeakRef(programScene.Get()) : OBSWeakSource();
    OBSWeakSource previewWeak = previewScene ? OBSGetWeakRef(previewScene.Get()) : OBSWeakSource();

    if (playlistController_) {
        playlistController_->onProgramSceneChanged(programWeak);
    }

    emit tallyChanged(programWeak, previewWeak);
}

void InputManager::clearInputs()
{
    flushPendingSave();
    loadedFromObsDataThisCollection_ = false;
    cachedEntries_.clear();
    categoryOverrides_.clear();
    inputOrder_.clear();
    tagColors_.clear();
    collapsedInputs_.clear();
    virtualInputOrigins_.clear();
    if (playlistController_) {
        playlistController_->clearAll();
    }
    emit inputsChanged({});
    emit tallyChanged(OBSWeakSource(), OBSWeakSource());
}

void InputManager::onSceneCollectionChanged()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (!loadedFromObsDataThisCollection_) {
        loadStateFromSettings();
    }
    refreshInputs();
}

void InputManager::sendToPreview(const OBSWeakSource &weakSource)
{
    if (!weakSource) {
        return;
    }

    OBSSource source = OBSGetStrongRef(weakSource);
    if (!source) {
        return;
    }

    if (obs_frontend_preview_program_mode_active()) {
        obs_frontend_set_current_preview_scene(source);
    } else {
        obs_frontend_set_current_scene(source);
    }
}

void InputManager::cutToProgram(const OBSWeakSource &weakSource)
{
    if (!weakSource) {
        return;
    }

    OBSSource source = OBSGetStrongRef(weakSource);
    if (!source) {
        return;
    }

    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);
    obs_source_t *cutSrc = nullptr;
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *tr = list.sources.array[i];
        const char *id = tr ? obs_source_get_unversioned_id(tr) : nullptr;
        if (id && std::strcmp(id, "cut_transition") == 0) {
            cutSrc = tr;
            break;
        }
    }

    OBSSourceAutoRelease prevTransition = obs_frontend_get_current_transition();
    if (cutSrc && prevTransition && cutSrc != prevTransition.Get()) {
        savedTransitionBeforeCut_ = OBSGetWeakRef(prevTransition.Get());
        restoreTransitionAfterCut_ = true;
        obs_frontend_set_current_transition(cutSrc);
        obs_frontend_set_current_scene(source);

        QPointer<InputManager> guard(this);
        QTimer::singleShot(120, this, [guard]() {
            if (guard) {
                guard->restorePreviousTransition();
            }
        });
    } else {
        obs_frontend_set_current_scene(source);
    }

    obs_frontend_source_list_free(&list);
}

void InputManager::restorePreviousTransition()
{
    if (!restoreTransitionAfterCut_) {
        return;
    }
    restoreTransitionAfterCut_ = false;

    OBSSourceAutoRelease prev = OBSGetStrongRef(savedTransitionBeforeCut_);
    savedTransitionBeforeCut_ = nullptr;
    if (prev) {
        obs_frontend_set_current_transition(prev);
    }
}

void InputManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("InputManager::onFrontendEvent", [&]() {
        auto *self = static_cast<InputManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_FINISHED_LOADING:
        case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
            self->scheduleRefreshInputs();
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
            QMetaObject::invokeMethod(self, &InputManager::onSceneCollectionChanged, Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
        case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
            self->scheduleRefreshTally();
            break;

        case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
            QMetaObject::invokeMethod(self, &InputManager::restorePreviousTransition, Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
            QMetaObject::invokeMethod(self, &InputManager::clearInputs, Qt::QueuedConnection);
            break;

        default:
            break;
        }
    });
}

void InputManager::onSourceRenamed(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("InputManager::onSourceRenamed", [&]() {
        auto *self = static_cast<InputManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) || !cd) {
            return;
        }

        auto *source = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
        if (source && obs_source_is_scene(source)) {
            const char *prevRaw = calldata_string(cd, "prev_name");
            const char *newRaw = calldata_string(cd, "new_name");
            const QString prevName = prevRaw ? QString::fromUtf8(prevRaw) : QString();
            const QString newName = newRaw ? QString::fromUtf8(newRaw) : QString();

            QPointer<InputManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard, prevName, newName]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (!prevName.isEmpty() && !newName.isEmpty()) {
                        if (guard->categoryOverrides_.contains(prevName)) {
                            guard->categoryOverrides_.insert(newName, guard->categoryOverrides_.take(prevName));
                        }
                        if (guard->tagColors_.contains(prevName)) {
                            guard->tagColors_.insert(newName, guard->tagColors_.take(prevName));
                        }
                        if (guard->collapsedInputs_.remove(prevName)) {
                            guard->collapsedInputs_.insert(newName);
                        }
                        if (guard->virtualInputOrigins_.contains(prevName)) {
                            guard->virtualInputOrigins_.insert(newName, guard->virtualInputOrigins_.take(prevName));
                        }
                        for (auto it = guard->virtualInputOrigins_.begin(); it != guard->virtualInputOrigins_.end(); ++it) {
                            if (it.value() == prevName) {
                                it.value() = newName;
                            }
                        }
                        const int orderIdx = guard->inputOrder_.indexOf(prevName);
                        if (orderIdx >= 0) {
                            guard->inputOrder_[orderIdx] = newName;
                        }
                        if (guard->playlistController_) {
                            guard->playlistController_->onSceneRenamed(prevName, newName);
                        }
                        guard->scheduleSaveState();
                    }
                    guard->refreshInputs();
                },
                Qt::QueuedConnection);
        }
    });
}

void InputManager::buildSaveRootObsData(obs_data_t *root) const
{
    if (!root) {
        return;
    }

    OBSDataAutoRelease catsObj = obs_data_create();
    for (auto it = categoryOverrides_.cbegin(); it != categoryOverrides_.cend(); ++it) {
        const QByteArray keyUtf8 = it.key().toUtf8();
        const QByteArray valUtf8 = it.value().toUtf8();
        obs_data_set_string(catsObj, keyUtf8.constData(), valUtf8.constData());
    }
    obs_data_set_obj(root, kCategoriesKeyV2, catsObj);

    OBSDataArrayAutoRelease orderArr = obs_data_array_create();
    for (const QString &name : inputOrder_) {
        OBSDataAutoRelease itemData = obs_data_create();
        const QByteArray nameUtf8 = name.toUtf8();
        obs_data_set_string(itemData, "name", nameUtf8.constData());
        obs_data_array_push_back(orderArr, itemData);
    }
    obs_data_set_array(root, kInputOrderKey, orderArr);

    OBSDataAutoRelease tagsObj = obs_data_create();
    for (auto it = tagColors_.cbegin(); it != tagColors_.cend(); ++it) {
        const QByteArray keyUtf8 = it.key().toUtf8();
        const QByteArray valUtf8 = it.value().toUtf8();
        obs_data_set_string(tagsObj, keyUtf8.constData(), valUtf8.constData());
    }
    obs_data_set_obj(root, kTagColorsKey, tagsObj);

    OBSDataArrayAutoRelease collapsedArr = obs_data_array_create();
    for (const QString &name : collapsedInputs_) {
        OBSDataAutoRelease itemData = obs_data_create();
        const QByteArray nameUtf8 = name.toUtf8();
        obs_data_set_string(itemData, "name", nameUtf8.constData());
        obs_data_array_push_back(collapsedArr, itemData);
    }
    obs_data_set_array(root, kCollapsedInputsKey, collapsedArr);

    OBSDataAutoRelease virtObj = obs_data_create();
    for (auto it = virtualInputOrigins_.cbegin(); it != virtualInputOrigins_.cend(); ++it) {
        const QByteArray keyUtf8 = it.key().toUtf8();
        const QByteArray valUtf8 = it.value().toUtf8();
        obs_data_set_string(virtObj, keyUtf8.constData(), valUtf8.constData());
    }
    obs_data_set_obj(root, kVirtualInputsKey, virtObj);

    if (playlistController_) {
        playlistController_->saveToObsData(root);
    }
}

void InputManager::applyLoadedRootData(obs_data_t *root)
{
    QHash<QString, QString> loadedCats;
    QStringList loadedOrder;
    QHash<QString, QString> loadedTags;
    QSet<QString> loadedCollapsed;
    QHash<QString, QString> loadedVirtuals;
    std::vector<SerializedPlaylistData> loadedPlaylists;

    if (root) {
        const size_t maxEntries = static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems);

        OBSDataAutoRelease catsV2 = obs_data_get_obj(root, kCategoriesKeyV2);
        if (catsV2) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(catsV2)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                const char *val = obs_data_item_get_string(item.get());
                if (key && val) {
                    loadedCats.insert(QString::fromUtf8(key), QString::fromUtf8(val));
                    ++n;
                }
            }
        } else {
            OBSDataAutoRelease catsLegacy = obs_data_get_obj(root, kCategoriesKeyLegacy);
            if (catsLegacy) {
                size_t n = 0;
                for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(catsLegacy)); item && n < maxEntries; item.next()) {
                    const char *key = obs_data_item_get_name(item.get());
                    const QString catId = legacyCategoryIdFromInt(
                        obs_inputswitcher::safeClampInt64ToInt(obs_data_item_get_int(item.get()), 0, 16));
                    if (key && !catId.isEmpty()) {
                        loadedCats.insert(QString::fromUtf8(key), catId);
                        ++n;
                    }
                }
            }
        }

        OBSDataArrayAutoRelease orderArr = obs_data_get_array(root, kInputOrderKey);
        if (orderArr) {
            const size_t count = obs_inputswitcher::safeClampCount(obs_data_array_count(orderArr), maxEntries);
            for (size_t i = 0; i < count; ++i) {
                OBSDataAutoRelease itemData = obs_data_array_item(orderArr, i);
                const char *name = itemData ? obs_data_get_string(itemData, "name") : nullptr;
                if (name && *name) {
                    const QString qName = QString::fromUtf8(name);
                    if (!loadedOrder.contains(qName)) {
                        loadedOrder.append(qName);
                    }
                }
            }
        }

        OBSDataAutoRelease tagsObj = obs_data_get_obj(root, kTagColorsKey);
        if (tagsObj) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(tagsObj)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                const char *val = obs_data_item_get_string(item.get());
                if (key && val && *val) {
                    const QString colorStr = QString::fromUtf8(val).trimmed();
                    if (obs_inputswitcher::isValidHexColor(colorStr)) {
                        loadedTags.insert(QString::fromUtf8(key), colorStr);
                        ++n;
                    }
                }
            }
        }

        OBSDataArrayAutoRelease collapsedArr = obs_data_get_array(root, kCollapsedInputsKey);
        if (collapsedArr) {
            const size_t count = obs_inputswitcher::safeClampCount(obs_data_array_count(collapsedArr), maxEntries);
            for (size_t i = 0; i < count; ++i) {
                OBSDataAutoRelease itemData = obs_data_array_item(collapsedArr, i);
                const char *name = itemData ? obs_data_get_string(itemData, "name") : nullptr;
                if (name && *name) {
                    loadedCollapsed.insert(QString::fromUtf8(name));
                }
            }
        }

        OBSDataAutoRelease virtObj = obs_data_get_obj(root, kVirtualInputsKey);
        if (virtObj) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(virtObj)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                const char *val = obs_data_item_get_string(item.get());
                if (key && val) {
                    loadedVirtuals.insert(QString::fromUtf8(key), QString::fromUtf8(val));
                    ++n;
                }
            }
        }

        loadedPlaylists = PlaylistController::parseFromObsData(root);
        loadedFromObsDataThisCollection_ = true;
    }

    categoryOverrides_ = loadedCats;
    inputOrder_ = loadedOrder;
    tagColors_ = loadedTags;
    collapsedInputs_ = loadedCollapsed;
    virtualInputOrigins_ = loadedVirtuals;
    if (playlistController_) {
        playlistController_->applyLoadedPlaylists(loadedPlaylists);
    }
}

void InputManager::saveStateToSettings() const
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    OBSDataAutoRelease root = obs_data_create();
    buildSaveRootObsData(root.Get());
    const char *rawJson = obs_data_get_json(root.Get());
    if (!rawJson) {
        return;
    }

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString key = QStringLiteral("collectionStateV2/%1").arg(currentObsCollectionKey());
    settings.setValue(key, QByteArray(rawJson));
}

bool InputManager::loadStateFromSettings()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString keyV2 = QStringLiteral("collectionStateV2/%1").arg(currentObsCollectionKey());
    QByteArray rawJson = settings.value(keyV2).toByteArray();
    if (rawJson.isEmpty()) {
        const QString legacyKey = QStringLiteral("collectionState/%1").arg(legacyObsCollectionKey());
        rawJson = settings.value(legacyKey).toByteArray();
    }
    if (rawJson.isEmpty()) {
        return false;
    }

    QString parseErr;
    OBSDataAutoRelease root = obs_inputswitcher::parseObsJsonBounded(
        rawJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
    if (!root) {
        if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid saved input state JSON: %s",
                 parseErr.toUtf8().constData());
        }
        return false;
    }

    applyLoadedRootData(root.Get());
    loadedFromObsDataThisCollection_ = false;
    return true;
}

void InputManager::onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("InputManager::onEarlySaveCallback", [&]() {
        (void)privateData;
        if (!saveData) {
            return;
        }

        if (saving) {
            if (s_activeInputManager && !s_activeInputManager->shutDown_.load(std::memory_order_acquire)) {
                s_activeInputManager->savePending_ = false;
                if (s_activeInputManager->saveDebounceTimer_ &&
                    QThread::currentThread() == s_activeInputManager->thread()) {
                    s_activeInputManager->saveDebounceTimer_->stop();
                }
                OBSDataAutoRelease root = obs_data_create();
                s_activeInputManager->buildSaveRootObsData(root.Get());
                obs_data_set_obj(saveData, kSaveRootKey, root.Get());
                s_activeInputManager->saveStateToSettings();
            }
            return;
        }

        OBSDataAutoRelease root = obs_data_get_obj(saveData, kSaveRootKey);
        const char *rawJson = root ? obs_data_get_json(root.Get()) : nullptr;
        const QByteArray jsonCopy = rawJson ? QByteArray(rawJson) : QByteArray();

        if (!s_activeInputManager || s_activeInputManager->shutDown_.load(std::memory_order_acquire)) {
            s_pendingLoadedJson = jsonCopy;
            return;
        }

        QPointer<InputManager> guard(s_activeInputManager);
        QMetaObject::invokeMethod(
            s_activeInputManager,
            [guard, jsonCopy]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                if (!jsonCopy.isEmpty()) {
                    QString parseErr;
                    OBSDataAutoRelease parsed = obs_inputswitcher::parseObsJsonBounded(
                        jsonCopy, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
                    if (parsed) {
                        guard->applyLoadedRootData(parsed.Get());
                    } else if (!parseErr.isEmpty()) {
                        blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid collection input JSON: %s",
                             parseErr.toUtf8().constData());
                    }
                }
                guard->refreshInputs();
            },
            Qt::QueuedConnection);
    });
}
