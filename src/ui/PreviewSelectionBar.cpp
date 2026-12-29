#include "ui/PreviewSelectionBar.hpp"

#include "core/FilterClipboard.hpp"
#include "core/I18n.hpp"
#include "core/ObsCompat.hpp"
#include "core/SafeCallback.hpp"
#include "ui/ThemeStyle.hpp"

#include <graphics/matrix4.h>
#include <graphics/vec3.h>

#include <QComboBox>
#include <QEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHash>
#include <QLabel>
#include <QMenu>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace i18n = obs_inputswitcher::i18n;

namespace {

constexpr const char *kPrivLayersKey = "inputswitcher_layer_slots";
constexpr int kLayerSlotCount = 10;
constexpr qint64 kItemDataNone = -1;
constexpr qint64 kItemDataMulti = -2;

struct TransformClipboard {
    bool valid = false;
    struct obs_transform_info info {};
    struct obs_sceneitem_crop crop {};
};

TransformClipboard s_transformClipboard;

struct CollectedSceneItem {
    int64_t id = -1;
    QString rawSourceName;
    QString displayLabel;
    bool selected = false;
    bool locked = false;
    bool visible = true;
};

struct vec2 getItemBoxCenter(obs_sceneitem_t *item)
{
    struct matrix4 boxTransform {};
    obs_sceneitem_get_box_transform(item, &boxTransform);
    struct vec3 unitCenter {};
    vec3_set(&unitCenter, 0.5f, 0.5f, 0.0f);
    struct vec3 canvasCenter {};
    vec3_transform(&canvasCenter, &unitCenter, &boxTransform);
    return {canvasCenter.x, canvasCenter.y};
}

QHash<int64_t, int> loadLayerSlotMap(obs_source_t *sceneSource)
{
    QHash<int64_t, int> map;
    if (!sceneSource) {
        return map;
    }
    OBSDataAutoRelease priv = obs_source_get_private_settings(sceneSource);
    if (!priv) {
        return map;
    }
    OBSDataAutoRelease obj = obs_data_get_obj(priv, kPrivLayersKey);
    if (!obj) {
        return map;
    }
    for (int i = 0; i < kLayerSlotCount; ++i) {
        const QByteArray key = QByteArrayLiteral("slot_") + QByteArray::number(i);
        if (obs_data_has_user_value(obj, key.constData())) {
            const int64_t itemId = obs_data_get_int(obj, key.constData());
            if (itemId >= 0) {
                map.insert(itemId, i + 1);
            }
        }
    }
    return map;
}

QString formatSceneItemDisplayName(const QString &sceneName,
                                   const QString &sourceName,
                                   int layerSlotOneBased,
                                   bool locked,
                                   bool visible)
{
    QString base = sourceName;
    const QString mainSuffix = sceneName + QStringLiteral(" [Fonte]");
    if (layerSlotOneBased <= 0 && base == mainSuffix) {
        base = QStringLiteral("%1 (%2)").arg(sceneName, i18n::tr("PreviewBar.MainSourceTag"));
    } else if (layerSlotOneBased > 0) {
        base = QStringLiteral("[L%1] %2").arg(layerSlotOneBased).arg(base);
    }

    if (locked) {
        base += QStringLiteral(" 🔒");
    }
    if (!visible) {
        base += QStringLiteral(" (%1)").arg(i18n::tr("PreviewBar.HiddenTag"));
    }
    return base;
}

std::vector<OBSSceneItem> collectSelectedSceneItems(obs_scene_t *scene)
{
    std::vector<OBSSceneItem> items;
    if (!scene) {
        return items;
    }
    obs_scene_enum_items(
        scene,
        [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            if (item && obs_sceneitem_selected(item)) {
                static_cast<std::vector<OBSSceneItem> *>(param)->emplace_back(item);
            }
            return true;
        },
        &items);
    return items;
}

} // namespace

PreviewSelectionBar::PreviewSelectionBar(QWidget *parent)
    : QFrame(parent)
{
    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
}

PreviewSelectionBar::~PreviewSelectionBar()
{
    shutdown();
}

void PreviewSelectionBar::initialize()
{
    if (initialized_) {
        return;
    }
    initialized_ = true;
    shutDown_.store(false, std::memory_order_release);

    if (!callbackRegistered_) {
        obs_frontend_add_event_callback(&PreviewSelectionBar::onFrontendEvent, this);
        callbackRegistered_ = true;
    }
    rebindPreviewScene();
    refreshFromPreviewScene();
}

