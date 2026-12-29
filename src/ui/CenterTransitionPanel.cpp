#include "ui/CenterTransitionPanel.hpp"
#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "ui/LicenseDialog.hpp"
#include "core/ObsCompat.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"
#include "ui/AudioVuMeterWidget.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs-defs.h>
#include <util/base.h>

#include <QAbstractButton>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLayoutItem>
#include <QMainWindow>
#include <QMenu>
#include <QMetaObject>
#include <QPoint>
#include <QPushButton>
#include <QScrollArea>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStyle>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr int kTbarMax = 1024;
constexpr int kTbarLowCancelThreshold = 102;   // ~10% of 1024
constexpr int kTbarHighCommitThreshold = 922; // ~90% of 1024
constexpr int kDefaultTransDurationMs = 300;
constexpr uint32_t kFtbFadeMs = 400;
constexpr int kMasterMeterIntervalMs = 50;
constexpr int kMergeTimerIntervalMs = 16;

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kTransDurationKey = "switcher/transitionDurationMs";
constexpr const char *kSelectedTransitionKey = "switcher/selectedTransitionName";

struct MergeRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct CollectedSceneItem {
    int64_t id = 0;
    OBSSource source;
    OBSSource leafSource;
    obs_transform_info info{};
    obs_sceneitem_crop crop{};
    MergeRect rect{};
    int orderPos = 0;
    bool stretchedNoBounds = false;
};

struct MergeAtomicTickPayload {
    const std::vector<CenterTransitionPanel::MergeItemTrack> *tracks = nullptr;
    float easeT = 0.0f;
    bool restoreOriginal = false;
};

float easeInOutCubic(float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    return (t < 0.5f)
        ? (4.0f * t * t * t)
        : (1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f);
}

float lerpFloat(float a, float b, float t)
{
    return a + (b - a) * t;
}

int lerpCropInt(int a, int b, float t)
{
    return std::max(0, static_cast<int>(std::lround(static_cast<double>(a) + static_cast<double>(b - a) * t)));
}

OBSSource resolvePrimaryLeafSource(obs_source_t *src, int depth = 0)
{
    if (!src || depth >= 4) {
        return OBSSource(src);
    }
    obs_scene_t *subScene = obs_scene_from_source(src);
    if (!subScene) {
        return OBSSource(src);
    }

    struct SingleItemProbe {
        int visibleCount = 0;
        OBSSource firstSource;
    } probe;

    obs_scene_enum_items(
        subScene,
        [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            return obs_inputswitcher::safeInvokeRet("CenterTransitionPanel::resolvePrimaryLeafSource", true, [&]() {
                if (!item || !obs_sceneitem_visible(item)) {
                    return true;
                }
                auto *p = static_cast<SingleItemProbe *>(param);
                ++p->visibleCount;
                if (p->visibleCount == 1) {
                    p->firstSource = OBSSource(obs_sceneitem_get_source(item));
                } else {
                    p->firstSource = nullptr;
                    return false;
                }
                return true;
            });
        },
        &probe);

    if (probe.visibleCount == 1 && probe.firstSource && probe.firstSource.Get() != src) {
        return resolvePrimaryLeafSource(probe.firstSource.Get(), depth + 1);
    }
    return OBSSource(src);
}

MergeRect computeItemRect(obs_sceneitem_t *item,
                          const obs_transform_info &info,
                          const obs_sceneitem_crop &crop,
                          float canvasW,
                          float canvasH,
                          bool *outStretchedNoBounds = nullptr)
{
    float boxW = 0.0f;
    float boxH = 0.0f;
    bool stretched = (info.bounds_type == OBS_BOUNDS_STRETCH);

    if (info.bounds_type != OBS_BOUNDS_NONE) {
        boxW = obs_inputswitcher::safeFiniteClamp(info.bounds.x, 1.0f, 32768.0f, 1.0f);
        boxH = obs_inputswitcher::safeFiniteClamp(info.bounds.y, 1.0f, 32768.0f, 1.0f);
    } else {
        obs_source_t *src = obs_sceneitem_get_source(item);
        const uint32_t rawW = src ? obs_source_get_width(src) : 0;
        const uint32_t rawH = src ? obs_source_get_height(src) : 0;
        const int64_t cropX = static_cast<int64_t>(crop.left) + static_cast<int64_t>(crop.right);
        const int64_t cropY = static_cast<int64_t>(crop.top) + static_cast<int64_t>(crop.bottom);
        const float effW = (rawW > 0 && rawH > 0)
            ? static_cast<float>(std::max<int64_t>(1, static_cast<int64_t>(rawW) - cropX))
            : std::max(1.0f, canvasW - static_cast<float>(cropX));
        const float effH = (rawW > 0 && rawH > 0)
            ? static_cast<float>(std::max<int64_t>(1, static_cast<int64_t>(rawH) - cropY))
            : std::max(1.0f, canvasH - static_cast<float>(cropY));
        const float sx = obs_inputswitcher::safeFiniteClamp(std::fabs(info.scale.x), 0.001f, 1000.0f, 1.0f);
        const float sy = obs_inputswitcher::safeFiniteClamp(std::fabs(info.scale.y), 0.001f, 1000.0f, 1.0f);
        boxW = obs_inputswitcher::safeFiniteClamp(effW * sx, 1.0f, 32768.0f, 1.0f);
        boxH = obs_inputswitcher::safeFiniteClamp(effH * sy, 1.0f, 32768.0f, 1.0f);
        if (std::fabs(sx - sy) > 0.02f) {
            stretched = true;
        }
    }

    if (outStretchedNoBounds) {
        *outStretchedNoBounds = stretched;
    }

    float anchorX = boxW * 0.5f;
    if (info.alignment & OBS_ALIGN_LEFT) {
        anchorX = 0.0f;
    } else if (info.alignment & OBS_ALIGN_RIGHT) {
        anchorX = boxW;
    }

    float anchorY = boxH * 0.5f;
    if (info.alignment & OBS_ALIGN_TOP) {
        anchorY = 0.0f;
    } else if (info.alignment & OBS_ALIGN_BOTTOM) {
        anchorY = boxH;
    }

    const float posX = obs_inputswitcher::safeFiniteClamp(info.pos.x, -32768.0f, 32768.0f, 0.0f);
    const float posY = obs_inputswitcher::safeFiniteClamp(info.pos.y, -32768.0f, 32768.0f, 0.0f);
    return MergeRect{posX - anchorX, posY - anchorY, boxW, boxH};
}

std::vector<CollectedSceneItem> collectVisibleSceneItems(obs_scene_t *scene, float canvasW, float canvasH)
{
    struct EnumData {
        float canvasW = 1920.0f;
        float canvasH = 1080.0f;
        std::vector<CollectedSceneItem> items;
    } data{canvasW, canvasH, {}};

    if (!scene) {
        return data.items;
    }

    obs_scene_enum_items(
        scene,
        [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            return obs_inputswitcher::safeInvokeRet("CenterTransitionPanel::collectVisibleSceneItems", true, [&]() {
                if (!item || !obs_sceneitem_visible(item)) {
                    return true;
                }
                obs_source_t *src = obs_sceneitem_get_source(item);
                if (!src) {
                    return true;
                }

                auto *d = static_cast<EnumData *>(param);
                CollectedSceneItem entry;
                entry.id = obs_sceneitem_get_id(item);
                entry.source = OBSSource(src);
                entry.leafSource = resolvePrimaryLeafSource(src);
                obs_inputswitcher::compat::sceneItemGetInfo(item, &entry.info);
                obs_sceneitem_get_crop(item, &entry.crop);
                entry.rect = computeItemRect(
                    item, entry.info, entry.crop, d->canvasW, d->canvasH, &entry.stretchedNoBounds);
                entry.orderPos = obs_sceneitem_get_order_position(item);
                d->items.push_back(std::move(entry));
                return true;
            });
        },
        &data);

    return data.items;
}

bool sourcesMatchDirectly(const CollectedSceneItem &a, const CollectedSceneItem &b)
{
    return a.source && a.source.Get() == b.source.Get();
}

bool sourcesMatchByLeaf(const CollectedSceneItem &a, const CollectedSceneItem &b)
{
    if (!a.source || !b.source) {
        return false;
    }
    return (a.leafSource && a.leafSource.Get() == b.source.Get()) ||
           (b.leafSource && a.source.Get() == b.leafSource.Get()) ||
           (a.leafSource && b.leafSource && a.leafSource.Get() == b.leafSource.Get());
}