void PreviewSelectionBar::shutdown()
{
    if (shutDown_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (callbackRegistered_) {
        obs_frontend_remove_event_callback(&PreviewSelectionBar::onFrontendEvent, this);
        callbackRegistered_ = false;
    }
    sceneSignals_.clear();
    boundSceneWeak_ = nullptr;
    initialized_ = false;
}

void PreviewSelectionBar::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void PreviewSelectionBar::setupUi()
{
    setObjectName(QStringLiteral("PreviewSelectionBar"));
    setFixedHeight(26);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto *lay = new QHBoxLayout(this);
    lay->setContentsMargins(6, 2, 6, 2);
    lay->setSpacing(4);

    inputLabel_ = new QLabel(this);
    inputLabel_->setObjectName(QStringLiteral("PvwInputBadge"));
    inputLabel_->setMinimumWidth(60);
    inputLabel_->setMaximumWidth(175);
    lay->addWidget(inputLabel_, 0);

    selLabel_ = new QLabel(i18n::tr("PreviewBar.SelectedLabel"), this);
    selLabel_->setObjectName(QStringLiteral("PvwSelLabel"));
    lay->addWidget(selLabel_, 0);

    itemCombo_ = new QComboBox(this);
    itemCombo_->setObjectName(QStringLiteral("PvwItemCombo"));
    itemCombo_->setMinimumWidth(130);
    itemCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    itemCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    itemCombo_->setFixedHeight(20);
    itemCombo_->setCursor(Qt::PointingHandCursor);
    connect(itemCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &PreviewSelectionBar::onItemComboActivated);
    lay->addWidget(itemCombo_, 1);

    visBtn_ = new QPushButton(QStringLiteral("👁"), this);
    visBtn_->setObjectName(QStringLiteral("PvwActionBtn"));
    visBtn_->setCheckable(true);
    visBtn_->setFixedSize(26, 20);
    visBtn_->setCursor(Qt::PointingHandCursor);
    visBtn_->setToolTip(i18n::tr("PreviewBar.VisTip"));
    connect(visBtn_, &QPushButton::clicked, this, &PreviewSelectionBar::onVisibilityToggled);
    lay->addWidget(visBtn_, 0);

    lockBtn_ = new QPushButton(QStringLiteral("🔒"), this);
    lockBtn_->setObjectName(QStringLiteral("PvwActionBtn"));
    lockBtn_->setCheckable(true);
    lockBtn_->setFixedSize(26, 20);
    lockBtn_->setCursor(Qt::PointingHandCursor);
    lockBtn_->setToolTip(i18n::tr("PreviewBar.LockTip"));
    connect(lockBtn_, &QPushButton::clicked, this, &PreviewSelectionBar::onLockToggled);
    lay->addWidget(lockBtn_, 0);

    adjustMenuBtn_ = new QPushButton(i18n::tr("PreviewBar.AdjustBtn"), this);
    adjustMenuBtn_->setObjectName(QStringLiteral("PvwActionBtn"));
    adjustMenuBtn_->setFixedHeight(20);
    adjustMenuBtn_->setCursor(Qt::PointingHandCursor);
    adjustMenuBtn_->setToolTip(i18n::tr("PreviewBar.AdjustTip"));
    connect(adjustMenuBtn_, &QPushButton::clicked, this, &PreviewSelectionBar::onAdjustMenuClicked);
    lay->addWidget(adjustMenuBtn_, 0);
}

void PreviewSelectionBar::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);

    setStyleSheet(QStringLiteral(
        "QFrame#PreviewSelectionBar {"
        "  background-color: %1; border-top: 1px solid %2;"
        "  border-bottom-left-radius: 4px; border-bottom-right-radius: 4px;"
        "}"
        "QLabel#PvwInputBadge {"
        "  background-color: %3; color: %4; border: none; border-radius: 4px;"
        "  padding: 1px 7px; font-size: 11px; font-weight: 800;"
        "}"
        "QLabel#PvwSelLabel {"
        "  color: %5; font-size: 11px; font-weight: 600; background: transparent;"
        "}"
        "QComboBox#PvwItemCombo {"
        "  background-color: %6; color: %7; border: 1px solid %8; border-radius: 4px;"
        "  padding: 1px 6px; font-size: 11px;"
        "}"
        "QComboBox#PvwItemCombo:hover:enabled { border-color: %9; }"
        "QPushButton#PvwActionBtn {"
        "  background-color: %10; color: %7; border: 1px solid %8; border-radius: 4px;"
        "  padding: 0px 7px; font-size: 11px; font-weight: 600;"
        "}"
        "QPushButton#PvwActionBtn:hover:enabled { background-color: %11; border-color: %9; }"
        "QPushButton#PvwActionBtn:checked { background-color: %12; border-color: %13; color: %14; }"
        "QPushButton#PvwActionBtn:disabled { color: %15; background-color: %16; border-color: %17; }"
    ).arg(t.pvwTintBg,          // 1
          t.pvwBorder,          // 2
          t.pvwBadgeBg,         // 3
          t.pvwBadgeFg,         // 4
          t.textSecondary,      // 5
          t.bgInput,            // 6
          t.textPrimary,        // 7
          t.borderDefault,      // 8
          t.pvwBorder,          // 9
          t.bgButton,           // 10
          t.bgButtonHover,      // 11
          info.bg,              // 12
          info.border,          // 13
          info.fg,              // 14
          t.textDisabled,       // 15
          t.bgButtonDisabled,   // 16
          t.borderSubtle));     // 17
}

OBSSource PreviewSelectionBar::acquireActivePreviewScene() const
{
    OBSSourceAutoRelease pvw = obs_frontend_get_current_preview_scene();
    if (!pvw) {
        pvw = obs_frontend_get_current_scene();
    }
    return OBSSource(pvw.Get());
}

void PreviewSelectionBar::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("PreviewSelectionBar::onFrontendEvent", [event, privateData]() {
        auto *self = static_cast<PreviewSelectionBar *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
            self->sceneSignals_.clear();
            self->boundSceneWeak_ = nullptr;
            break;
        case OBS_FRONTEND_EVENT_EXIT:
            self->shutdown();
            break;
        case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
        case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED: {
            QPointer<PreviewSelectionBar> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    guard->rebindPreviewScene();
                    guard->refreshFromPreviewScene();
                },
                Qt::QueuedConnection);
            break;
        }
        default:
            break;
        }
    });
}

void PreviewSelectionBar::onSceneSignal(void *privateData, calldata_t *cd)
{
    Q_UNUSED(cd);
    obs_inputswitcher::safeInvoke("PreviewSelectionBar::onSceneSignal", [privateData]() {
        auto *self = static_cast<PreviewSelectionBar *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        self->scheduleRefresh();
    });
}

void PreviewSelectionBar::rebindPreviewScene()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    const OBSSource pvwSrc = acquireActivePreviewScene();
    OBSWeakSource newWeak = pvwSrc ? OBSWeakSource(OBSGetWeakRef(pvwSrc)) : OBSWeakSource();
    if (boundSceneWeak_ == newWeak && !sceneSignals_.empty()) {
        return;
    }

    sceneSignals_.clear();
    boundSceneWeak_ = std::move(newWeak);

    if (!pvwSrc) {
        return;
    }

    signal_handler_t *sh = obs_source_get_signal_handler(pvwSrc);
    if (!sh) {
        return;
    }

    static constexpr const char *kSignals[] = {
        "item_select",
        "item_deselect",
        "item_add",
        "item_remove",
        "item_locked",
        "item_visible",
        "reorder",
        "rename",
    };
    sceneSignals_.reserve(sizeof(kSignals) / sizeof(kSignals[0]));
    for (const char *sigName : kSignals) {
        sceneSignals_.emplace_back(sh, sigName, &PreviewSelectionBar::onSceneSignal, this);
    }
}

void PreviewSelectionBar::scheduleRefresh()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (refreshPending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QPointer<PreviewSelectionBar> guard(this);
    QMetaObject::invokeMethod(
        this,
        [guard]() {
            if (!guard) {
                return;
            }
            guard->refreshPending_.store(false, std::memory_order_release);
            if (!guard->shutDown_.load(std::memory_order_acquire)) {
                guard->refreshFromPreviewScene();
            }
        },
        Qt::QueuedConnection);
}

void PreviewSelectionBar::refreshFromPreviewScene()
{
    if (shutDown_.load(std::memory_order_acquire) || !itemCombo_) {
        return;
    }

    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const QString sceneName = pvwSrc ? QString::fromUtf8(obs_source_get_name(pvwSrc)) : QStringLiteral("—");

    if (inputLabel_) {
        const QString fullBadge = i18n::trFmt("PreviewBar.InputFmt", sceneName);
        const QFontMetrics fm(inputLabel_->font());
        inputLabel_->setText(fm.elidedText(fullBadge, Qt::ElideRight, 165));
        inputLabel_->setToolTip(fullBadge);
    }

    std::vector<CollectedSceneItem> collected;
    QHash<int64_t, int> layerSlotMap;
    if (scene && pvwSrc) {
        layerSlotMap = loadLayerSlotMap(pvwSrc);
        struct EnumCtx {
            std::vector<CollectedSceneItem> *items = nullptr;
            const QHash<int64_t, int> *layerSlots = nullptr;
            QString sceneName;
        } ctx{&collected, &layerSlotMap, sceneName};

        obs_scene_enum_items(
            scene,
            [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
                auto *c = static_cast<EnumCtx *>(param);
                if (!item) {
                    return true;
                }
                obs_source_t *child = obs_sceneitem_get_source(item);
                const QString srcName = child ? QString::fromUtf8(obs_source_get_name(child))
                                              : QStringLiteral("?");
                CollectedSceneItem entry;
                entry.id = obs_sceneitem_get_id(item);
                entry.rawSourceName = srcName;
                entry.selected = obs_sceneitem_selected(item);
                entry.locked = obs_sceneitem_locked(item);
                entry.visible = obs_sceneitem_visible(item);
                const int slotOneBased = c->layerSlots->value(entry.id, 0);
                entry.displayLabel = formatSceneItemDisplayName(
                    c->sceneName, srcName, slotOneBased, entry.locked, entry.visible);
                c->items->push_back(std::move(entry));
                return true;
            },
            &ctx);
    }

    std::reverse(collected.begin(), collected.end());

    int selectedCount = 0;
    int64_t singleSelectedId = -1;
    bool allSelectedLocked = true;
    bool anySelectedVisible = false;
    QStringList selectedNames;
    for (const CollectedSceneItem &it : collected) {
        if (it.selected) {
            ++selectedCount;
            singleSelectedId = it.id;
            if (!it.locked) {
                allSelectedLocked = false;
            }
            if (it.visible) {
                anySelectedVisible = true;
            }
            selectedNames.push_back(it.rawSourceName);
        }
    }
    if (selectedCount == 0) {
        allSelectedLocked = false;
    }

    syncingUi_ = true;
    {
        const QSignalBlocker b(itemCombo_);
        itemCombo_->clear();
        if (selectedCount > 1) {
            const QString multiLabel = i18n::trFmt(
                "PreviewBar.MultiSelectedFmt", selectedCount, selectedNames.join(QStringLiteral(", ")));
            itemCombo_->addItem(multiLabel, QVariant::fromValue<qlonglong>(kItemDataMulti));
        }
        itemCombo_->addItem(i18n::tr("PreviewBar.NoneSelected"), QVariant::fromValue<qlonglong>(kItemDataNone));

        for (const CollectedSceneItem &it : collected) {
            itemCombo_->addItem(it.displayLabel, QVariant::fromValue<qlonglong>(it.id));
        }

        if (selectedCount > 1) {
            itemCombo_->setCurrentIndex(0);
        } else if (selectedCount == 1) {
            const int matchIdx = itemCombo_->findData(QVariant::fromValue<qlonglong>(singleSelectedId));
            itemCombo_->setCurrentIndex(std::max(0, matchIdx));
        } else {
            itemCombo_->setCurrentIndex(0);
        }
        itemCombo_->setEnabled(!collected.empty());
        itemCombo_->setToolTip(itemCombo_->currentText());
    }
    syncingUi_ = false;

    if (visBtn_) {
        const QSignalBlocker b(visBtn_);
        visBtn_->setEnabled(selectedCount > 0);
        visBtn_->setChecked(selectedCount > 0 && anySelectedVisible);
    }
    if (lockBtn_) {
        const QSignalBlocker b(lockBtn_);
        lockBtn_->setEnabled(selectedCount > 0);
        lockBtn_->setChecked(selectedCount > 0 && allSelectedLocked);
    }
    if (adjustMenuBtn_) {
        adjustMenuBtn_->setEnabled(selectedCount > 0);
    }
}