void mergeAtomicUpdateCallback(void *param, obs_scene_t *scene)
{
    obs_inputswitcher::safeInvoke("CenterTransitionPanel::mergeAtomicUpdateCallback", [&]() {
        auto *payload = static_cast<MergeAtomicTickPayload *>(param);
        if (!payload || !payload->tracks || !scene) {
            return;
        }

        for (const auto &track : *payload->tracks) {
            obs_sceneitem_t *item = obs_scene_find_sceneitem_by_id(scene, track.itemId);
            if (!item) {
                continue;
            }

            obs_sceneitem_defer_update_begin(item);
            if (payload->restoreOriginal) {
                obs_sceneitem_set_crop(item, &track.origCrop);
                obs_inputswitcher::compat::sceneItemSetInfo(item, &track.origInfo);
                if (track.movedToTop && track.origOrderPos >= 0) {
                    obs_sceneitem_set_order_position(item, track.origOrderPos);
                }
            } else {
                const float t = payload->easeT;
                obs_sceneitem_crop curCrop{};
                curCrop.left = lerpCropInt(track.startCrop.left, track.targetCrop.left, t);
                curCrop.top = lerpCropInt(track.startCrop.top, track.targetCrop.top, t);
                curCrop.right = lerpCropInt(track.startCrop.right, track.targetCrop.right, t);
                curCrop.bottom = lerpCropInt(track.startCrop.bottom, track.targetCrop.bottom, t);
                obs_sceneitem_set_crop(item, &curCrop);

                obs_transform_info curInfo{};
                curInfo.pos.x = lerpFloat(track.startX, track.targetX, t);
                curInfo.pos.y = lerpFloat(track.startY, track.targetY, t);
                curInfo.rot = lerpFloat(track.startRot, track.targetRot, t);
                curInfo.scale.x = 1.0f;
                curInfo.scale.y = 1.0f;
                curInfo.alignment = OBS_ALIGN_LEFT | OBS_ALIGN_TOP;
                curInfo.bounds_type = track.animateBoundsType;
                curInfo.bounds_alignment = OBS_ALIGN_CENTER;
                curInfo.bounds.x = std::max(1.0f, lerpFloat(track.startW, track.targetW, t));
                curInfo.bounds.y = std::max(1.0f, lerpFloat(track.startH, track.targetH, t));
                obs_inputswitcher::compat::setTransformCropToBounds(curInfo, track.animateCropToBounds);
                obs_inputswitcher::compat::sceneItemSetInfo(item, &curInfo);
            }
            obs_sceneitem_defer_update_end(item);
            obs_sceneitem_force_update_transform(item);
        }
    });
}

CenterTransitionPanel::MergeItemTrack buildMergeTrack(size_t sceneItemIndex,
                                                     int64_t targetItemId,
                                                     const obs_transform_info &origInfo,
                                                     const obs_sceneitem_crop &origCrop,
                                                     int origOrderPos,
                                                     bool movedToTop,
                                                     const MergeRect &startRect,
                                                     const obs_sceneitem_crop &startCrop,
                                                     float startRot,
                                                     bool startBoundsCrop,
                                                     bool startStretched,
                                                     const MergeRect &targetRect,
                                                     const obs_sceneitem_crop &targetCrop,
                                                     float targetRot,
                                                     bool targetBoundsCrop,
                                                     bool targetStretched)
{
    CenterTransitionPanel::MergeItemTrack track;
    track.sceneItemIndex = sceneItemIndex;
    track.itemId = targetItemId;
    track.origInfo = origInfo;
    track.origCrop = origCrop;
    track.origOrderPos = origOrderPos;
    track.movedToTop = movedToTop;

    track.startX = startRect.x;
    track.startY = startRect.y;
    track.startW = startRect.w;
    track.startH = startRect.h;
    track.startRot = startRot;
    track.startCrop = startCrop;

    track.targetX = targetRect.x;
    track.targetY = targetRect.y;
    track.targetW = targetRect.w;
    track.targetH = targetRect.h;
    track.targetRot = targetRot;
    track.targetCrop = targetCrop;

    track.animateCropToBounds = (startBoundsCrop || targetBoundsCrop);
    if (track.animateCropToBounds) {
        track.animateBoundsType = OBS_BOUNDS_SCALE_OUTER;
    } else if (startStretched || targetStretched) {
        track.animateBoundsType = OBS_BOUNDS_STRETCH;
    } else {
        track.animateBoundsType = OBS_BOUNDS_SCALE_INNER;
    }
    return track;
}

OBSSource getLiveProgramSceneSource()
{
    OBSSourceAutoRelease cur = obs_get_output_source(0);
    if (!cur) {
        cur = obs_frontend_get_current_transition();
    }

    int safety = 0;
    while (cur && obs_source_get_type(cur.Get()) == OBS_SOURCE_TYPE_TRANSITION && safety++ < 8) {
        obs_source_t *next = obs_transition_get_active_source(cur.Get());
        if (!next) {
            next = obs_transition_get_source(cur.Get(), OBS_TRANSITION_SOURCE_B);
        }
        if (!next) {
            next = obs_transition_get_source(cur.Get(), OBS_TRANSITION_SOURCE_A);
        }
        cur = next;
    }

    return OBSSource(cur.Get());
}

obs_source_t *findTransitionById(struct obs_frontend_source_list *list, const char *targetId)
{
    if (!list || !targetId) {
        return nullptr;
    }
    for (size_t i = 0; i < list->sources.num; ++i) {
        obs_source_t *src = list->sources.array[i];
        if (!src) {
            continue;
        }
        const char *id = obs_source_get_unversioned_id(src);
        if (id && std::strcmp(id, targetId) == 0) {
            return src;
        }
    }
    return nullptr;
}

obs_source_t *findTransitionByName(struct obs_frontend_source_list *list, const QString &targetName)
{
    if (!list || targetName.isEmpty()) {
        return nullptr;
    }
    const QByteArray targetUtf8 = targetName.toUtf8();
    for (size_t i = 0; i < list->sources.num; ++i) {
        obs_source_t *src = list->sources.array[i];
        if (!src) {
            continue;
        }
        const char *name = obs_source_get_name(src);
        if (name && targetUtf8 == name) {
            return src;
        }
    }
    return nullptr;
}

obs_source_t *findFirstNonCutTransition(struct obs_frontend_source_list *list)
{
    if (!list) {
        return nullptr;
    }
    for (size_t i = 0; i < list->sources.num; ++i) {
        obs_source_t *src = list->sources.array[i];
        if (!src) {
            continue;
        }
        const char *id = obs_source_get_unversioned_id(src);
        if (!id || std::strcmp(id, "cut_transition") != 0) {
            return src;
        }
    }
    return nullptr;
}

} // namespace

CenterTransitionPanel::CenterTransitionPanel(QWidget *parent)
    : QWidget(parent)
{
    setupUi();
    applyStyle();
    ThemeStyle::connectThemeChanged(this, [this]() { applyStyle(); });

    obs_frontend_add_event_callback(&CenterTransitionPanel::onFrontendEvent, this);
    callbackRegistered_ = true;

    syncTbarState();
}

CenterTransitionPanel::~CenterTransitionPanel()
{
    shutdown();
}

void CenterTransitionPanel::setObsTbar(QSlider *obsTbar)
{
    obsTbar_ = obsTbar;
}

void CenterTransitionPanel::setDskEngine(DskEngine *dskEngine)
{
    if (dskEngine_ == dskEngine) {
        syncDskButtons();
        return;
    }

    if (dskEngine_) {
        disconnect(dskEngine_, &DskEngine::slotsChanged, this, &CenterTransitionPanel::syncDskButtons);
    }

    dskEngine_ = dskEngine;
    if (dskEngine_) {
        connect(dskEngine_, &DskEngine::slotsChanged, this, &CenterTransitionPanel::syncDskButtons);
    }
    syncDskButtons();
}

void CenterTransitionPanel::setAudioBusManager(AudioBusManager *audioBusManager)
{
    audioBusManager_ = audioBusManager;
    if (!masterMeterTimer_) {
        masterMeterTimer_ = new QTimer(this);
        masterMeterTimer_->setInterval(kMasterMeterIntervalMs);
        connect(masterMeterTimer_, &QTimer::timeout, this, &CenterTransitionPanel::onMasterMeterTick);
    }

    if (audioBusManager_ && !shutDown_) {
        if (isVisible() && !masterMeterTimer_->isActive()) {
            masterMeterTimer_->start();
        }
        if (isVisible()) {
            onMasterMeterTick();
        }
    } else {
        masterMeterTimer_->stop();
        if (masterVuMeter_) {
            masterVuMeter_->setExternalLevels(0.0f, 0.0f);
        }
    }
}

void CenterTransitionPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (!shutDown_ && audioBusManager_ && masterMeterTimer_ && !masterMeterTimer_->isActive()) {
        masterMeterTimer_->start();
        onMasterMeterTick();
    }
}

void CenterTransitionPanel::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (masterMeterTimer_ && masterMeterTimer_->isActive()) {
        masterMeterTimer_->stop();
    }
}

void CenterTransitionPanel::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyStyle();
    }
}

void CenterTransitionPanel::onMasterMeterTick()
{
    if (!masterVuMeter_ || !audioBusManager_ || !isVisible()) {
        return;
    }
    const auto [peakL, peakR] = audioBusManager_->takeBusPeakLevels(0);
    masterVuMeter_->setMuted(audioBusManager_->isBusMuted(0));
    masterVuMeter_->setExternalLevels(peakL, peakR);
}

void CenterTransitionPanel::shutdown()
{
    if (shutDown_) {
        return;
    }
    shutDown_ = true;

    if (masterMeterTimer_) {
        masterMeterTimer_->stop();
    }

    if (callbackRegistered_) {
        obs_frontend_remove_event_callback(&CenterTransitionPanel::onFrontendEvent, this);
        callbackRegistered_ = false;
    }

    finishActiveMerge(false);
    restoreSelectedTransition();
    releaseFtb();
}