void PreviewSelectionBar::onItemComboActivated(int comboIndex)
{
    if (syncingUi_ || !itemCombo_ || comboIndex < 0) {
        return;
    }
    int64_t chosenId = static_cast<int64_t>(itemCombo_->itemData(comboIndex).toLongLong());
    if (chosenId == kItemDataMulti) {
        return;
    }

    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    if (!scene) {
        return;
    }

    obs_scene_enum_items(
        scene,
        [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            const int64_t targetId = *static_cast<const int64_t *>(param);
            if (item) {
                const bool want = (targetId >= 0) && (obs_sceneitem_get_id(item) == targetId);
                if (obs_sceneitem_selected(item) != want) {
                    obs_sceneitem_select(item, want);
                }
            }
            return true;
        },
        &chosenId);

    scheduleRefresh();
}

void PreviewSelectionBar::onVisibilityToggled(bool visible)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    if (!scene) {
        return;
    }

    for (const OBSSceneItem &item : collectSelectedSceneItems(scene)) {
        obs_sceneitem_set_visible(item.Get(), visible);
    }
    scheduleRefresh();
}

void PreviewSelectionBar::onLockToggled(bool locked)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    if (!scene) {
        return;
    }

    for (const OBSSceneItem &item : collectSelectedSceneItems(scene)) {
        obs_sceneitem_set_locked(item.Get(), locked);
    }
    scheduleRefresh();
}

void PreviewSelectionBar::onAdjustMenuClicked()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.empty()) {
        return;
    }

    const int selectedCount = static_cast<int>(selected.size());
    bool anyUnlocked = false;
    bool allLocked = true;
    bool anyVisible = false;
    bool singleHasInteract = false;

    for (const OBSSceneItem &it : selected) {
        if (obs_sceneitem_locked(it.Get())) {
            // stays allLocked if all are locked
        } else {
            anyUnlocked = true;
            allLocked = false;
        }
        if (obs_sceneitem_visible(it.Get())) {
            anyVisible = true;
        }
    }
    if (selectedCount == 1) {
        obs_source_t *child = obs_sceneitem_get_source(selected.front().Get());
        if (child && (obs_source_get_output_flags(child) & OBS_SOURCE_INTERACTION) != 0) {
            singleHasInteract = true;
        }
    }

    QMenu menu(this);

    // 1. Transform Submenu (classic OBS menu parity)
    QMenu *xformMenu = menu.addMenu(i18n::tr("PreviewBar.Menu.Transform"));

    QAction *editXformAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.EditTransform"));
    editXformAct->setEnabled(selectedCount == 1);
    connect(editXformAct, &QAction::triggered, this, &PreviewSelectionBar::openEditTransform);

    xformMenu->addSeparator();

    QAction *copyXformAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.CopyTransform"));
    copyXformAct->setEnabled(selectedCount == 1);
    connect(copyXformAct, &QAction::triggered, this, &PreviewSelectionBar::copySelectedTransform);

    QAction *pasteXformAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.PasteTransform"));
    pasteXformAct->setEnabled(s_transformClipboard.valid && anyUnlocked);
    connect(pasteXformAct, &QAction::triggered, this, &PreviewSelectionBar::pasteTransformToSelected);

    QAction *resetXformAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.ResetTransform"));
    resetXformAct->setEnabled(anyUnlocked);
    connect(resetXformAct, &QAction::triggered, this, &PreviewSelectionBar::resetSelectedTransform);

    xformMenu->addSeparator();

    QAction *rot90CwAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.Rotate90CW"));
    rot90CwAct->setEnabled(anyUnlocked);
    connect(rot90CwAct, &QAction::triggered, this, [this]() { rotateSelected(90.0f); });

    QAction *rot90CcwAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.Rotate90CCW"));
    rot90CcwAct->setEnabled(anyUnlocked);
    connect(rot90CcwAct, &QAction::triggered, this, [this]() { rotateSelected(-90.0f); });

    QAction *rot180Act = xformMenu->addAction(i18n::tr("PreviewBar.Menu.Rotate180"));
    rot180Act->setEnabled(anyUnlocked);
    connect(rot180Act, &QAction::triggered, this, [this]() { rotateSelected(180.0f); });

    xformMenu->addSeparator();

    QAction *flipHAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.FlipH"));
    flipHAct->setEnabled(anyUnlocked);
    connect(flipHAct, &QAction::triggered, this, [this]() { flipSelected(true); });

    QAction *flipVAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.FlipV"));
    flipVAct->setEnabled(anyUnlocked);
    connect(flipVAct, &QAction::triggered, this, [this]() { flipSelected(false); });

    xformMenu->addSeparator();

    QAction *fitScreenAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.FitToScreen"));
    fitScreenAct->setEnabled(anyUnlocked);
    connect(fitScreenAct, &QAction::triggered, this, [this]() { fitOrStretchSelected(false); });

    QAction *stretchScreenAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.StretchToScreen"));
    stretchScreenAct->setEnabled(anyUnlocked);
    connect(stretchScreenAct, &QAction::triggered, this, [this]() { fitOrStretchSelected(true); });

    QAction *centerScreenAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.CenterScreen"));
    centerScreenAct->setEnabled(anyUnlocked);
    connect(centerScreenAct, &QAction::triggered, this, [this]() { centerSelected(true, true); });

    QAction *centerVertAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.CenterVert"));
    centerVertAct->setEnabled(anyUnlocked);
    connect(centerVertAct, &QAction::triggered, this, [this]() { centerSelected(false, true); });

    QAction *centerHorizAct = xformMenu->addAction(i18n::tr("PreviewBar.Menu.CenterHoriz"));
    centerHorizAct->setEnabled(anyUnlocked);
    connect(centerHorizAct, &QAction::triggered, this, [this]() { centerSelected(true, false); });

    // 2. Order Submenu (classic OBS menu parity)
    QMenu *orderMenu = menu.addMenu(i18n::tr("PreviewBar.Menu.Order"));

    QAction *orderUpAct = orderMenu->addAction(i18n::tr("PreviewBar.Menu.OrderUp"));
    connect(orderUpAct, &QAction::triggered, this, [this]() { moveSelectedOrder(OBS_ORDER_MOVE_UP); });

    QAction *orderDownAct = orderMenu->addAction(i18n::tr("PreviewBar.Menu.OrderDown"));
    connect(orderDownAct, &QAction::triggered, this, [this]() { moveSelectedOrder(OBS_ORDER_MOVE_DOWN); });

    QAction *orderTopAct = orderMenu->addAction(i18n::tr("PreviewBar.Menu.OrderTop"));
    connect(orderTopAct, &QAction::triggered, this, [this]() { moveSelectedOrder(OBS_ORDER_MOVE_TOP); });

    QAction *orderBotAct = orderMenu->addAction(i18n::tr("PreviewBar.Menu.OrderBottom"));
    connect(orderBotAct, &QAction::triggered, this, [this]() { moveSelectedOrder(OBS_ORDER_MOVE_BOTTOM); });

    // 2b. Scale Filter / Blending Mode / Show & Hide Transitions
    obs_sceneitem_t *firstItem = selected.front().Get();
    const enum obs_scale_type curScale = firstItem ? obs_sceneitem_get_scale_filter(firstItem) : OBS_SCALE_DISABLE;
    QMenu *scaleMenu = menu.addMenu(i18n::tr("PreviewBar.Menu.ScaleFilter"));
    static const std::pair<enum obs_scale_type, const char *> kScaleOpts[] = {
        {OBS_SCALE_DISABLE, "Scale.Disable"},
        {OBS_SCALE_POINT, "Scale.Point"},
        {OBS_SCALE_BICUBIC, "Scale.Bicubic"},
        {OBS_SCALE_BILINEAR, "Scale.Bilinear"},
        {OBS_SCALE_LANCZOS, "Scale.Lanczos"},
        {OBS_SCALE_AREA, "Scale.Area"},
    };
    for (const auto &[sType, sKey] : kScaleOpts) {
        QAction *act = scaleMenu->addAction(i18n::tr(sKey));
        act->setCheckable(true);
        act->setChecked(curScale == sType);
        connect(act, &QAction::triggered, this, [this, sType]() {
            const OBSSource pvw = acquireActivePreviewScene();
            obs_scene_t *sc = pvw ? obs_scene_from_source(pvw) : nullptr;
            for (const OBSSceneItem &it : collectSelectedSceneItems(sc)) {
                obs_sceneitem_set_scale_filter(it.Get(), sType);
            }
        });
    }

    const enum obs_blending_type curBlend = firstItem ? obs_sceneitem_get_blending_mode(firstItem) : OBS_BLEND_NORMAL;
    QMenu *blendMenu = menu.addMenu(i18n::tr("PreviewBar.Menu.BlendMode"));
    static const std::pair<enum obs_blending_type, const char *> kBlendOpts[] = {
        {OBS_BLEND_NORMAL, "Blend.Normal"},
        {OBS_BLEND_ADDITIVE, "Blend.Additive"},
        {OBS_BLEND_SUBTRACT, "Blend.Subtract"},
        {OBS_BLEND_SCREEN, "Blend.Screen"},
        {OBS_BLEND_MULTIPLY, "Blend.Multiply"},
        {OBS_BLEND_LIGHTEN, "Blend.Lighten"},
        {OBS_BLEND_DARKEN, "Blend.Darken"},
    };
    for (const auto &[bType, bKey] : kBlendOpts) {
        QAction *act = blendMenu->addAction(i18n::tr(bKey));
        act->setCheckable(true);
        act->setChecked(curBlend == bType);
        connect(act, &QAction::triggered, this, [this, bType]() {
            const OBSSource pvw = acquireActivePreviewScene();
            obs_scene_t *sc = pvw ? obs_scene_from_source(pvw) : nullptr;
            for (const OBSSceneItem &it : collectSelectedSceneItems(sc)) {
                obs_sceneitem_set_blending_mode(it.Get(), bType);
            }
        });
    }

    auto addVisTransSubmenu = [this, &menu, firstItem](bool isShow, const char *titleKey) {
        obs_source_t *curTr = firstItem ? obs_sceneitem_get_transition(firstItem, isShow) : nullptr;
        const char *curId = curTr ? obs_source_get_id(curTr) : "";
        const uint32_t curDur = firstItem ? obs_sceneitem_get_transition_duration(firstItem, isShow) : 0;
        QMenu *sub = menu.addMenu(i18n::tr(titleKey));
        struct TrOpt { const char *id; uint32_t ms; const char *labelKey; };
        static const TrOpt kOpts[] = {
            {"", 0, "Transition.Opt.None"},
            {"fade_transition", 300, "Transition.Opt.Fade300"},
            {"fade_transition", 500, "Transition.Opt.Fade500"},
            {"slide_transition", 300, "Transition.Opt.Slide300"},
            {"swipe_transition", 300, "Transition.Opt.Swipe300"},
        };
        for (const auto &opt : kOpts) {
            QAction *act = sub->addAction(i18n::tr(opt.labelKey));
            act->setCheckable(true);
            const bool matches = (opt.id[0] == '\0')
                ? (!curTr || curId[0] == '\0')
                : (curTr && std::strcmp(curId, opt.id) == 0 && curDur == opt.ms);
            act->setChecked(matches);
            connect(act, &QAction::triggered, this, [this, isShow, id = QString::fromLatin1(opt.id), ms = opt.ms]() {
                const OBSSource pvw = acquireActivePreviewScene();
                obs_scene_t *sc = pvw ? obs_scene_from_source(pvw) : nullptr;
                for (const OBSSceneItem &it : collectSelectedSceneItems(sc)) {
                    if (id.isEmpty()) {
                        obs_sceneitem_set_transition(it.Get(), isShow, nullptr);
                    } else {
                        OBSSourceAutoRelease tr = obs_source_create_private(
                            id.toUtf8().constData(), id.toUtf8().constData(), nullptr);
                        if (tr) {
                            obs_sceneitem_set_transition(it.Get(), isShow, tr.Get());
                            obs_sceneitem_set_transition_duration(it.Get(), isShow, ms);
                        }
                    }
                }
            });
        }
    };
    addVisTransSubmenu(true, "PreviewBar.Menu.ShowTransition");
    addVisTransSubmenu(false, "PreviewBar.Menu.HideTransition");

    menu.addSeparator();

    // 3. Quick Visibility & Lock toggles
    QAction *visAct = menu.addAction(
        i18n::tr(anyVisible ? "PreviewBar.Menu.Hide" : "PreviewBar.Menu.Show"));
    connect(visAct, &QAction::triggered, this, [this, want = !anyVisible]() {
        onVisibilityToggled(want);
    });

    QAction *lockAct = menu.addAction(
        i18n::tr(allLocked ? "PreviewBar.Menu.Unlock" : "PreviewBar.Menu.Lock"));
    connect(lockAct, &QAction::triggered, this, [this, want = !allLocked]() {
        onLockToggled(want);
    });

    menu.addSeparator();

    // 4. Native OBS Source Dialogs (Properties / Filters / Interact)
    QAction *propsAct = menu.addAction(i18n::tr("PreviewBar.Menu.Properties"));
    propsAct->setEnabled(selectedCount == 1);
    connect(propsAct, &QAction::triggered, this, &PreviewSelectionBar::openSelectedProperties);

    QAction *filtersAct = menu.addAction(i18n::tr("PreviewBar.Menu.Filters"));
    filtersAct->setEnabled(selectedCount == 1);
    connect(filtersAct, &QAction::triggered, this, &PreviewSelectionBar::openSelectedFilters);

    QAction *copyFiltAct = menu.addAction(i18n::tr("Card.Menu.CopyFilters"));
    copyFiltAct->setEnabled(selectedCount == 1);
    connect(copyFiltAct, &QAction::triggered, this, [this]() {
        const OBSSource pvw = acquireActivePreviewScene();
        obs_scene_t *sc = pvw ? obs_scene_from_source(pvw) : nullptr;
        const std::vector<OBSSceneItem> sel = collectSelectedSceneItems(sc);
        if (sel.size() == 1 && sel.front()) {
            OBSSource child(obs_sceneitem_get_source(sel.front().Get()));
            obs_inputswitcher::FilterClipboard::copyFromSource(child.Get());
        }
    });

    QAction *pasteFiltAct = menu.addAction(i18n::tr("Card.Menu.PasteFilters"));
    pasteFiltAct->setEnabled(selectedCount == 1 && obs_inputswitcher::FilterClipboard::hasFilters());
    connect(pasteFiltAct, &QAction::triggered, this, [this]() {
        const OBSSource pvw = acquireActivePreviewScene();
        obs_scene_t *sc = pvw ? obs_scene_from_source(pvw) : nullptr;
        const std::vector<OBSSceneItem> sel = collectSelectedSceneItems(sc);
        if (sel.size() == 1 && sel.front()) {
            OBSSource child(obs_sceneitem_get_source(sel.front().Get()));
            obs_inputswitcher::FilterClipboard::pasteToSource(child.Get());
        }
    });

    if (singleHasInteract) {
        QAction *interactAct = menu.addAction(i18n::tr("PreviewBar.Menu.Interact"));
        connect(interactAct, &QAction::triggered, this, &PreviewSelectionBar::openSelectedInteraction);
    }

    if (adjustMenuBtn_) {
        menu.exec(adjustMenuBtn_->mapToGlobal(QPoint(0, adjustMenuBtn_->height())));
    } else {
        menu.exec(QCursor::pos());
    }
}