void CenterTransitionPanel::setupUi()
{
    setObjectName(QStringLiteral("CenterTransitionPanel"));
    setFixedWidth(144);

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const int savedDuration = std::clamp(
        settings.value(QString::fromLatin1(kTransDurationKey), kDefaultTransDurationMs).toInt(),
        50, 5000);
    selectedTransitionName_ = settings.value(QString::fromLatin1(kSelectedTransitionKey)).toString();

    auto *rootLayout = new QHBoxLayout(this);
    rootLayout->setContentsMargins(6, 8, 6, 8);
    rootLayout->setSpacing(6);

    auto *layout = new QVBoxLayout();
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(6);

    layout->addStretch(1);

    namespace i18n = obs_inputswitcher::i18n;

    cutBtn_ = new QPushButton(i18n::tr("Transition.Cut"), this);
    cutBtn_->setObjectName(QStringLiteral("CenterCutButton"));
    cutBtn_->setFixedHeight(28);
    cutBtn_->setCursor(Qt::PointingHandCursor);
    cutBtn_->setToolTip(i18n::tr("Transition.CutTip"));
    connect(cutBtn_, &QPushButton::clicked, this, &CenterTransitionPanel::onCutClicked);
    layout->addWidget(cutBtn_);

    transBtn_ = new QPushButton(i18n::tr("Transition.Trans"), this);
    transBtn_->setObjectName(QStringLiteral("CenterTransButton"));
    transBtn_->setFixedHeight(28);
    transBtn_->setCursor(Qt::PointingHandCursor);
    transBtn_->setToolTip(i18n::tr("Transition.TransTip"));
    connect(transBtn_, &QPushButton::clicked, this, &CenterTransitionPanel::onTransClicked);
    layout->addWidget(transBtn_);

    mergeBtn_ = new QPushButton(i18n::tr("Transition.Merge"), this);
    mergeBtn_->setObjectName(QStringLiteral("CenterMergeButton"));
    mergeBtn_->setFixedHeight(28);
    mergeBtn_->setCursor(Qt::PointingHandCursor);
    mergeBtn_->setToolTip(i18n::tr("Transition.MergeTip"));
    connect(mergeBtn_, &QPushButton::clicked, this, &CenterTransitionPanel::onMergeClicked);
    layout->addWidget(mergeBtn_);

    // Botões individuais dinâmicos para cada transição configurável do OBS (Slide, Stinger, Swipe...)
    customTransitionsArea_ = new QScrollArea(this);
    customTransitionsArea_->setObjectName(QStringLiteral("CenterCustomTransArea"));
    customTransitionsArea_->setFrameShape(QFrame::NoFrame);
    customTransitionsArea_->setWidgetResizable(true);
    customTransitionsArea_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    customTransitionsArea_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    customTransitionsArea_->setVisible(false);

    customTransitionsContainer_ = new QWidget(customTransitionsArea_);
    customTransitionsContainer_->setObjectName(QStringLiteral("CenterCustomTransContainer"));
    customTransitionsLayout_ = new QVBoxLayout(customTransitionsContainer_);
    customTransitionsLayout_->setContentsMargins(0, 0, 0, 0);
    customTransitionsLayout_->setSpacing(4);
    customTransitionsArea_->setWidget(customTransitionsContainer_);
    layout->addWidget(customTransitionsArea_);

    addTransitionBtn_ = new QPushButton(i18n::tr("Transition.AddBtn"), this);
    addTransitionBtn_->setObjectName(QStringLiteral("CenterAddTransButton"));
    addTransitionBtn_->setFixedHeight(22);
    addTransitionBtn_->setCursor(Qt::PointingHandCursor);
    addTransitionBtn_->setToolTip(i18n::tr("Transition.AddBtnTip"));
    connect(addTransitionBtn_, &QPushButton::clicked, this, [this]() {
        showAddTransitionMenu(addTransitionBtn_->mapToGlobal(QPoint(0, addTransitionBtn_->height())));
    });
    layout->addWidget(addTransitionBtn_);

    durationSpin_ = new QSpinBox(this);
    durationSpin_->setObjectName(QStringLiteral("CenterDurationSpin"));
    durationSpin_->setRange(50, 5000);
    durationSpin_->setSingleStep(50);
    durationSpin_->setSuffix(QStringLiteral(" ms"));
    durationSpin_->setValue(savedDuration);
    durationSpin_->setAlignment(Qt::AlignCenter);
    durationSpin_->setFixedHeight(26);
    durationSpin_->setToolTip(i18n::tr("Transition.DurationTip"));
    connect(durationSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, &CenterTransitionPanel::onDurationChanged);
    layout->addWidget(durationSpin_);

    ftbBtn_ = new QPushButton(i18n::tr("Transition.Ftb"), this);
    ftbBtn_->setObjectName(QStringLiteral("CenterFtbButton"));
    ftbBtn_->setCheckable(true);
    ftbBtn_->setFixedHeight(26);
    ftbBtn_->setCursor(Qt::PointingHandCursor);
    ftbBtn_->setToolTip(i18n::tr("Transition.FtbTip"));
    connect(ftbBtn_, &QPushButton::toggled, this, &CenterTransitionPanel::onFtbToggled);
    layout->addWidget(ftbBtn_);

    // Botões dedicados DSK 1..4 (Overlay ON AIR no Program)
    auto *dskGrid = new QGridLayout();
    dskGrid->setContentsMargins(0, 2, 0, 2);
    dskGrid->setSpacing(4);
    for (int slot = 0; slot < 4; ++slot) {
        auto *dskBtn = new QPushButton(i18n::trFmt("Common.DskN", slot + 1), this);
        dskBtn->setObjectName(QStringLiteral("CenterDskButton"));
        dskBtn->setCheckable(true);
        dskBtn->setEnabled(false);
        dskBtn->setProperty("assigned", false);
        dskBtn->setFixedHeight(24);
        dskBtn->setCursor(Qt::PointingHandCursor);
        dskBtn->setToolTip(i18n::trFmt("Transition.DskUnassignedTip", slot + 1));
        connect(dskBtn, &QPushButton::clicked, this, [this, slot]() {
            if (!dskEngine_) {
                return;
            }
            if (!dskEngine_->isSlotAllowedByLicense(slot)) {
                LicenseDialog::showForFeature(
                    this, obs_inputswitcher::i18n::tr("License.ProLock.Dsk"));
                syncDskButtons();
                return;
            }
            dskEngine_->toggleSlotOnAir(slot);
        });
        dskButtons_[static_cast<size_t>(slot)] = dskBtn;
        dskGrid->addWidget(dskBtn, slot / 2, slot % 2);
    }
    layout->addLayout(dskGrid);

    tbarSlider_ = new QSlider(Qt::Vertical, this);
    tbarSlider_->setObjectName(QStringLiteral("CenterTbarSlider"));
    tbarSlider_->setRange(0, kTbarMax);
    tbarSlider_->setValue(0);
    tbarSlider_->setFixedWidth(74);
    tbarSlider_->setMinimumHeight(92);
    tbarSlider_->setMaximumHeight(170);
    tbarSlider_->setCursor(Qt::PointingHandCursor);
    tbarSlider_->setToolTip(i18n::tr("Transition.TbarTip"));
    connect(tbarSlider_, &QSlider::sliderPressed, this, [this]() {
        finishActiveMerge(false);
        draggingTbar_ = true;
        lastTbarValue_ = tbarSlider_->value();
        if (!tbarParked_) {
            ensureSelectedTransitionActive(durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs);
            if (obsTbar_) {
                obsTbarStartAtMax_ = (obsTbar_->value() > (obsTbar_->maximum() / 2));
            } else {
                obsTbarStartAtMax_ = false;
            }
        }
        if (obsTbar_) {
            emit obsTbar_->sliderPressed();
        }
    });
    connect(tbarSlider_, &QSlider::sliderMoved, this, &CenterTransitionPanel::onTbarMoved);
    connect(tbarSlider_, &QSlider::sliderReleased, this, &CenterTransitionPanel::onTbarReleased);
    layout->addWidget(tbarSlider_, 0, Qt::AlignHCenter);

    layout->addStretch(1);
    rootLayout->addLayout(layout, 1);

    // Coluna dedicada ao VU Meter estéreo do Bus Master (M) entre PVW e PGM
    auto *meterCol = new QVBoxLayout();
    meterCol->setContentsMargins(0, 4, 0, 4);
    meterCol->setSpacing(4);

    masterBadge_ = new QLabel(QStringLiteral("M"), this);
    masterBadge_->setObjectName(QStringLiteral("CenterMasterBadge"));
    masterBadge_->setAlignment(Qt::AlignCenter);
    masterBadge_->setFixedSize(18, 18);
    masterBadge_->setToolTip(i18n::tr("Transition.MasterBadgeTip"));
    meterCol->addWidget(masterBadge_, 0, Qt::AlignHCenter);

    masterVuMeter_ = new AudioVuMeterWidget(this);
    masterVuMeter_->setExternalMode(true);
    masterVuMeter_->setFixedWidth(16);
    masterVuMeter_->setToolTip(i18n::tr("Transition.MasterVuTip"));
    meterCol->addWidget(masterVuMeter_, 1, Qt::AlignHCenter);

    rootLayout->addLayout(meterCol);
    rebuildCustomTransitionButtons();
}