void PreviewSelectionBar::openEditTransform()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.size() == 1 && selected.front()) {
        obs_frontend_open_sceneitem_edit_transform(selected.front().Get());
    }
}

void PreviewSelectionBar::copySelectedTransform()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.size() != 1 || !selected.front()) {
        return;
    }
    obs_sceneitem_t *item = selected.front().Get();
    obs_inputswitcher::compat::sceneItemGetInfo(item, &s_transformClipboard.info);
    obs_sceneitem_get_crop(item, &s_transformClipboard.crop);
    s_transformClipboard.valid = true;
}

void PreviewSelectionBar::pasteTransformToSelected()
{
    if (!s_transformClipboard.valid) {
        return;
    }
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    for (const OBSSceneItem &it : collectSelectedSceneItems(scene)) {
        obs_sceneitem_t *item = it.Get();
        if (!item || obs_sceneitem_locked(item)) {
            continue;
        }
        obs_inputswitcher::compat::sceneItemSetInfo(item, &s_transformClipboard.info);
        obs_sceneitem_set_crop(item, &s_transformClipboard.crop);
    }
}

void PreviewSelectionBar::resetSelectedTransform()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    for (const OBSSceneItem &it : collectSelectedSceneItems(scene)) {
        obs_sceneitem_t *item = it.Get();
        if (!item || obs_sceneitem_locked(item)) {
            continue;
        }
        struct vec2 zeroPos = {0.0f, 0.0f};
        struct vec2 oneScale = {1.0f, 1.0f};
        struct vec2 zeroBounds = {0.0f, 0.0f};
        struct obs_sceneitem_crop zeroCrop {};
        obs_sceneitem_set_pos(item, &zeroPos);
        obs_sceneitem_set_rot(item, 0.0f);
        obs_sceneitem_set_scale(item, &oneScale);
        obs_sceneitem_set_crop(item, &zeroCrop);
        obs_sceneitem_set_alignment(item, OBS_ALIGN_TOP | OBS_ALIGN_LEFT);
        obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_NONE);
        obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
        obs_sceneitem_set_bounds(item, &zeroBounds);
        obs_inputswitcher::compat::sceneItemSetBoundsCrop(item, false);
    }
}