void CenterTransitionPanel::applyStyle()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();

    QString qss;
    qss.reserve(2600);
    qss += QStringLiteral(
        "QWidget#CenterTransitionPanel {"
        "  background-color: %1; border: 1px solid %2; border-radius: 7px;"
        "}"
        "QLabel#CenterMasterBadge {"
        "  background-color: %3; border: 1px solid %4; color: %5;"
        "  font-size: 10px; font-weight: bold; border-radius: 4px; padding: 1px 4px;"
        "}"
    ).arg(t.bgSurface, t.borderSubtle, t.accent, t.accentBorder, t.accentText);

    qss += QStringLiteral(
        "QPushButton#CenterCutButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 5px; font-size: 12px; font-weight: bold;"
        "}"
        "QPushButton#CenterCutButton:hover { background-color: %4; }"
        "QPushButton#CenterCutButton:pressed { background-color: %5; }"
        "QPushButton#CenterTransButton {"
        "  background-color: %6; color: %2; border: 1px solid %7;"
        "  border-radius: 5px; font-size: 12px; font-weight: bold;"
        "}"
        "QPushButton#CenterTransButton:hover { background-color: %8; }"
        "QPushButton#CenterTransButton:pressed { background-color: %9; }"
    ).arg(t.cutKeyBg, t.onAirFg, t.cutKeyBorder, t.cutKeyHover, t.cutKeyPressed,
          t.transKeyBg, t.transKeyBorder, t.transKeyHover, t.transKeyPressed);

    qss += QStringLiteral(
        "QPushButton#CenterMergeButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 5px; font-size: 12px; font-weight: bold;"
        "}"
        "QPushButton#CenterMergeButton:hover { background-color: %4; }"
        "QPushButton#CenterMergeButton:pressed { background-color: %5; }"
        "QSpinBox#CenterDurationSpin {"
        "  background-color: %6; color: %7; border: 1px solid %8;"
        "  border-radius: 4px; font-size: 11px; font-weight: 600; padding: 1px 4px;"
        "}"
        "QSpinBox#CenterDurationSpin:focus { border-color: %9; }"
        "QScrollArea#CenterCustomTransArea, QWidget#CenterCustomTransContainer {"
        "  background: transparent; border: none;"
        "}"
        "QPushButton#CenterCustomTransButton {"
        "  background-color: %10; color: %7; border: 1px solid %8;"
        "  border-radius: 5px; font-size: 11px; font-weight: 600; padding: 1px 4px;"
        "}"
        "QPushButton#CenterCustomTransButton:hover { background-color: %11; }"
        "QPushButton#CenterCustomTransButton[tbarActive=\"true\"] { border-color: %12; }"
        "QPushButton#CenterCustomTransConfigBtn {"
        "  background-color: %6; color: %13; border: 1px solid %8;"
        "  border-radius: 5px; font-size: 11px; padding: 0px;"
        "}"
        "QPushButton#CenterCustomTransConfigBtn:hover { border-color: %9; color: %7; }"
        "QPushButton#CenterAddTransButton {"
        "  background-color: transparent; color: %13; border: 1px dashed %8;"
        "  border-radius: 5px; font-size: 10px; font-weight: 600; padding: 1px 4px;"
        "}"
        "QPushButton#CenterAddTransButton:hover { background-color: %11; border-color: %9; color: %7; }"
    ).arg(t.mergeKeyBg, t.onAirFg, t.mergeKeyBorder, t.mergeKeyHover, t.mergeKeyPressed,
          t.bgInput, t.textPrimary, t.borderDefault, t.borderFocus)
     .arg(t.bgButton, t.bgButtonHover, t.accentBorder, t.textMuted);

    qss += QStringLiteral(
        "QPushButton#CenterFtbButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 5px; font-size: 11px; font-weight: bold;"
        "}"
        "QPushButton#CenterFtbButton:hover { background-color: %4; }"
        "QPushButton#CenterFtbButton:checked {"
        "  background-color: %5; border-color: %6; color: %7;"
        "}"
        "QPushButton#CenterDskButton {"
        "  background-color: %8; color: %9; border: 1px solid %3;"
        "  border-radius: 3px; font-size: 10px; font-weight: 600; padding: 1px 2px;"
        "}"
    ).arg(t.bgButton, t.textPrimary, t.borderDefault, t.bgButtonHover,
          t.ftbActiveBg, t.ftbActiveBorder, t.onAirFg, t.bgSurface, t.textMuted);

    qss += QStringLiteral(
        "QPushButton#CenterDskButton[assigned=\"true\"] {"
        "  background-color: %1; color: %2; border-color: %3;"
        "}"
        "QPushButton#CenterDskButton[assigned=\"true\"]:hover { background-color: %4; }"
        "QPushButton#CenterDskButton:checked {"
        "  background-color: %5; border-color: %6; color: %7; font-weight: bold;"
        "}"
    ).arg(t.bgButton, t.dskOccupiedFg, t.dskOccupiedBorder, t.bgButtonHover,
          t.dskOnAirBg, t.dskOnAirBorder, t.onAirFg);

    qss += QStringLiteral(
        "QPushButton#CenterDskButton:disabled {"
        "  background-color: %1; border-color: %2; color: %3;"
        "}"
        "QSlider#CenterTbarSlider::groove:vertical {"
        "  width: 10px; background: %4; border: 1px solid %5; border-radius: 5px;"
        "}"
        "QSlider#CenterTbarSlider::add-page:vertical { background: %6; border-radius: 5px; }"
        "QSlider#CenterTbarSlider::handle:vertical {"
        "  background: %7; border: 1px solid %8; height: 20px; margin: 0 -24px; border-radius: 8px;"
        "}"
    ).arg(t.bgButtonDisabled, t.borderSubtle, t.textDisabled,
          t.sliderGroove, t.borderDefault, t.tbarFill, t.tbarHandleGradient, t.sliderHandleBorder);

    setStyleSheet(qss);
}

void CenterTransitionPanel::rebuildCustomTransitionButtons()
{
    if (!customTransitionsLayout_ || !customTransitionsContainer_ || !customTransitionsArea_) {
        return;
    }

    namespace i18n = obs_inputswitcher::i18n;

    while (QLayoutItem *item = customTransitionsLayout_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            delete w;
        }
        delete item;
    }

    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);

    bool selectedStillExists = false;
    int customCount = 0;
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *src = list.sources.array[i];
        if (!src) {
            continue;
        }
        const char *rawName = obs_source_get_name(src);
        const QString name = rawName ? QString::fromUtf8(rawName) : QString();
        if (name.isEmpty()) {
            continue;
        }
        if (!selectedTransitionName_.isEmpty() && name == selectedTransitionName_) {
            selectedStillExists = true;
        }
        if (!obs_source_configurable(src)) {
            continue;
        }

        auto *row = new QWidget(customTransitionsContainer_);
        row->setFixedHeight(24);
        auto *rowLayout = new QHBoxLayout(row);
        rowLayout->setContentsMargins(0, 0, 0, 0);
        rowLayout->setSpacing(2);

        auto *btn = new QPushButton(name, row);
        btn->setObjectName(QStringLiteral("CenterCustomTransButton"));
        btn->setFixedHeight(24);
        btn->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setProperty("transitionName", name);
        btn->setProperty("tbarActive", !selectedTransitionName_.isEmpty() && name == selectedTransitionName_);
        btn->setToolTip(i18n::trFmt("Transition.CustomBtnTip", name));
        connect(btn, &QPushButton::clicked, this, [this, name]() {
            executeTransitionByName(name);
        });

        auto *cfgBtn = new QPushButton(QStringLiteral("⚙"), row);
        cfgBtn->setObjectName(QStringLiteral("CenterCustomTransConfigBtn"));
        cfgBtn->setFixedSize(22, 24);
        cfgBtn->setCursor(Qt::PointingHandCursor);
        cfgBtn->setToolTip(i18n::trFmt("Transition.CustomConfigTip", name));
        connect(cfgBtn, &QPushButton::clicked, this, [this, name, cfgBtn]() {
            showCustomTransitionConfigMenu(name, cfgBtn->mapToGlobal(QPoint(0, cfgBtn->height())));
        });

        rowLayout->addWidget(btn, 1);
        rowLayout->addWidget(cfgBtn, 0);
        customTransitionsLayout_->addWidget(row);
        ++customCount;
    }

    obs_frontend_source_list_free(&list);

    if (!selectedStillExists && !selectedTransitionName_.isEmpty()) {
        selectedTransitionName_.clear();
        QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
        settings.remove(QString::fromLatin1(kSelectedTransitionKey));
    }

    if (customCount == 0) {
        customTransitionsArea_->setVisible(false);
    } else {
        const int visibleRows = std::min(customCount, 3);
        const int height = visibleRows * 24 + std::max(0, visibleRows - 1) * 4;
        customTransitionsArea_->setFixedHeight(height);
        customTransitionsArea_->setVisible(true);
    }
}

void CenterTransitionPanel::updateCustomTransitionHighlights()
{
    if (!customTransitionsContainer_) {
        return;
    }
    const auto buttons = customTransitionsContainer_->findChildren<QPushButton *>(
        QStringLiteral("CenterCustomTransButton"));
    for (QPushButton *btn : buttons) {
        const bool active = !selectedTransitionName_.isEmpty() &&
            btn->property("transitionName").toString() == selectedTransitionName_;
        if (btn->property("tbarActive").toBool() != active) {
            btn->setProperty("tbarActive", active);
            ThemeStyle::repolish(btn);
        }
    }
}

bool CenterTransitionPanel::executeTransitionByName(const QString &transitionName, int customDurationMs)
{
    if (transitionName.isEmpty()) {
        return false;
    }
    finishActiveMerge(false);
    releaseParkedTbar();

    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);
    obs_source_t *tr = findTransitionByName(&list, transitionName);
    if (!tr) {
        obs_frontend_source_list_free(&list);
        return false;
    }

    const bool isFixed = obs_transition_fixed(tr);
    const bool hasCustomDur = (!isFixed && customDurationMs > 0);
    const int durationMs = hasCustomDur
        ? std::clamp(customDurationMs, 50, 10000)
        : (durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs);

    if (!isFixed && !hasCustomDur) {
        selectedTransitionName_ = transitionName;
        QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
        settings.setValue(QString::fromLatin1(kSelectedTransitionKey), selectedTransitionName_);
        restoreTransitionAfterCut_ = false;
        updateCustomTransitionHighlights();
    } else {
        restoreTransitionAfterCut_ = true;
    }

    obs_frontend_set_current_transition(tr);
    if (!isFixed) {
        obs_frontend_set_transition_duration(durationMs);
    }
    obs_frontend_preview_program_trigger_transition();

    if (hasCustomDur) {
        QPointer<CenterTransitionPanel> guard(this);
        QTimer::singleShot(durationMs + 180, this, [guard]() {
            if (guard && !guard->shutDown_) {
                guard->restoreSelectedTransition();
            }
        });
    }

    obs_frontend_source_list_free(&list);
    return true;
}

void CenterTransitionPanel::showCustomTransitionConfigMenu(const QString &transitionName, const QPoint &globalPos)
{
    if (transitionName.isEmpty()) {
        return;
    }
    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);
    obs_source_t *tr = findTransitionByName(&list, transitionName);
    OBSSource trRef(tr);
    const bool isFixed = tr ? obs_transition_fixed(tr) : true;
    obs_frontend_source_list_free(&list);

    if (!trRef) {
        return;
    }

    namespace i18n = obs_inputswitcher::i18n;
    QMenu menu(this);

    QAction *propsAct = menu.addAction(i18n::tr("Transition.Menu.Props"));
    connect(propsAct, &QAction::triggered, this, [trRef]() {
        if (trRef) {
            obs_frontend_open_source_properties(trRef.Get());
        }
    });

    QAction *tbarAct = menu.addAction(i18n::tr("Transition.Menu.UseInTbar"));
    tbarAct->setCheckable(true);
    tbarAct->setChecked(!selectedTransitionName_.isEmpty() && selectedTransitionName_ == transitionName);
    tbarAct->setEnabled(!isFixed);
    connect(tbarAct, &QAction::triggered, this, [this, transitionName]() {
        selectedTransitionName_ = transitionName;
        QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
        settings.setValue(QString::fromLatin1(kSelectedTransitionKey), selectedTransitionName_);
        restoreTransitionAfterCut_ = false;
        ensureSelectedTransitionActive(durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs);
        updateCustomTransitionHighlights();
    });

    menu.addSeparator();

    QAction *removeAct = menu.addAction(i18n::tr("Transition.Menu.Remove"));
    connect(removeAct, &QAction::triggered, this, [this, transitionName]() {
        invokeRemoveObsTransition(transitionName);
    });

    menu.exec(globalPos);
}

void CenterTransitionPanel::showAddTransitionMenu(const QPoint &globalPos)
{
    QMenu menu(this);
    size_t idx = 0;
    const char *id = nullptr;
    while (obs_enum_transition_types(idx++, &id)) {
        if (!id || !obs_is_source_configurable(id)) {
            continue;
        }
        const char *disp = obs_source_get_display_name(id);
        const QString label = QString::fromUtf8(disp ? disp : id);
        const QByteArray typeId(id);
        QAction *act = menu.addAction(label);
        connect(act, &QAction::triggered, this, [this, typeId]() {
            invokeAddObsTransition(typeId.constData());
        });
    }
    if (!menu.isEmpty()) {
        menu.exec(globalPos);
    }
}

void CenterTransitionPanel::invokeAddObsTransition(const char *transitionTypeId)
{
    if (!transitionTypeId) {
        return;
    }
    auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    if (!mw) {
        return;
    }
    const bool ok = QMetaObject::invokeMethod(
        mw, "AddTransition", Qt::DirectConnection, Q_ARG(const char *, transitionTypeId));
    if (!ok) {
        if (!QMetaObject::invokeMethod(mw, "on_transitionAdd_clicked", Qt::DirectConnection)) {
            if (auto *addBtn = mw->findChild<QAbstractButton *>(QStringLiteral("transitionAdd"))) {
                addBtn->click();
            }
        }
    }
}

void CenterTransitionPanel::invokeRemoveObsTransition(const QString &transitionName)
{
    if (transitionName.isEmpty()) {
        return;
    }
    auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    if (!mw) {
        return;
    }
    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);
    obs_source_t *tr = findTransitionByName(&list, transitionName);
    const bool canRemove = tr && obs_source_configurable(tr);
    if (canRemove) {
        obs_frontend_set_current_transition(tr);
    }
    obs_frontend_source_list_free(&list);

    if (!canRemove) {
        return;
    }
    if (!QMetaObject::invokeMethod(mw, "on_transitionRemove_clicked", Qt::DirectConnection)) {
        if (auto *remBtn = mw->findChild<QAbstractButton *>(QStringLiteral("transitionRemove"))) {
            remBtn->click();
        }
    }
}

void CenterTransitionPanel::ensureFadeTransitionActive(int durationMs)
{
    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);

    obs_source_t *targetSrc = findTransitionById(&list, "fade_transition");
    if (!targetSrc) {
        targetSrc = findFirstNonCutTransition(&list);
    }

    OBSSourceAutoRelease current = obs_frontend_get_current_transition();
    if (targetSrc && (!current || current.Get() != targetSrc)) {
        obs_frontend_set_current_transition(targetSrc);
    }

    obs_frontend_set_transition_duration(durationMs);
    obs_frontend_source_list_free(&list);
}

void CenterTransitionPanel::ensureSelectedTransitionActive(int durationMs)
{
    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);

    obs_source_t *targetSrc = findTransitionByName(&list, selectedTransitionName_);
    if (!targetSrc) {
        targetSrc = findTransitionById(&list, "fade_transition");
    }
    if (!targetSrc) {
        targetSrc = findFirstNonCutTransition(&list);
    }

    OBSSourceAutoRelease current = obs_frontend_get_current_transition();
    if (targetSrc && (!current || current.Get() != targetSrc)) {
        obs_frontend_set_current_transition(targetSrc);
    }

    obs_frontend_set_transition_duration(durationMs);
    obs_frontend_source_list_free(&list);
}

void CenterTransitionPanel::onDurationChanged(int durationMs)
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kTransDurationKey), durationMs);

    if (!restoreTransitionAfterCut_) {
        obs_frontend_set_transition_duration(durationMs);
    }
    emit transitionDurationChanged(durationMs);
}

void CenterTransitionPanel::releaseParkedTbar()
{
    if (!tbarParked_) {
        return;
    }
    tbarParked_ = false;
    lastTbarValue_ = 0;
    if (obsTbar_) {
        const int maxObs = obsTbar_->maximum();
        const int resetVal = obsTbarStartAtMax_ ? maxObs : 0;
        obsTbar_->setSliderPosition(resetVal);
        obsTbar_->setValue(resetVal);
        emit obsTbar_->sliderReleased();
    } else {
        obs_frontend_release_tbar();
    }
    if (tbarSlider_) {
        const QSignalBlocker blocker(tbarSlider_);
        tbarSlider_->setValue(0);
    }
}

void CenterTransitionPanel::triggerInstantCut()
{
    if (!obs_frontend_preview_program_mode_active()) {
        obs_frontend_preview_program_trigger_transition();
        return;
    }

    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);
    obs_source_t *cutSrc = findTransitionById(&list, "cut_transition");
    OBSSourceAutoRelease prevTransition = obs_frontend_get_current_transition();

    if (cutSrc) {
        if (!prevTransition || cutSrc != prevTransition.Get()) {
            restoreTransitionAfterCut_ = true;
            obs_frontend_set_current_transition(cutSrc);
        }
        obs_frontend_preview_program_trigger_transition();

        QPointer<CenterTransitionPanel> guard(this);
        QTimer::singleShot(120, this, [guard]() {
            if (guard) {
                guard->restoreSelectedTransition();
            }
        });
    } else {
        obs_frontend_set_transition_duration(0);
        obs_frontend_preview_program_trigger_transition();
        QPointer<CenterTransitionPanel> guard(this);
        QTimer::singleShot(120, this, [guard]() {
            if (guard && guard->durationSpin_) {
                obs_frontend_set_transition_duration(guard->durationSpin_->value());
            }
        });
    }

    obs_frontend_source_list_free(&list);
}

void CenterTransitionPanel::executeTransitionCut()
{
    onCutClicked();
}

void CenterTransitionPanel::executeTransitionFade(int customDurationMs)
{
    if (customDurationMs > 0) {
        finishActiveMerge(false);
        releaseParkedTbar();

        restoreTransitionAfterCut_ = true;
        ensureFadeTransitionActive(customDurationMs);
        obs_frontend_preview_program_trigger_transition();

        QPointer<CenterTransitionPanel> guard(this);
        QTimer::singleShot(customDurationMs + 180, this, [guard]() {
            if (guard && !guard->shutDown_) {
                guard->restoreSelectedTransition();
            }
        });
        return;
    }

    onTransClicked();
}