void PreviewSelectionBar::rotateSelected(float deltaDeg)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    for (const OBSSceneItem &it : collectSelectedSceneItems(scene)) {
        obs_sceneitem_t *item = it.Get();
        if (!item || obs_sceneitem_locked(item)) {
            continue;
        }
        const struct vec2 oldCenter = getItemBoxCenter(item);
        float newRot = std::fmod(obs_sceneitem_get_rot(item) + deltaDeg, 360.0f);
        if (newRot < 0.0f) {
            newRot += 360.0f;
        }
        obs_sceneitem_set_rot(item, newRot);
        const struct vec2 newCenter = getItemBoxCenter(item);
        struct vec2 pos {};
        obs_sceneitem_get_pos(item, &pos);
        pos.x += (oldCenter.x - newCenter.x);
        pos.y += (oldCenter.y - newCenter.y);
        obs_sceneitem_set_pos(item, &pos);
    }
}

void PreviewSelectionBar::flipSelected(bool horizontal)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    for (const OBSSceneItem &it : collectSelectedSceneItems(scene)) {
        obs_sceneitem_t *item = it.Get();
        if (!item || obs_sceneitem_locked(item)) {
            continue;
        }
        const struct vec2 oldCenter = getItemBoxCenter(item);
        struct vec2 scale {};
        obs_sceneitem_get_scale(item, &scale);
        if (horizontal) {
            scale.x = -scale.x;
        } else {
            scale.y = -scale.y;
        }
        obs_sceneitem_set_scale(item, &scale);
        const struct vec2 newCenter = getItemBoxCenter(item);
        struct vec2 pos {};
        obs_sceneitem_get_pos(item, &pos);
        pos.x += (oldCenter.x - newCenter.x);
        pos.y += (oldCenter.y - newCenter.y);
        obs_sceneitem_set_pos(item, &pos);
    }
}