void CenterTransitionPanel::executeTransitionMerge()
{
    onMergeClicked();
}

int CenterTransitionPanel::transitionDurationMs() const
{
    return durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs;
}

void CenterTransitionPanel::setTransitionDurationMs(int durationMs)
{
    if (shutDown_) {
        return;
    }
    const int clamped = std::clamp(durationMs, 50, 5000);
    if (durationSpin_) {
        if (durationSpin_->value() != clamped) {
            durationSpin_->setValue(clamped);
        }
    } else {
        onDurationChanged(clamped);
    }
}

float CenterTransitionPanel::currentTbarNormalized() const
{
    if (!tbarSlider_) {
        return 0.0f;
    }
    return std::clamp(static_cast<float>(tbarSlider_->value()) / static_cast<float>(kTbarMax), 0.0f, 1.0f);
}

void CenterTransitionPanel::applyExternalTbarNormalized(float normalized01, bool bidirectional)
{
    if (shutDown_ || !std::isfinite(normalized01)) {
        return;
    }
    const float rawNorm = std::clamp(normalized01, 0.0f, 1.0f);
    constexpr float kEndEps = 0.015f;

    float progress = rawNorm;
    if (bidirectional) {
        if (!midiTbarDirInitialized_) {
            midiTbarInvertedDir_ = (rawNorm > 0.5f);
            midiTbarDirInitialized_ = true;
        }
        progress = midiTbarInvertedDir_ ? (1.0f - rawNorm) : rawNorm;
    } else {
        midiTbarDirInitialized_ = false;
        if (midiTbarWaitReturnZero_) {
            if (rawNorm <= kEndEps) {
                midiTbarWaitReturnZero_ = false;
            } else {
                return;
            }
        }
        progress = rawNorm;
    }

    if (!midiTbarActive_) {
        if (progress <= kEndEps) {
            return;
        }
        finishActiveMerge(false);
        ensureSelectedTransitionActive(durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs);
        if (obsTbar_) {
            obsTbarStartAtMax_ = (obsTbar_->value() > (obsTbar_->maximum() / 2));
            emit obsTbar_->sliderPressed();
        } else {
            obsTbarStartAtMax_ = false;
        }
        midiTbarActive_ = true;
        draggingTbar_ = true;
        tbarParked_ = false;
    }

    if (progress >= (1.0f - kEndEps)) {
        if (obsTbar_) {
            const int maxObs = obsTbar_->maximum();
            const int endVal = obsTbarStartAtMax_ ? 0 : maxObs;
            obsTbar_->setSliderPosition(endVal);
            obsTbar_->setValue(endVal);
            emit obsTbar_->sliderMoved(endVal);
            emit obsTbar_->sliderReleased();
        } else {
            obs_frontend_set_tbar_position(kTbarMax);
            obs_frontend_release_tbar();
        }
        midiTbarActive_ = false;
        draggingTbar_ = false;
        tbarParked_ = false;
        lastTbarValue_ = 0;
        if (bidirectional) {
            midiTbarInvertedDir_ = !midiTbarInvertedDir_;
        } else {
            midiTbarWaitReturnZero_ = true;
        }
        if (tbarSlider_) {
            const QSignalBlocker blocker(tbarSlider_);
            tbarSlider_->setValue(0);
        }
        emit tbarNormalizedChanged(0.0f);
        return;
    }

    if (progress <= kEndEps) {
        if (obsTbar_) {
            const int maxObs = obsTbar_->maximum();
            const int startVal = obsTbarStartAtMax_ ? maxObs : 0;
            obsTbar_->setSliderPosition(startVal);
            obsTbar_->setValue(startVal);
            emit obsTbar_->sliderMoved(startVal);
            emit obsTbar_->sliderReleased();
        } else {
            obs_frontend_set_tbar_position(0);
            obs_frontend_release_tbar();
        }
        midiTbarActive_ = false;
        draggingTbar_ = false;
        tbarParked_ = false;
        lastTbarValue_ = 0;
        if (tbarSlider_) {
            const QSignalBlocker blocker(tbarSlider_);
            tbarSlider_->setValue(0);
        }
        emit tbarNormalizedChanged(0.0f);
        return;
    }

    const int sliderPos = std::clamp(static_cast<int>(std::lround(progress * static_cast<float>(kTbarMax))),
                                     1,
                                     kTbarMax - 1);
    if (tbarSlider_) {
        const QSignalBlocker blocker(tbarSlider_);
        tbarSlider_->setValue(sliderPos);
    }
    onTbarMoved(sliderPos);
    emit tbarNormalizedChanged(progress);
}

void CenterTransitionPanel::setFtbActive(bool active)
{
    if (shutDown_ || active == ftbActive_) {
        return;
    }
    if (ftbBtn_) {
        const QSignalBlocker blocker(ftbBtn_);
        ftbBtn_->setChecked(active);
    }
    onFtbToggled(active);
}

void CenterTransitionPanel::toggleFtb()
{
    setFtbActive(!ftbActive_);
}

void CenterTransitionPanel::onCutClicked()
{
    finishActiveMerge(false);
    releaseParkedTbar();
    triggerInstantCut();
}

void CenterTransitionPanel::onTransClicked()
{
    finishActiveMerge(false);
    releaseParkedTbar();

    const int durationMs = durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs;
    restoreTransitionAfterCut_ = !selectedTransitionName_.isEmpty();
    ensureFadeTransitionActive(durationMs);
    obs_frontend_preview_program_trigger_transition();
}

void CenterTransitionPanel::onMergeClicked()
{
    finishActiveMerge(false);
    releaseParkedTbar();

    if (!obs_frontend_preview_program_mode_active()) {
        obs_frontend_preview_program_trigger_transition();
        return;
    }

    OBSSourceAutoRelease progSrc = obs_frontend_get_current_scene();
    OBSSourceAutoRelease prevSrc = obs_frontend_get_current_preview_scene();
    if (!progSrc || !prevSrc || progSrc.Get() == prevSrc.Get()) {
        onTransClicked();
        return;
    }

    obs_scene_t *sceneA = obs_scene_from_source(progSrc.Get());
    obs_scene_t *sceneB = obs_scene_from_source(prevSrc.Get());
    if (!sceneA || !sceneB) {
        onTransClicked();
        return;
    }

    struct obs_video_info ovi {};
    float canvasW = 1920.0f;
    float canvasH = 1080.0f;
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        canvasW = static_cast<float>(ovi.base_width);
        canvasH = static_cast<float>(ovi.base_height);
    }
    const MergeRect fullscreenRect{0.0f, 0.0f, canvasW, canvasH};
    const obs_sceneitem_crop zeroCrop{};

    const std::vector<CollectedSceneItem> itemsA = collectVisibleSceneItems(sceneA, canvasW, canvasH);
    const std::vector<CollectedSceneItem> itemsB = collectVisibleSceneItems(sceneB, canvasW, canvasH);
    if (itemsA.empty() || itemsB.empty()) {
        onTransClicked();
        return;
    }

    std::vector<MergeItemTrack> tracks;
    bool useMode2 = false;

    // Cenário 3 (MultiView A -> Input Único B): preserva as demais layers de A no ar
    // elevando e expandindo a layer correspondente em A até o quadro de B antes do Cut.
    if (itemsA.size() >= 2) {
        for (size_t ai = 0; ai < itemsA.size(); ++ai) {
            const auto &a = itemsA[ai];
            if (a.source == prevSrc.Get()) {
                useMode2 = true;
                tracks.push_back(buildMergeTrack(
                    ai,
                    a.id,
                    a.info,
                    a.crop,
                    a.orderPos,
                    true,
                    a.rect,
                    a.crop,
                    a.info.rot,
                    obs_inputswitcher::compat::transformCropToBounds(a.info),
                    a.stretchedNoBounds,
                    fullscreenRect,
                    zeroCrop,
                    0.0f,
                    false,
                    false));
                break;
            }
        }

        if (!useMode2 && itemsB.size() == 1) {
            const CollectedSceneItem &onlyB = itemsB.front();
            int matchIdx = -1;
            for (size_t i = 0; i < itemsA.size(); ++i) {
                if (sourcesMatchDirectly(itemsA[i], onlyB)) {
                    matchIdx = static_cast<int>(i);
                    break;
                }
            }
            if (matchIdx < 0) {
                for (size_t i = 0; i < itemsA.size(); ++i) {
                    if (sourcesMatchByLeaf(itemsA[i], onlyB)) {
                        matchIdx = static_cast<int>(i);
                        break;
                    }
                }
            }
            if (matchIdx >= 0) {
                useMode2 = true;
                const size_t ai = static_cast<size_t>(matchIdx);
                const CollectedSceneItem &a = itemsA[ai];
                tracks.push_back(buildMergeTrack(
                    ai,
                    a.id,
                    a.info,
                    a.crop,
                    a.orderPos,
                    true,
                    a.rect,
                    a.crop,
                    a.info.rot,
                    obs_inputswitcher::compat::transformCropToBounds(a.info),
                    a.stretchedNoBounds,
                    onlyB.rect,
                    onlyB.crop,
                    onlyB.info.rot,
                    obs_inputswitcher::compat::transformCropToBounds(onlyB.info),
                    onlyB.stretchedNoBounds));
            }
        }
    }

    // Cenários 1 e 2 (MultiView <-> MultiView ou Single A -> MultiView B): anima layers em B.
    if (!useMode2) {
        std::vector<bool> usedA(itemsA.size(), false);
        std::vector<bool> matchedB(itemsB.size(), false);

        // 1ª passada: correspondência direta de fonte entre A e B (prioridade 1:1)
        for (size_t bi = 0; bi < itemsB.size(); ++bi) {
            for (size_t ai = 0; ai < itemsA.size(); ++ai) {
                if (!usedA[ai] && sourcesMatchDirectly(itemsA[ai], itemsB[bi])) {
                    usedA[ai] = true;
                    matchedB[bi] = true;
                    const auto &a = itemsA[ai];
                    const auto &b = itemsB[bi];
                    tracks.push_back(buildMergeTrack(
                        bi,
                        b.id,
                        b.info,
                        b.crop,
                        b.orderPos,
                        false,
                        a.rect,
                        a.crop,
                        a.info.rot,
                        obs_inputswitcher::compat::transformCropToBounds(a.info),
                        a.stretchedNoBounds,
                        b.rect,
                        b.crop,
                        b.info.rot,
                        obs_inputswitcher::compat::transformCropToBounds(b.info),
                        b.stretchedNoBounds));
                    break;
                }
            }
        }

        // 2ª passada: Scene-Backed Input A inserido diretamente como layer em B
        for (size_t bi = 0; bi < itemsB.size(); ++bi) {
            if (!matchedB[bi] && itemsB[bi].source == progSrc.Get()) {
                matchedB[bi] = true;
                if (itemsA.size() == 1) {
                    usedA[0] = true;
                }
                const auto &b = itemsB[bi];
                tracks.push_back(buildMergeTrack(
                    bi,
                    b.id,
                    b.info,
                    b.crop,
                    b.orderPos,
                    false,
                    fullscreenRect,
                    zeroCrop,
                    0.0f,
                    false,
                    false,
                    b.rect,
                    b.crop,
                    b.info.rot,
                    obs_inputswitcher::compat::transformCropToBounds(b.info),
                    b.stretchedNoBounds));
            }
        }

        // 3ª passada: correspondência por fonte raiz (desembrulhando Scene-Backed Input)
        for (size_t bi = 0; bi < itemsB.size(); ++bi) {
            if (matchedB[bi]) {
                continue;
            }
            for (size_t ai = 0; ai < itemsA.size(); ++ai) {
                if (!usedA[ai] && sourcesMatchByLeaf(itemsA[ai], itemsB[bi])) {
                    usedA[ai] = true;
                    matchedB[bi] = true;
                    const auto &a = itemsA[ai];
                    const auto &b = itemsB[bi];
                    tracks.push_back(buildMergeTrack(
                        bi,
                        b.id,
                        b.info,
                        b.crop,
                        b.orderPos,
                        false,
                        a.rect,
                        a.crop,
                        a.info.rot,
                        obs_inputswitcher::compat::transformCropToBounds(a.info),
                        a.stretchedNoBounds,
                        b.rect,
                        b.crop,
                        b.info.rot,
                        obs_inputswitcher::compat::transformCropToBounds(b.info),
                        b.stretchedNoBounds));
                    break;
                }
            }
        }
    }

    // Sem nenhuma layer/fonte em comum entre PVW e PGM: fallback para Fade
    if (tracks.empty()) {
        onTransClicked();
        return;
    }

    if (!mergeTimer_) {
        mergeTimer_ = new QTimer(this);
        mergeTimer_->setTimerType(Qt::PreciseTimer);
        mergeTimer_->setInterval(kMergeTimerIntervalMs);
        connect(mergeTimer_, &QTimer::timeout, this, &CenterTransitionPanel::onMergeTick);
    }

    mergeActive_ = true;
    mergeMode2_ = useMode2;
    mergeDurationMs_ = std::clamp(
        durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs, 50, 5000);

    // No Modo 1, executa o Cut antes para que o OBS duplique a sceneB para o PGM (sem deformar
    // as miniaturas do grid) e então vinculamos a animação diretamente à cena ativa do PGM.
    if (!useMode2) {
        triggerInstantCut();
    }

    OBSSource livePgmSrc = getLiveProgramSceneSource();
    obs_scene_t *animScene = livePgmSrc ? obs_scene_from_source(livePgmSrc.Get()) : nullptr;
    if (!animScene) {
        livePgmSrc = OBSSource(useMode2 ? progSrc.Get() : prevSrc.Get());
        animScene = obs_scene_from_source(livePgmSrc.Get());
    }
    if (!animScene) {
        mergeActive_ = false;
        mergeMode2_ = false;
        restoreSelectedTransition();
        return;
    }

    // Vincula os tracks aos itemIds reais e origInfo/origCrop da cena ativa no PGM
    const std::vector<CollectedSceneItem> liveItems = collectVisibleSceneItems(animScene, canvasW, canvasH);
    std::vector<MergeItemTrack> boundTracks;
    boundTracks.reserve(tracks.size());
    for (auto track : tracks) {
        if (track.sceneItemIndex >= liveItems.size()) {
            continue;
        }
        const auto &liveItem = liveItems[track.sceneItemIndex];
        track.itemId = liveItem.id;
        track.origInfo = liveItem.info;
        track.origCrop = liveItem.crop;
        track.origOrderPos = liveItem.orderPos;
        boundTracks.push_back(track);
    }
    if (boundTracks.empty()) {
        mergeActive_ = false;
        mergeMode2_ = false;
        restoreSelectedTransition();
        return;
    }

    mergeTracks_ = std::move(boundTracks);
    mergeSceneWeak_ = OBSGetWeakRef(livePgmSrc.Get());

    if (useMode2) {
        obs_scene_atomic_update(
            animScene,
            [](void *param, obs_scene_t *s) {
                obs_inputswitcher::safeInvoke("CenterTransitionPanel::moveTopAtomic", [&]() {
                    auto *list = static_cast<std::vector<MergeItemTrack> *>(param);
                    for (const auto &t : *list) {
                        if (t.movedToTop) {
                            if (obs_sceneitem_t *it = obs_scene_find_sceneitem_by_id(s, t.itemId)) {
                                obs_sceneitem_set_order(it, OBS_ORDER_MOVE_TOP);
                            }
                        }
                    }
                });
            },
            &mergeTracks_);
    }

    MergeAtomicTickPayload initPayload{&mergeTracks_, 0.0f, false};
    obs_scene_atomic_update(animScene, &mergeAtomicUpdateCallback, &initPayload);

    mergeElapsed_.restart();
    mergeTimer_->start();
}

void CenterTransitionPanel::onMergeTick()
{
    if (!mergeActive_ || shutDown_) {
        finishActiveMerge(false);
        return;
    }

    const qint64 elapsed = mergeElapsed_.elapsed();
    const float rawT = (mergeDurationMs_ > 0)
        ? static_cast<float>(elapsed) / static_cast<float>(mergeDurationMs_)
        : 1.0f;

    if (rawT >= 1.0f) {
        finishActiveMerge(true);
        return;
    }

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(mergeSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc.Get()) : nullptr;
    if (!scene) {
        finishActiveMerge(false);
        return;
    }

    MergeAtomicTickPayload payload{&mergeTracks_, easeInOutCubic(rawT), false};
    obs_scene_atomic_update(scene, &mergeAtomicUpdateCallback, &payload);
}

void CenterTransitionPanel::finishActiveMerge(bool commitCutOnMode2)
{
    if (mergeTimer_ && QThread::currentThread() == mergeTimer_->thread()) {
        mergeTimer_->stop();
    }

    if (!mergeActive_) {
        mergeTracks_.clear();
        mergeSceneWeak_ = nullptr;
        mergeMode2_ = false;
        return;
    }

    const bool wasMode2 = mergeMode2_;
    std::vector<MergeItemTrack> tracks = std::move(mergeTracks_);
    OBSWeakSource sceneWeak = std::move(mergeSceneWeak_);

    mergeActive_ = false;
    mergeMode2_ = false;
    mergeTracks_.clear();
    mergeSceneWeak_ = nullptr;

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(sceneWeak);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc.Get()) : nullptr;
    if (scene) {
        if (wasMode2 && commitCutOnMode2) {
            MergeAtomicTickPayload finalPayload{&tracks, 1.0f, false};
            obs_scene_atomic_update(scene, &mergeAtomicUpdateCallback, &finalPayload);
            triggerInstantCut();
        }

        MergeAtomicTickPayload restorePayload{&tracks, 1.0f, true};
        obs_scene_atomic_update(scene, &mergeAtomicUpdateCallback, &restorePayload);
    }

    if (!shutDown_) {
        restoreSelectedTransition();
    }
}

void CenterTransitionPanel::restoreSelectedTransition()
{
    if (!restoreTransitionAfterCut_ || mergeActive_) {
        return;
    }
    restoreTransitionAfterCut_ = false;

    const int durationMs = durationSpin_ ? durationSpin_->value() : kDefaultTransDurationMs;
    ensureSelectedTransitionActive(durationMs);
}