void PreviewSelectionBar::fitOrStretchSelected(bool stretch)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    if (!scene) {
        return;
    }

    struct obs_video_info ovi {};
    if (!obs_get_video_info(&ovi) || ovi.base_width == 0 || ovi.base_height == 0) {
        return;
    }

    const float baseW = static_cast<float>(ovi.base_width);
    const float baseH = static_cast<float>(ovi.base_height);
    const enum obs_bounds_type boundsType = stretch ? OBS_BOUNDS_STRETCH : OBS_BOUNDS_SCALE_INNER;

    for (const OBSSceneItem &it : collectSelectedSceneItems(scene)) {
        obs_sceneitem_t *item = it.Get();
        if (!item || obs_sceneitem_locked(item)) {
            continue;
        }
        struct obs_sceneitem_crop zeroCrop {};
        obs_sceneitem_set_crop(item, &zeroCrop);
        obs_sceneitem_set_rot(item, 0.0f);
        obs_sceneitem_set_alignment(item, OBS_ALIGN_CENTER);
        struct vec2 centerPos = {baseW * 0.5f, baseH * 0.5f};
        obs_sceneitem_set_pos(item, &centerPos);
        obs_sceneitem_set_bounds_type(item, boundsType);
        obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
        struct vec2 bounds = {baseW, baseH};
        obs_sceneitem_set_bounds(item, &bounds);
        obs_inputswitcher::compat::sceneItemSetBoundsCrop(item, false);
    }
}

void PreviewSelectionBar::centerSelected(bool centerHoriz, bool centerVert)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    if (!scene) {
        return;
    }

    struct obs_video_info ovi {};
    if (!obs_get_video_info(&ovi) || ovi.base_width == 0 || ovi.base_height == 0) {
        return;
    }

    const float targetX = static_cast<float>(ovi.base_width) * 0.5f;
    const float targetY = static_cast<float>(ovi.base_height) * 0.5f;

    for (const OBSSceneItem &it : collectSelectedSceneItems(scene)) {
        obs_sceneitem_t *item = it.Get();
        if (!item || obs_sceneitem_locked(item)) {
            continue;
        }
        const struct vec2 curCenter = getItemBoxCenter(item);
        struct vec2 pos {};
        obs_sceneitem_get_pos(item, &pos);
        if (centerHoriz) {
            pos.x += (targetX - curCenter.x);
        }
        if (centerVert) {
            pos.y += (targetY - curCenter.y);
        }
        obs_sceneitem_set_pos(item, &pos);
    }
}

void PreviewSelectionBar::moveSelectedOrder(enum obs_order_movement movement)
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    if (!scene) {
        return;
    }

    std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.empty()) {
        return;
    }
    if (movement == OBS_ORDER_MOVE_UP || movement == OBS_ORDER_MOVE_TOP) {
        std::reverse(selected.begin(), selected.end());
    }
    for (const OBSSceneItem &it : selected) {
        if (it) {
            obs_sceneitem_set_order(it.Get(), movement);
        }
    }
    scheduleRefresh();
}

void PreviewSelectionBar::openSelectedProperties()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.size() == 1 && selected.front()) {
        OBSSource child(obs_sceneitem_get_source(selected.front().Get()));
        if (child) {
            obs_frontend_open_source_properties(child.Get());
        }
    }
}

void PreviewSelectionBar::openSelectedFilters()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.size() == 1 && selected.front()) {
        OBSSource child(obs_sceneitem_get_source(selected.front().Get()));
        if (child) {
            obs_frontend_open_source_filters(child.Get());
        }
    }
}

void PreviewSelectionBar::openSelectedInteraction()
{
    const OBSSource pvwSrc = acquireActivePreviewScene();
    obs_scene_t *scene = pvwSrc ? obs_scene_from_source(pvwSrc) : nullptr;
    const std::vector<OBSSceneItem> selected = collectSelectedSceneItems(scene);
    if (selected.size() == 1 && selected.front()) {
        OBSSource child(obs_sceneitem_get_source(selected.front().Get()));
        if (child && (obs_source_get_output_flags(child.Get()) & OBS_SOURCE_INTERACTION) != 0) {
            obs_frontend_open_source_interaction(child.Get());
        }
    }
}