bool CenterTransitionPanel::ensureFtbInitialized()
{
    if (shutDown_) {
        return false;
    }

    if (!ftbBlackSource_) {
        OBSDataAutoRelease settings = obs_data_create();
        obs_data_set_int(settings, "color", 0xFF000000LL);
        OBSSourceAutoRelease black = obs_source_create_private("color_source", "InputSwitcher_FTB_Black", settings);
        if (!black) {
            blog(LOG_ERROR, "[InputSwitcher] Failed to create FTB color_source");
            return false;
        }
        ftbBlackSource_ = black.Get();
    }

    if (!ftbTransition_) {
        OBSSourceAutoRelease tr = obs_source_create_private("fade_transition", "InputSwitcher_FTB_Transition", nullptr);
        if (!tr) {
            blog(LOG_ERROR, "[InputSwitcher] Failed to create FTB fade_transition");
            return false;
        }
        ftbTransition_ = tr.Get();
        obs_transition_set_scale_type(ftbTransition_, OBS_TRANSITION_SCALE_STRETCH);
        obs_transition_set_alignment(ftbTransition_, OBS_ALIGN_CENTER);
    }

    struct obs_video_info ovi {};
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        obs_transition_set_size(ftbTransition_, ovi.base_width, ovi.base_height);
    }

    if (ftbChannel_ == 0) {
        for (uint32_t ch = MAX_CHANNELS - 1; ch >= 24; --ch) {
            OBSSourceAutoRelease existing = obs_get_output_source(ch);
            if (!existing) {
                ftbChannel_ = ch;
                obs_set_output_source(ftbChannel_, ftbTransition_);
                break;
            }
        }
        if (ftbChannel_ == 0) {
            blog(LOG_ERROR, "[InputSwitcher] No free output channel available for FTB");
            return false;
        }
    } else {
        OBSSourceAutoRelease cur = obs_get_output_source(ftbChannel_);
        if (!cur || cur.Get() != ftbTransition_.Get()) {
            obs_set_output_source(ftbChannel_, ftbTransition_);
        }
    }

    return true;
}

void CenterTransitionPanel::releaseFtb()
{
    const bool wasActive = ftbActive_;
    ftbActive_ = false;
    if (ftbBtn_) {
        const QSignalBlocker blocker(ftbBtn_);
        ftbBtn_->setChecked(false);
    }
    if (ftbChannel_ != 0) {
        OBSSourceAutoRelease cur = obs_get_output_source(ftbChannel_);
        if (cur && cur.Get() == ftbTransition_.Get()) {
            obs_set_output_source(ftbChannel_, nullptr);
        }
        ftbChannel_ = 0;
    }
    if (ftbTransition_) {
        obs_transition_clear(ftbTransition_);
        ftbTransition_ = nullptr;
    }
    ftbBlackSource_ = nullptr;
    if (wasActive) {
        emit ftbStateChanged(false);
    }
}

void CenterTransitionPanel::onFtbToggled(bool checked)
{
    const bool prevActive = ftbActive_;
    if (checked) {
        if (!ensureFtbInitialized()) {
            const QSignalBlocker blocker(ftbBtn_);
            ftbBtn_->setChecked(false);
            return;
        }
        obs_transition_start(ftbTransition_, OBS_TRANSITION_MODE_AUTO, kFtbFadeMs, ftbBlackSource_);
        ftbActive_ = true;
    } else {
        if (ftbTransition_) {
            obs_transition_start(ftbTransition_, OBS_TRANSITION_MODE_AUTO, kFtbFadeMs, nullptr);
        }
        ftbActive_ = false;
    }
    if (ftbActive_ != prevActive) {
        emit ftbStateChanged(ftbActive_);
    }
}

void CenterTransitionPanel::onTbarMoved(int value)
{
    lastTbarValue_ = value;

    if (obsTbar_) {
        const int maxObs = obsTbar_->maximum();
        // Keep within [0, maxObs - 1] during active drag so OBS doesn't auto-commit before release
        const int clamped = std::clamp(value, 0, std::max(0, maxObs - 1));
        const int mapped = obsTbarStartAtMax_ ? (maxObs - clamped) : clamped;
        obsTbar_->setSliderPosition(mapped);
        obsTbar_->setValue(mapped);
        emit obsTbar_->sliderMoved(mapped);
    } else {
        obs_frontend_set_tbar_position(std::clamp(value, 0, kTbarMax - 1));
    }
    emit tbarNormalizedChanged(std::clamp(static_cast<float>(value) / static_cast<float>(kTbarMax), 0.0f, 1.0f));
}

void CenterTransitionPanel::onTbarReleased()
{
    draggingTbar_ = false;
    if (tbarSlider_) {
        lastTbarValue_ = tbarSlider_->value();
    }

    // Between 10% and 90%: hold superposition at current T-Bar position (like a physical T-Bar)
    if (lastTbarValue_ >= kTbarLowCancelThreshold && lastTbarValue_ <= kTbarHighCommitThreshold) {
        tbarParked_ = true;
        return;
    }

    const bool commitTransition = (lastTbarValue_ > kTbarHighCommitThreshold);
    tbarParked_ = false;

    if (obsTbar_) {
        const int maxObs = obsTbar_->maximum();
        const int startVal = obsTbarStartAtMax_ ? maxObs : 0;
        const int endVal = obsTbarStartAtMax_ ? 0 : maxObs;
        const int mapped = commitTransition ? endVal : startVal;
        obsTbar_->setSliderPosition(mapped);
        obsTbar_->setValue(mapped);
        emit obsTbar_->sliderMoved(mapped);
        emit obsTbar_->sliderReleased();
    } else {
        if (commitTransition) {
            obs_frontend_set_tbar_position(kTbarMax);
        } else {
            obs_frontend_set_tbar_position(0);
        }
        obs_frontend_release_tbar();
    }

    lastTbarValue_ = 0;
    const QSignalBlocker blocker(tbarSlider_);
    tbarSlider_->setValue(0);
    emit tbarNormalizedChanged(0.0f);
}

void CenterTransitionPanel::syncTbarState()
{
    if (!tbarSlider_ || draggingTbar_ || tbarParked_) {
        return;
    }
    const int pos = std::clamp(obs_frontend_get_tbar_position(), 0, kTbarMax);
    const QSignalBlocker blocker(tbarSlider_);
    tbarSlider_->setValue(pos);
}

void CenterTransitionPanel::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("CenterTransitionPanel::onFrontendEvent", [&]() {
        auto *self = static_cast<CenterTransitionPanel *>(privateData);
        if (!self || self->shutDown_) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_TRANSITION_STOPPED: {
            QPointer<CenterTransitionPanel> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_) {
                        return;
                    }
                    guard->restoreSelectedTransition();
                    guard->syncTbarState();
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_TRANSITION_LIST_CHANGED:
        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED: {
            QPointer<CenterTransitionPanel> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_) {
                        guard->rebuildCustomTransitionButtons();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_TRANSITION_DURATION_CHANGED: {
            QPointer<CenterTransitionPanel> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_ || guard->restoreTransitionAfterCut_ || !guard->durationSpin_) {
                        return;
                    }
                    const int obsDur = std::clamp(obs_frontend_get_transition_duration(), 50, 5000);
                    const QSignalBlocker b(guard->durationSpin_);
                    guard->durationSpin_->setValue(obsDur);
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_TBAR_VALUE_CHANGED: {
            QPointer<CenterTransitionPanel> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_) {
                        guard->syncTbarState();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
            self->finishActiveMerge(false);
            self->releaseFtb();
            break;

        case OBS_FRONTEND_EVENT_EXIT:
            self->shutDown_ = true;
            if (self->masterMeterTimer_) {
                self->masterMeterTimer_->stop();
            }
            self->finishActiveMerge(false);
            self->releaseFtb();
            break;

        default:
            break;
        }
    });
}

void CenterTransitionPanel::syncDskButtons()
{
    namespace i18n = obs_inputswitcher::i18n;
    for (int slot = 0; slot < 4; ++slot) {
        QPushButton *btn = dskButtons_[static_cast<size_t>(slot)];
        if (!btn) {
            continue;
        }

        const bool proLocked = dskEngine_ && !dskEngine_->isSlotAllowedByLicense(slot);
        const bool assigned = !proLocked && dskEngine_ && dskEngine_->isSlotAssigned(slot);
        const bool onAir = assigned && dskEngine_->isSlotActive(slot);
        const QString sceneName = assigned ? dskEngine_->slotSceneName(slot) : QString();

        btn->setText(proLocked ? QStringLiteral("%1 ★").arg(i18n::trFmt("Common.DskN", slot + 1))
                               : i18n::trFmt("Common.DskN", slot + 1));
        btn->setEnabled(proLocked || assigned);
        {
            QSignalBlocker blocker(btn);
            btn->setChecked(onAir);
        }

        if (btn->property("assigned").toBool() != assigned) {
            btn->setProperty("assigned", assigned);
            btn->style()->unpolish(btn);
            btn->style()->polish(btn);
        }

        if (proLocked) {
            btn->setToolTip(i18n::tr("License.ProLock.Dsk"));
        } else if (!assigned) {
            btn->setToolTip(i18n::trFmt("Transition.DskUnassignedCardTip", slot + 1));
        } else if (onAir) {
            btn->setToolTip(i18n::trFmt("Transition.DskOnAirTip", slot + 1, sceneName));
        } else {
            btn->setToolTip(i18n::trFmt("Transition.DskReadyTip", slot + 1, sceneName));
        }
    }
}
