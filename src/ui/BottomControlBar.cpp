#include "ui/BottomControlBar.hpp"
#include "core/GpuMonitor.hpp"
#include "core/I18n.hpp"
#include "core/LicenseManager.hpp"
#include "core/MultistreamManager.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs.hpp>
#include <media-io/video-io.h>
#include <util/platform.h>

#include <QAction>
#include <QApplication>
#include <QDialog>
#include <QDockWidget>
#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStatusBar>
#include <QStyle>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace i18n = obs_inputswitcher::i18n;

BottomControlBar::BottomControlBar(QWidget *parent)
    : QWidget(parent)
{
    setupUi();
    applyBarStyle();
    ThemeStyle::connectThemeChanged(this, [this]() { applyBarStyle(); });

    statsTimer_ = new QTimer(this);
    statsTimer_->setInterval(1000);
    connect(statsTimer_, &QTimer::timeout, this, &BottomControlBar::updateStats);

    cpuUsageInfo_ = os_cpu_usage_info_start();
    gpuMonitor_ = std::make_unique<GpuMonitor>();
    gpuMonitor_->initialize();
    attachObsStatusBarGpuWidget();

    obs_frontend_add_event_callback(&BottomControlBar::onFrontendEvent, this);
    callbackRegistered_ = true;

    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this, &BottomControlBar::syncLicenseState);
    }

    syncAllStates();
    syncLicenseState();
    if (statsTimer_ && !statsTimer_->isActive()) {
        statsTimer_->start();
    }
}

BottomControlBar::~BottomControlBar()
{
    shutdown();
}

void BottomControlBar::shutdown()
{
    if (shutDown_) {
        return;
    }
    shutDown_ = true;

    if (statsTimer_) {
        statsTimer_->stop();
    }
    if (statsDialog_) {
        statsDialog_->close();
        delete statsDialog_.data();
    }
    if (cpuUsageInfo_) {
        os_cpu_usage_info_destroy(cpuUsageInfo_);
        cpuUsageInfo_ = nullptr;
    }
    detachObsStatusBarGpuWidget();
    if (gpuMonitor_) {
        gpuMonitor_->shutdown();
        gpuMonitor_.reset();
    }

    if (callbackRegistered_) {
        obs_frontend_remove_event_callback(&BottomControlBar::onFrontendEvent, this);
        callbackRegistered_ = false;
    }
}

void BottomControlBar::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    if (!shutDown_ && statsTimer_ && !statsTimer_->isActive()) {
        statsTimer_->start();
        updateStats();
    }
}

void BottomControlBar::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (!obsStatusGpuBtn_ && statsTimer_ && statsTimer_->isActive()) {
        statsTimer_->stop();
    }
}

void BottomControlBar::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyBarStyle();
    }
}

void BottomControlBar::setupUi()
{
    setObjectName(QStringLiteral("BottomControlBar"));
    setFixedHeight(40);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);

    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(6, 4, 6, 4);
    layout->setSpacing(4);

    // --- Left: Add Input ---
    addInputBtn_ = new QPushButton(i18n::tr("BottomBar.AddInput"), this);
    addInputBtn_->setObjectName(QStringLiteral("AddInputButton"));
    addInputBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    addInputBtn_->setCursor(Qt::PointingHandCursor);
    addInputBtn_->setToolTip(i18n::tr("BottomBar.AddInputTip"));
    connect(addInputBtn_, &QPushButton::clicked, this, &BottomControlBar::addInputRequested);
    layout->addWidget(addInputBtn_);

    layout->addStretch(1);

    // --- Right: Outputs, Telemetry & Settings ---
    streamBtn_ = new QPushButton(i18n::tr("BottomBar.Stream"), this);
    streamBtn_->setObjectName(QStringLiteral("StreamButton"));
    streamBtn_->setProperty("streamState", QStringLiteral("idle"));
    streamBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    streamBtn_->setMinimumWidth(84);
    streamBtn_->setCursor(Qt::PointingHandCursor);
    streamBtn_->setToolTip(i18n::tr("BottomBar.StreamTip"));
    streamBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(streamBtn_, &QPushButton::clicked, this, &BottomControlBar::multistreamRequested);
    connect(streamBtn_, &QWidget::customContextMenuRequested,
            this, &BottomControlBar::showStreamContextMenu);
    layout->addWidget(streamBtn_);

    recordBtn_ = new QPushButton(i18n::tr("BottomBar.Record"), this);
    recordBtn_->setObjectName(QStringLiteral("RecordButton"));
    recordBtn_->setCheckable(true);
    recordBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    recordBtn_->setMinimumWidth(72);
    recordBtn_->setCursor(Qt::PointingHandCursor);
    recordBtn_->setToolTip(i18n::tr("BottomBar.RecordTip"));
    recordBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(recordBtn_, &QPushButton::toggled, this, &BottomControlBar::onRecordToggled);
    connect(recordBtn_, &QWidget::customContextMenuRequested,
            this, &BottomControlBar::showRecordContextMenu);
    layout->addWidget(recordBtn_);

    pauseRecBtn_ = new QPushButton(QStringLiteral("❚❚"), this);
    pauseRecBtn_->setObjectName(QStringLiteral("PauseRecButton"));
    pauseRecBtn_->setCheckable(true);
    pauseRecBtn_->setFixedSize(ThemeStyle::kBtnHeightDefault, ThemeStyle::kBtnHeightDefault);
    pauseRecBtn_->setEnabled(false);
    pauseRecBtn_->setCursor(Qt::PointingHandCursor);
    pauseRecBtn_->setToolTip(i18n::tr("BottomBar.PauseRecTip"));
    connect(pauseRecBtn_, &QPushButton::clicked, this, &BottomControlBar::onRecordPauseClicked);
    layout->addWidget(pauseRecBtn_);

    virtualCamBtn_ = new QPushButton(i18n::tr("BottomBar.VirtualCam"), this);
    virtualCamBtn_->setObjectName(QStringLiteral("VirtualCamButton"));
    virtualCamBtn_->setCheckable(true);
    virtualCamBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    virtualCamBtn_->setCursor(Qt::PointingHandCursor);
    virtualCamBtn_->setToolTip(i18n::tr("BottomBar.VirtualCamTip"));
    connect(virtualCamBtn_, &QPushButton::toggled, this, &BottomControlBar::onVirtualCamToggled);
    layout->addWidget(virtualCamBtn_);

    videoOutputsBtn_ = new QPushButton(i18n::tr("BottomBar.VideoOutputs"), this);
    videoOutputsBtn_->setObjectName(QStringLiteral("VideoOutputsButton"));
    videoOutputsBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    videoOutputsBtn_->setCursor(Qt::PointingHandCursor);
    videoOutputsBtn_->setToolTip(i18n::tr("BottomBar.VideoOutputsTip"));
    connect(videoOutputsBtn_, &QPushButton::clicked, this, &BottomControlBar::videoOutputsRequested);
    layout->addWidget(videoOutputsBtn_);

    verticalBtn_ = new QPushButton(i18n::tr("BottomBar.Vertical"), this);
    verticalBtn_->setObjectName(QStringLiteral("VerticalButton"));
    verticalBtn_->setCheckable(true);
    verticalBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    verticalBtn_->setCursor(Qt::PointingHandCursor);
    verticalBtn_->setToolTip(i18n::tr("BottomBar.VerticalTip"));
    connect(verticalBtn_, &QPushButton::toggled, this, &BottomControlBar::verticalToggleRequested);
    layout->addWidget(verticalBtn_);

    triggersBtn_ = new QPushButton(i18n::tr("BottomBar.Triggers"), this);
    triggersBtn_->setObjectName(QStringLiteral("TriggersButton"));
    triggersBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    triggersBtn_->setCursor(Qt::PointingHandCursor);
    triggersBtn_->setToolTip(i18n::tr("BottomBar.TriggersTip"));
    connect(triggersBtn_, &QPushButton::clicked, this, &BottomControlBar::triggersRequested);
    layout->addWidget(triggersBtn_);

    shortcutsBtn_ = new QPushButton(i18n::tr("BottomBar.Shortcuts"), this);
    shortcutsBtn_->setObjectName(QStringLiteral("ShortcutsButton"));
    shortcutsBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    shortcutsBtn_->setCursor(Qt::PointingHandCursor);
    shortcutsBtn_->setToolTip(i18n::tr("BottomBar.ShortcutsTip"));
    connect(shortcutsBtn_, &QPushButton::clicked, this, &BottomControlBar::shortcutsRequested);
    layout->addWidget(shortcutsBtn_);

    replayBtn_ = new QPushButton(i18n::tr("BottomBar.Replay"), this);
    replayBtn_->setObjectName(QStringLiteral("ReplayButton"));
    replayBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    replayBtn_->setCursor(Qt::PointingHandCursor);
    replayBtn_->setToolTip(i18n::tr("BottomBar.ReplayTip"));
    replayBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(replayBtn_, &QPushButton::clicked, this, &BottomControlBar::onReplayClicked);
    connect(replayBtn_, &QWidget::customContextMenuRequested,
            this, &BottomControlBar::showReplayContextMenu);
    layout->addWidget(replayBtn_);

    autoStartBtn_ = new QPushButton(i18n::tr("BottomBar.AutoStart"), this);
    autoStartBtn_->setObjectName(QStringLiteral("AutoStartButton"));
    autoStartBtn_->setCheckable(true);
    autoStartBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    autoStartBtn_->setCursor(Qt::PointingHandCursor);
    autoStartBtn_->setToolTip(i18n::tr("BottomBar.AutoStartTip"));
    connect(autoStartBtn_, &QPushButton::toggled, this, &BottomControlBar::autoStartToggled);
    layout->addWidget(autoStartBtn_);

    licenseBtn_ = new QPushButton(i18n::tr("BottomBar.LicenseFree"), this);
    licenseBtn_->setObjectName(QStringLiteral("LicenseStatusButton"));
    licenseBtn_->setProperty("licenseState", QStringLiteral("free"));
    licenseBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    licenseBtn_->setCursor(Qt::PointingHandCursor);
    connect(licenseBtn_, &QPushButton::clicked, this, &BottomControlBar::licenseRequested);
    layout->addWidget(licenseBtn_);

    classicModeBtn_ = new QPushButton(i18n::tr("BottomBar.ClassicMode"), this);
    classicModeBtn_->setObjectName(QStringLiteral("ModeExitButton"));
    classicModeBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    classicModeBtn_->setCursor(Qt::PointingHandCursor);
    classicModeBtn_->setToolTip(i18n::tr("BottomBar.ClassicModeTip"));
    connect(classicModeBtn_, &QPushButton::clicked, this, &BottomControlBar::exitSwitcherModeRequested);
    layout->addWidget(classicModeBtn_);

    settingsBtn_ = new QPushButton(i18n::tr("BottomBar.Settings"), this);
    settingsBtn_->setObjectName(QStringLiteral("SettingsButton"));
    settingsBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    settingsBtn_->setCursor(Qt::PointingHandCursor);
    settingsBtn_->setToolTip(i18n::tr("BottomBar.SettingsTip"));
    settingsBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(settingsBtn_, &QPushButton::clicked, this, &BottomControlBar::onSettingsClicked);
    connect(settingsBtn_, &QWidget::customContextMenuRequested, this, [this](const QPoint &) {
        showObsQuickMenu();
    });
    layout->addWidget(settingsBtn_);
}

void BottomControlBar::applyBarStyle()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
    const ThemeStyle::BadgeColors ok = ThemeStyle::badge(t, ThemeStyle::Tone::Success);
    const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);

    QString qss;
    qss.reserve(2200);
    qss += QStringLiteral(
        "QWidget#BottomControlBar { background-color: %1; border-top: 1px solid %10; }"
        "QPushButton {"
        "  background-color: %3; color: %4; border: 1px solid %5; border-radius: 5px;"
        "  font-size: 11px; font-weight: 600; padding: 2px 7px;"
        "}"
        "QPushButton:hover:enabled { background-color: %6; border-color: %11; }"
        "QPushButton:focus { border-color: %7; }"
        "QPushButton:disabled { color: %8; background-color: %9; border-color: %2; }"
    ).arg(t.bgSurface, t.borderSubtle, t.bgButton, t.textPrimary, t.borderDefault,
          t.bgButtonHover, t.borderFocus, t.textDisabled, t.bgButtonDisabled)
     .arg(t.borderDefault, t.borderStrong);

    qss += QStringLiteral(
        "QPushButton#ModeExitButton { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#AutoStartButton:checked { background-color: %4; border-color: %5; color: %6; }"
        "QPushButton#StreamButton[streamState=\"live\"] { background-color: %7; border-color: %8; color: %6; }"
        "QPushButton#RecordButton:checked { background-color: %9; border-color: %8; color: %6; }"
    ).arg(t.accentSubtleBg, t.accentSubtleBorder, t.accentSubtleFg,
          t.accent, t.accentBorder, t.onAirFg,
          t.liveBg, t.liveBorder, t.recBg);

    qss += QStringLiteral(
        "QPushButton#VirtualCamButton:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#VideoOutputsButton[outputsActive=\"true\"] { background-color: %4; border-color: %5; color: %3; }"
        "QPushButton#VerticalButton:checked { background-color: %14; border-color: %15; color: %16; }"
        "QPushButton#VerticalButton[verticalRec=\"true\"] { background-color: %12; border-color: %13; color: %3; }"
        "QPushButton#TriggersButton[triggersState=\"active\"] { background-color: %6; border-color: %7; color: %8; }"
        "QPushButton#TriggersButton[triggersState=\"paused\"] { background-color: %9; border-color: %10; color: %11; }"
    ).arg(t.vcamActiveBg, t.vcamActiveBorder, t.onAirFg,
          t.outputsActiveBg, t.outputsActiveBorder,
          info.bg, info.border, info.fg,
          warn.bg)
     .arg(warn.border, warn.fg, t.recBg, t.recBorder,
          t.verticalBadgeBg, t.verticalBorder, t.verticalBadgeFg);

    qss += QStringLiteral(
        "QPushButton#ShortcutsButton[shortcutsState=\"active\"] { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#ShortcutsButton[shortcutsState=\"paused\"] { background-color: %4; border-color: %5; color: %6; }"
        "QPushButton#PauseRecButton:checked { background-color: %4; border-color: %5; color: %6; }"
        "QPushButton#LicenseStatusButton[licenseState=\"pro\"] { background-color: %7; border-color: %8; color: %9; }"
        "QPushButton#LicenseStatusButton[licenseState=\"trial\"] { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#LicenseStatusButton[licenseState=\"free\"] { background-color: %4; border-color: %5; color: %6; }"
    ).arg(info.bg, info.border, info.fg,
          warn.bg, warn.border, warn.fg,
          ok.bg, ok.border, ok.fg);

    setStyleSheet(qss);
    applyObsStatusGpuStyle();
}

void BottomControlBar::attachObsStatusBarGpuWidget()
{
    if (obsStatusGpuBtn_) {
        return;
    }
    auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    if (!mw || !mw->statusBar()) {
        return;
    }
    auto *btn = new QPushButton(QString(), mw->statusBar());
    btn->setObjectName(QStringLiteral("InputSwitcherObsStatusGpu"));
    btn->setFlat(true);
    btn->setCursor(Qt::PointingHandCursor);
    btn->setFocusPolicy(Qt::NoFocus);
    btn->setProperty("alertState", QStringLiteral("none"));
    btn->setVisible(false);
    connect(btn, &QPushButton::clicked, this, &BottomControlBar::openStatsDialog);
    mw->statusBar()->addPermanentWidget(btn);
    obsStatusGpuBtn_ = btn;
    applyObsStatusGpuStyle();
}

void BottomControlBar::detachObsStatusBarGpuWidget()
{
    if (!obsStatusGpuBtn_) {
        return;
    }
    if (auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window())) {
        if (QStatusBar *sb = mw->statusBar()) {
            sb->removeWidget(obsStatusGpuBtn_);
        }
    }
    delete obsStatusGpuBtn_.data();
    obsStatusGpuBtn_ = nullptr;
}

void BottomControlBar::applyObsStatusGpuStyle()
{
    if (!obsStatusGpuBtn_) {
        return;
    }
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
    obsStatusGpuBtn_->setStyleSheet(QStringLiteral(
        "QPushButton#InputSwitcherObsStatusGpu {"
        "  background: transparent;"
        "  border: none;"
        "  border-left: 1px solid %1;"
        "  border-radius: 0px;"
        "  margin: 0px;"
        "  padding: 0px 8px;"
        "  height: auto;"
        "  max-height: none;"
        "  color: %2;"
        "  font-size: 11px;"
        "  font-weight: 500;"
        "}"
        "QPushButton#InputSwitcherObsStatusGpu:hover {"
        "  background-color: %3;"
        "  color: %4;"
        "}"
        "QPushButton#InputSwitcherObsStatusGpu[alertState=\"warn\"] {"
        "  color: %5;"
        "  font-weight: 700;"
        "}"
    ).arg(t.borderSubtle, t.textSecondary, t.bgButtonHover, t.textPrimary, warn.fg));
}

void BottomControlBar::setAutoStartChecked(bool checked)
{
    if (!autoStartBtn_) {
        return;
    }
    const QSignalBlocker blocker(autoStartBtn_);
    autoStartBtn_->setChecked(checked);
}

void BottomControlBar::syncAllStates()
{
    syncOutputStates();
    updateStats();
}

void BottomControlBar::syncOutputStates()
{
    const bool recording = obs_frontend_recording_active();
    const bool paused = obs_frontend_recording_paused();
    const bool vcam = obs_frontend_virtualcam_active();
    const bool replayActive = obs_frontend_replay_buffer_active();

    updateStreamButtonVisual();

    if (recording && !recordTimerRunning_) {
        recordAccumulatedMs_ = 0;
        recordPausedState_ = paused;
        recordElapsed_.start();
        recordTimerRunning_ = true;
    } else if (recording && recordTimerRunning_) {
        if (paused && !recordPausedState_) {
            recordAccumulatedMs_ += recordElapsed_.elapsed();
            recordPausedState_ = true;
        } else if (!paused && recordPausedState_) {
            recordElapsed_.restart();
            recordPausedState_ = false;
        }
    } else if (!recording) {
        recordTimerRunning_ = false;
        recordAccumulatedMs_ = 0;
        recordPausedState_ = false;
    }

    {
        const QSignalBlocker blocker(recordBtn_);
        recordBtn_->setChecked(recording);
        if (!recording) {
            recordBtn_->setText(i18n::tr("BottomBar.Record"));
        } else {
            const qint64 totalMs = paused ? recordAccumulatedMs_ : (recordAccumulatedMs_ + recordElapsed_.elapsed());
            recordBtn_->setText(paused
                ? QStringLiteral("❚❚ %1").arg(formatElapsed(totalMs / 1000))
                : QStringLiteral("REC %1").arg(formatElapsed(totalMs / 1000)));
        }
    }

    {
        const QSignalBlocker blocker(pauseRecBtn_);
        pauseRecBtn_->setEnabled(recording);
        pauseRecBtn_->setChecked(recording && paused);
        OBSOutputAutoRelease recOut = obs_frontend_get_recording_output();
        const bool canPause = recording && recOut && obs_output_can_pause(recOut);
        pauseRecBtn_->setToolTip((recording && !canPause)
            ? i18n::tr("BottomBar.PauseRecUnavailableTip")
            : i18n::tr("BottomBar.PauseRecTip"));
    }

    if (!managedVirtualCam_) {
        const QSignalBlocker blocker(virtualCamBtn_);
        virtualCamBtn_->setChecked(vcam);
    }

    OBSOutputAutoRelease rbOut = obs_frontend_get_replay_buffer_output();
    const bool replayConfigured = (rbOut != nullptr);
    replayBtn_->setEnabled(replayConfigured);
    replayBtn_->setText(replayActive ? i18n::tr("BottomBar.SaveReplay") : i18n::tr("BottomBar.StartReplay"));
}

void BottomControlBar::updateStats()
{
    updateStreamButtonVisual();
    if (recordTimerRunning_ && obs_frontend_recording_active()) {
        const bool paused = obs_frontend_recording_paused();
        const qint64 totalMs = paused ? recordAccumulatedMs_ : (recordAccumulatedMs_ + recordElapsed_.elapsed());
        recordBtn_->setText(paused
            ? QStringLiteral("❚❚ %1").arg(formatElapsed(totalMs / 1000))
            : QStringLiteral("REC %1").arg(formatElapsed(totalMs / 1000)));
    }

    const double fps = obs_get_active_fps();
    const uint32_t lagged = obs_get_lagged_frames();
    const uint32_t totalRender = obs_get_total_frames();
    const double avgFrameMs = static_cast<double>(obs_get_average_frame_time_ns()) / 1000000.0;
    const double cpuPct = cpuUsageInfo_ ? os_cpu_usage_info_query(cpuUsageInfo_) : 0.0;
    const double memMb = static_cast<double>(os_get_proc_resident_size()) / (1024.0 * 1024.0);

    uint32_t skippedEnc = 0;
    uint32_t totalEnc = 0;
    if (video_t *video = obs_get_video()) {
        skippedEnc = video_output_get_skipped_frames(video);
        totalEnc = video_output_get_total_frames(video);
    }

    int dropped = 0;
    if (obs_frontend_streaming_active()) {
        OBSOutputAutoRelease streamOut = obs_frontend_get_streaming_output();
        if (streamOut) {
            dropped = obs_output_get_frames_dropped(streamOut);
        }
    }

    const GpuTelemetrySample gpu = gpuMonitor_ ? gpuMonitor_->sample() : GpuTelemetrySample{};
    const QString fpsStr = QString::number(fps, 'f', 1);

    if (obsStatusGpuBtn_) {
        obsStatusGpuBtn_->setVisible(gpu.available);
        if (gpu.available) {
            QString tip = i18n::trFmt(
                "BottomBar.StatsRichTip",
                fpsStr,
                QString::number(avgFrameMs, 'f', 2),
                QString::number(cpuPct, 'f', 1),
                QString::number(memMb, 'f', 1),
                lagged,
                skippedEnc,
                dropped);
            QString gpuLine = i18n::trFmt("BottomBar.StatsTipGpu", gpu.gpuUtilPct);
            if (gpu.encUtilPct >= 0) {
                gpuLine += QStringLiteral(" | ") + i18n::trFmt("BottomBar.StatsTipGpuEnc", gpu.encUtilPct);
            }
            if (gpu.vramTotalMb > 0) {
                gpuLine += QStringLiteral(" | ") +
                           i18n::trFmt("BottomBar.StatsTipGpuVram", gpu.vramUsedMb, gpu.vramTotalMb);
            }
            tip += QLatin1Char('\n') + gpuLine + QLatin1Char('\n') + i18n::tr("BottomBar.StatsClickTip");

            obsStatusGpuBtn_->setText(i18n::trFmt("BottomBar.ObsStatusGpu", gpu.gpuUtilPct));
            obsStatusGpuBtn_->setToolTip(tip);
            const QString gpuAlert = (gpu.gpuUtilPct >= 90)
                ? QStringLiteral("warn")
                : QStringLiteral("none");
            if (gpuAlert != lastObsStatusGpuAlertState_) {
                lastObsStatusGpuAlertState_ = gpuAlert;
                obsStatusGpuBtn_->setProperty("alertState", gpuAlert);
                ThemeStyle::repolish(obsStatusGpuBtn_);
            }
        }
    }

    if (statsDialog_ && statsDialog_->isVisible()) {
        if (statsGpuNameLbl_) {
            const bool hasName = !gpu.gpuName.isEmpty();
            statsGpuNameLbl_->setText(gpu.gpuName);
            statsGpuNameLbl_->setVisible(hasName);
        }
        if (statsFpsVal_) statsFpsVal_->setText(QStringLiteral("%1 fps").arg(fpsStr));
        if (statsFrameTimeVal_) statsFrameTimeVal_->setText(QStringLiteral("%1 ms").arg(avgFrameMs, 0, 'f', 2));
        if (statsCpuVal_) statsCpuVal_->setText(QStringLiteral("%1%").arg(cpuPct, 0, 'f', 1));
        if (statsGpuVal_) {
            statsGpuVal_->setText(gpu.available
                ? QStringLiteral("%1%").arg(gpu.gpuUtilPct)
                : i18n::tr("Stats.GpuUnavailable"));
        }
        const bool showEnc = gpu.available && gpu.encUtilPct >= 0;
        if (statsGpuEncLbl_) statsGpuEncLbl_->setVisible(showEnc);
        if (statsGpuEncVal_) {
            statsGpuEncVal_->setVisible(showEnc);
            if (showEnc) statsGpuEncVal_->setText(QStringLiteral("%1%").arg(gpu.encUtilPct));
        }
        const bool showVram = gpu.available && gpu.vramTotalMb > 0;
        if (statsGpuVramLbl_) statsGpuVramLbl_->setVisible(showVram);
        if (statsGpuVramVal_) {
            statsGpuVramVal_->setVisible(showVram);
            if (showVram) {
                statsGpuVramVal_->setText(QStringLiteral("%1 / %2 MB")
                    .arg(gpu.vramUsedMb)
                    .arg(gpu.vramTotalMb));
            }
        }
        if (statsMemVal_) statsMemVal_->setText(QStringLiteral("%1 MB").arg(memMb, 0, 'f', 1));
        if (statsLagVal_) statsLagVal_->setText(QStringLiteral("%1 / %2").arg(lagged).arg(totalRender));
        if (statsSkipVal_) statsSkipVal_->setText(QStringLiteral("%1 / %2").arg(skippedEnc).arg(totalEnc));
        if (statsDropVal_) statsDropVal_->setText(QString::number(dropped));
    }
}

void BottomControlBar::openStatsDialog()
{
    if (!statsDialog_) {
        auto *dlg = new QDialog(window());
        statsDialog_ = dlg;
        dlg->setWindowTitle(i18n::tr("Stats.WindowTitle"));
        ThemeStyle::applyAppIcon(dlg);
        dlg->setMinimumWidth(350);

        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        dlg->setStyleSheet(ThemeStyle::dialogBaseQss(t));

        auto *root = new QVBoxLayout(dlg);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        statsGpuNameLbl_ = new QLabel(dlg);
        statsGpuNameLbl_->setObjectName(QStringLiteral("MutedLabel"));
        statsGpuNameLbl_->setVisible(false);
        root->addWidget(statsGpuNameLbl_);

        auto *grid = new QGridLayout();
        grid->setHorizontalSpacing(16);
        grid->setVerticalSpacing(6);

        auto addRowWithLabel = [dlg, grid](int row, const char *labelKey, QLabel *&outLbl, QLabel *&outVal) {
            outLbl = new QLabel(i18n::tr(labelKey), dlg);
            outLbl->setObjectName(QStringLiteral("MutedLabel"));
            outVal = new QLabel(QStringLiteral("—"), dlg);
            outVal->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
            QFont f = outVal->font();
            f.setBold(true);
            outVal->setFont(f);
            grid->addWidget(outLbl, row, 0);
            grid->addWidget(outVal, row, 1);
        };

        auto addRow = [&addRowWithLabel](int row, const char *labelKey, QLabel *&outVal) {
            QLabel *lbl = nullptr;
            addRowWithLabel(row, labelKey, lbl, outVal);
        };

        addRow(0, "Stats.Fps", statsFpsVal_);
        addRow(1, "Stats.FrameTime", statsFrameTimeVal_);
        addRow(2, "Stats.Cpu", statsCpuVal_);
        addRow(3, "Stats.Gpu", statsGpuVal_);
        addRowWithLabel(4, "Stats.GpuEnc", statsGpuEncLbl_, statsGpuEncVal_);
        addRowWithLabel(5, "Stats.GpuVram", statsGpuVramLbl_, statsGpuVramVal_);
        addRow(6, "Stats.Memory", statsMemVal_);
        addRow(7, "Stats.RenderLag", statsLagVal_);
        addRow(8, "Stats.EncSkipped", statsSkipVal_);
        addRow(9, "Stats.NetDropped", statsDropVal_);
        statsGpuEncLbl_->setVisible(false);
        statsGpuEncVal_->setVisible(false);
        statsGpuVramLbl_->setVisible(false);
        statsGpuVramVal_->setVisible(false);
        root->addLayout(grid);

        auto *footer = new QHBoxLayout();
        auto *nativeBtn = new QPushButton(i18n::tr("Stats.OpenNativeBtn"), dlg);
        nativeBtn->setCursor(Qt::PointingHandCursor);
        connect(nativeBtn, &QPushButton::clicked, dlg, []() {
            if (auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window())) {
                if (auto *statsAct = mw->findChild<QAction *>(QStringLiteral("action_Stats"))) {
                    statsAct->trigger();
                    return;
                }
                if (auto *statsDock = mw->findChild<QDockWidget *>(QStringLiteral("statsDock"))) {
                    statsDock->setVisible(!statsDock->isVisible());
                }
            }
        });
        footer->addWidget(nativeBtn);
        footer->addStretch(1);

        auto *closeBtn = new QPushButton(i18n::tr("Common.Close"), dlg);
        closeBtn->setCursor(Qt::PointingHandCursor);
        connect(closeBtn, &QPushButton::clicked, dlg, &QDialog::accept);
        footer->addWidget(closeBtn);
        root->addLayout(footer);
    }

    statsDialog_->setStyleSheet(ThemeStyle::dialogBaseQss(ThemeStyle::tokens()));
    statsDialog_->show();
    updateStats();
    statsDialog_->raise();
    statsDialog_->activateWindow();
}

void BottomControlBar::showRecordContextMenu(const QPoint &pos)
{
    if (!recordBtn_) {
        return;
    }
    const bool recording = obs_frontend_recording_active();
    const bool paused = obs_frontend_recording_paused();

    QMenu menu(this);
    QAction *toggleRecAct = menu.addAction(recording
        ? i18n::tr("BottomBar.RecMenuStop")
        : i18n::tr("BottomBar.RecMenuStart"));
    connect(toggleRecAct, &QAction::triggered, this, [recording]() {
        if (recording) {
            obs_frontend_recording_stop();
        } else {
            obs_frontend_recording_start();
        }
    });

    if (recording) {
        QAction *pauseAct = menu.addAction(paused
            ? i18n::tr("BottomBar.RecMenuResume")
            : i18n::tr("BottomBar.RecMenuPause"));
        connect(pauseAct, &QAction::triggered, this, &BottomControlBar::onRecordPauseClicked);

        menu.addSeparator();

        QAction *splitAct = menu.addAction(i18n::tr("BottomBar.RecMenuSplitFile"));
        connect(splitAct, &QAction::triggered, this, [this]() {
            if (!obs_frontend_recording_split_file()) {
                showRecordingRequirementInfo(i18n::tr("BottomBar.RecSplitUnavailableMsg"));
            }
        });

        QAction *chapterAct = menu.addAction(i18n::tr("BottomBar.RecMenuAddChapter"));
        connect(chapterAct, &QAction::triggered, this, [this]() {
            bool ok = false;
            const QString title = QInputDialog::getText(
                this,
                i18n::tr("BottomBar.ChapterDialogTitle"),
                i18n::tr("BottomBar.ChapterDialogPrompt"),
                QLineEdit::Normal,
                QString(),
                &ok);
            if (ok) {
                const QByteArray utf8 = title.trimmed().toUtf8();
                if (!obs_frontend_recording_add_chapter(utf8.isEmpty() ? nullptr : utf8.constData())) {
                    showRecordingRequirementInfo(i18n::tr("BottomBar.RecChapterUnavailableMsg"));
                }
            }
        });
    }

    menu.addSeparator();
    QAction *shotAct = menu.addAction(i18n::tr("BottomBar.MenuTakeScreenshot"));
    connect(shotAct, &QAction::triggered, this, []() {
        obs_frontend_take_screenshot();
    });

    menu.addSeparator();
    QAction *recSettingsAct = menu.addAction(i18n::tr("BottomBar.RecMenuSettings"));
    connect(recSettingsAct, &QAction::triggered, this, &BottomControlBar::openRecordingSettings);

    menu.exec(recordBtn_->mapToGlobal(pos));
}

void BottomControlBar::showReplayContextMenu(const QPoint &pos)
{
    if (!replayBtn_) {
        return;
    }
    OBSOutputAutoRelease rbOut = obs_frontend_get_replay_buffer_output();
    const bool configured = (rbOut != nullptr);
    const bool active = obs_frontend_replay_buffer_active();

    QMenu menu(this);
    QAction *primaryAct = menu.addAction(active
        ? i18n::tr("BottomBar.SaveReplay")
        : i18n::tr("BottomBar.StartReplay"));
    primaryAct->setEnabled(configured);
    connect(primaryAct, &QAction::triggered, this, &BottomControlBar::onReplayClicked);

    QAction *stopAct = menu.addAction(i18n::tr("BottomBar.StopReplay"));
    stopAct->setEnabled(active);
    connect(stopAct, &QAction::triggered, this, []() {
        if (obs_frontend_replay_buffer_active()) {
            obs_frontend_replay_buffer_stop();
        }
    });

    menu.exec(replayBtn_->mapToGlobal(pos));
}

void BottomControlBar::showObsQuickMenu()
{
    QMenu menu(this);

    // Coleções de Cenas (bfree(cur) e bfree(list); nunca liberar list[i])
    QMenu *colMenu = menu.addMenu(i18n::tr("BottomBar.MenuCollections"));
    if (char **cols = obs_frontend_get_scene_collections()) {
        char *curRaw = obs_frontend_get_current_scene_collection();
        const QString curCol = curRaw ? QString::fromUtf8(curRaw) : QString();
        if (curRaw) {
            bfree(curRaw);
        }
        for (size_t i = 0; cols[i] != nullptr; ++i) {
            const QString name = QString::fromUtf8(cols[i]);
            QAction *act = colMenu->addAction(name);
            act->setCheckable(true);
            act->setChecked(name == curCol);
            connect(act, &QAction::triggered, this, [this, name]() {
                QTimer::singleShot(0, this, [name]() {
                    const QByteArray utf8 = name.toUtf8();
                    obs_frontend_set_current_scene_collection(utf8.constData());
                });
            });
        }
        bfree(cols);
    }

    // Perfis (bfree(cur) e bfree(list); nunca liberar list[i])
    QMenu *profMenu = menu.addMenu(i18n::tr("BottomBar.MenuProfiles"));
    if (char **profs = obs_frontend_get_profiles()) {
        char *curRaw = obs_frontend_get_current_profile();
        const QString curProf = curRaw ? QString::fromUtf8(curRaw) : QString();
        if (curRaw) {
            bfree(curRaw);
        }
        for (size_t i = 0; profs[i] != nullptr; ++i) {
            const QString name = QString::fromUtf8(profs[i]);
            QAction *act = profMenu->addAction(name);
            act->setCheckable(true);
            act->setChecked(name == curProf);
            connect(act, &QAction::triggered, this, [this, name]() {
                QTimer::singleShot(0, this, [name]() {
                    const QByteArray utf8 = name.toUtf8();
                    obs_frontend_set_current_profile(utf8.constData());
                });
            });
        }
        bfree(profs);
    }

    menu.addSeparator();

    QAction *saveAct = menu.addAction(i18n::tr("BottomBar.MenuSaveObs"));
    connect(saveAct, &QAction::triggered, this, []() {
        obs_frontend_save();
    });

    QAction *shotAct = menu.addAction(i18n::tr("BottomBar.MenuTakeScreenshot"));
    connect(shotAct, &QAction::triggered, this, []() {
        obs_frontend_take_screenshot();
    });

    QAction *mvAct = menu.addAction(i18n::tr("BottomBar.MenuMultiview"));
    connect(mvAct, &QAction::triggered, this, []() {
        // monitor = -1 (windowed) avoids colliding with fullscreen VideoOutputManager monitors
        obs_frontend_open_projector("Multiview", -1, nullptr, nullptr);
    });

    QAction *statsAct = menu.addAction(i18n::tr("BottomBar.MenuStats"));
    connect(statsAct, &QAction::triggered, this, &BottomControlBar::openStatsDialog);

    menu.addSeparator();
    QAction *settingsAct = menu.addAction(i18n::tr("BottomBar.Settings"));
    connect(settingsAct, &QAction::triggered, this, &BottomControlBar::onSettingsClicked);

    if (settingsBtn_) {
        menu.exec(settingsBtn_->mapToGlobal(QPoint(0, -menu.sizeHint().height())));
    } else {
        menu.exec(QCursor::pos());
    }
}

void BottomControlBar::setMultistreamManager(MultistreamManager *manager)
{
    multistreamManager_ = manager;
    if (multistreamManager_) {
        setMultistreamActiveCount(multistreamManager_->activeTargetCount());
    }
}

void BottomControlBar::setMultistreamActiveCount(int count)
{
    multistreamActiveCount_ = std::max(0, count);
    updateStreamButtonVisual();
}

void BottomControlBar::updateStreamButtonVisual()
{
    if (!streamBtn_) {
        return;
    }
    const bool mainLive = obs_frontend_streaming_active();
    const int extraLive = multistreamManager_
        ? multistreamManager_->activeTargetCount()
        : multistreamActiveCount_;
    const int totalLive = (mainLive ? 1 : 0) + std::max(0, extraLive);

    if (totalLive > 0 && !streamTimerRunning_) {
        streamElapsed_.start();
        streamTimerRunning_ = true;
    } else if (totalLive == 0) {
        streamTimerRunning_ = false;
    }

    const QString nextState = (totalLive > 0) ? QStringLiteral("live") : QStringLiteral("idle");
    if (totalLive == 0) {
        streamBtn_->setText(i18n::tr("BottomBar.Stream"));
    } else if (totalLive == 1) {
        streamBtn_->setText(QStringLiteral("LIVE %1").arg(formatElapsed(streamElapsed_.elapsed() / 1000)));
    } else {
        streamBtn_->setText(
            QStringLiteral("LIVE (%1) %2").arg(totalLive).arg(formatElapsed(streamElapsed_.elapsed() / 1000)));
    }

    if (streamBtn_->property("streamState").toString() != nextState) {
        streamBtn_->setProperty("streamState", nextState);
        ThemeStyle::repolish(streamBtn_);
    }
}

void BottomControlBar::showStreamContextMenu(const QPoint &pos)
{
    if (!streamBtn_) {
        return;
    }

    QMenu menu(this);
    QAction *openAct = menu.addAction(i18n::tr("BottomBar.StreamMenuOpen"));
    connect(openAct, &QAction::triggered, this, &BottomControlBar::multistreamRequested);
    menu.addSeparator();

    const bool mainLive = obs_frontend_streaming_active();
    const bool mainConfigured = multistreamManager_ ? multistreamManager_->isMainStreamConfigured() : true;
    QAction *mainAct = menu.addAction(mainLive
        ? i18n::tr("BottomBar.StreamMenuStopMain")
        : i18n::tr("BottomBar.StreamMenuStartMain"));
    mainAct->setEnabled(mainLive || mainConfigured);
    connect(mainAct, &QAction::triggered, this, [mainLive]() {
        if (mainLive) {
            obs_frontend_streaming_stop();
        } else {
            obs_frontend_streaming_start();
        }
    });

    if (multistreamManager_ && multistreamManager_->targetCount() > 0) {
        menu.addSeparator();
        const int targetCount = multistreamManager_->targetCount();
        for (int i = 0; i < targetCount; ++i) {
            const bool active = multistreamManager_->isTargetActive(i);
            QString name = multistreamManager_->targetDisplayLabel(i);
            if (multistreamManager_->targetConfig(i).orientation == MultistreamVideoOrientation::Vertical) {
                name += QStringLiteral(" [9:16]");
            }
            QAction *act = menu.addAction(active
                ? i18n::trFmt("BottomBar.StreamMenuStopTarget", name)
                : i18n::trFmt("BottomBar.StreamMenuStartTarget", name));
            QPointer<MultistreamManager> mgr = multistreamManager_;
            connect(act, &QAction::triggered, this, [mgr, i, active]() {
                if (mgr) {
                    mgr->setTargetActive(i, !active);
                }
            });
        }

        menu.addSeparator();
        const int activeTargets = multistreamManager_->activeTargetCount();
        const int totalLive = (mainLive ? 1 : 0) + activeTargets;

        QAction *startAllAct = menu.addAction(i18n::tr("BottomBar.StreamMenuStartAll"));
        startAllAct->setEnabled((!mainLive && mainConfigured) || (activeTargets < targetCount));
        QPointer<MultistreamManager> mgr = multistreamManager_;
        connect(startAllAct, &QAction::triggered, this, [mgr]() {
            if (mgr) {
                mgr->startAllIncludingMain();
            }
        });

        QAction *stopAllAct = menu.addAction(i18n::tr("BottomBar.StreamMenuStopAll"));
        stopAllAct->setEnabled(totalLive > 0);
        connect(stopAllAct, &QAction::triggered, this, [mgr]() {
            if (mgr) {
                mgr->stopAllIncludingMain();
            }
        });
    }

    menu.exec(streamBtn_->mapToGlobal(pos));
}

void BottomControlBar::setVideoOutputsActiveCount(int count)
{
    if (!videoOutputsBtn_) {
        return;
    }
    const bool active = count > 0;
    videoOutputsBtn_->setText(active
        ? i18n::trFmt("BottomBar.VideoOutputsCount", count)
        : i18n::tr("BottomBar.VideoOutputs"));
    if (videoOutputsBtn_->property("outputsActive").toBool() != active) {
        videoOutputsBtn_->setProperty("outputsActive", active);
        ThemeStyle::repolish(videoOutputsBtn_);
    }
}

void BottomControlBar::setVerticalActive(bool visible)
{
    if (!verticalBtn_) {
        return;
    }
    const QSignalBlocker blocker(verticalBtn_);
    verticalBtn_->setChecked(visible);
}

void BottomControlBar::setVerticalRecordingActive(bool active)
{
    if (!verticalBtn_) {
        return;
    }
    verticalBtn_->setText(active
                              ? i18n::tr("BottomBar.VerticalRec")
                              : i18n::tr("BottomBar.Vertical"));
    if (verticalBtn_->property("verticalRec").toBool() != active) {
        verticalBtn_->setProperty("verticalRec", active);
        ThemeStyle::repolish(verticalBtn_);
    }
}

void BottomControlBar::setVirtualCamActive(bool active)
{
    managedVirtualCam_ = true;
    if (!virtualCamBtn_) {
        return;
    }
    const QSignalBlocker blocker(virtualCamBtn_);
    virtualCamBtn_->setChecked(active);
}

void BottomControlBar::setTriggersState(int activeCount, int exhaustedCount, bool globalEnabled)
{
    if (!triggersBtn_) {
        return;
    }
    const int total = activeCount + exhaustedCount;
    QString state = QStringLiteral("none");
    if (!globalEnabled) {
        state = QStringLiteral("paused");
        triggersBtn_->setText(total > 0
            ? i18n::trFmt("BottomBar.TriggersCount", total)
            : i18n::tr("BottomBar.TriggersPaused"));
    } else if (activeCount > 0) {
        state = QStringLiteral("active");
        triggersBtn_->setText(i18n::trFmt("BottomBar.TriggersCount", activeCount));
    } else if (exhaustedCount > 0) {
        triggersBtn_->setText(i18n::trFmt("BottomBar.TriggersZeroOfN", total));
    } else {
        triggersBtn_->setText(i18n::tr("BottomBar.Triggers"));
    }

    if (triggersBtn_->property("triggersState").toString() != state) {
        triggersBtn_->setProperty("triggersState", state);
        ThemeStyle::repolish(triggersBtn_);
    }
}

void BottomControlBar::setShortcutsState(int activeCount, bool globalEnabled)
{
    if (!shortcutsBtn_) {
        return;
    }
    QString state = QStringLiteral("none");
    if (!globalEnabled) {
        state = QStringLiteral("paused");
        shortcutsBtn_->setText(activeCount > 0
            ? i18n::trFmt("BottomBar.ShortcutsCount", activeCount)
            : i18n::tr("BottomBar.ShortcutsPaused"));
    } else if (activeCount > 0) {
        state = QStringLiteral("active");
        shortcutsBtn_->setText(i18n::trFmt("BottomBar.ShortcutsCount", activeCount));
    } else {
        shortcutsBtn_->setText(i18n::tr("BottomBar.Shortcuts"));
    }

    if (shortcutsBtn_->property("shortcutsState").toString() != state) {
        shortcutsBtn_->setProperty("shortcutsState", state);
        ThemeStyle::repolish(shortcutsBtn_);
    }
}

void BottomControlBar::onRecordToggled(bool checked)
{
    if (checked && !obs_frontend_recording_active()) {
        obs_frontend_recording_start();
    } else if (!checked && obs_frontend_recording_active()) {
        obs_frontend_recording_stop();
    }
}

void BottomControlBar::showRecordingRequirementInfo(const QString &message)
{
    QMessageBox box(this);
    box.setIcon(QMessageBox::Information);
    box.setWindowTitle(i18n::tr("BottomBar.RecActionUnavailableTitle"));
    box.setText(message);
    QPushButton *openBtn = box.addButton(i18n::tr("BottomBar.RecMenuSettings"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Close);
    box.exec();
    if (box.clickedButton() == openBtn) {
        openRecordingSettings();
    }
}

void BottomControlBar::onRecordPauseClicked()
{
    if (!obs_frontend_recording_active()) {
        return;
    }
    OBSOutputAutoRelease recOut = obs_frontend_get_recording_output();
    if (!recOut || !obs_output_can_pause(recOut)) {
        if (pauseRecBtn_) {
            const QSignalBlocker blocker(pauseRecBtn_);
            pauseRecBtn_->setChecked(false);
        }
        showRecordingRequirementInfo(i18n::tr("BottomBar.RecPauseUnavailableMsg"));
        return;
    }
    obs_frontend_recording_pause(!obs_frontend_recording_paused());
}

void BottomControlBar::onVirtualCamToggled(bool checked)
{
    if (managedVirtualCam_) {
        emit virtualCamToggleRequested(checked);
        return;
    }
    if (checked && !obs_frontend_virtualcam_active()) {
        obs_frontend_start_virtualcam();
    } else if (!checked && obs_frontend_virtualcam_active()) {
        obs_frontend_stop_virtualcam();
    }
}

void BottomControlBar::onReplayClicked()
{
    if (obs_frontend_replay_buffer_active()) {
        obs_frontend_replay_buffer_save();
    } else {
        obs_frontend_replay_buffer_start();
    }
}

void BottomControlBar::onSettingsClicked()
{
    auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    if (!mw) {
        return;
    }

    if (auto *settingsAction = mw->findChild<QAction *>(QStringLiteral("action_Settings"))) {
        settingsAction->trigger();
        return;
    }
    if (auto *settingsActionAlt = mw->findChild<QAction *>(QStringLiteral("actionSettings"))) {
        settingsActionAlt->trigger();
        return;
    }
    if (auto *settingsBtn = mw->findChild<QPushButton *>(QStringLiteral("settingsButton"))) {
        settingsBtn->click();
    }
}

void BottomControlBar::openRecordingSettings()
{
    // OBSBasicSettings::exec() runs a nested modal event loop, so queue tab selection before opening it.
    QTimer::singleShot(0, this, []() {
        QWidget *dlg = QApplication::activeModalWidget();
        if (!dlg) {
            return;
        }
        auto *pages = dlg->findChild<QStackedWidget *>(QStringLiteral("settingsPages"));
        auto *outPage = dlg->findChild<QWidget *>(QStringLiteral("outputPage"));
        auto *list = dlg->findChild<QListWidget *>(QStringLiteral("listWidget"));
        const int outIdx = (pages && outPage) ? pages->indexOf(outPage) : -1;
        if (outIdx >= 0 && list && outIdx < list->count()) {
            list->setCurrentRow(outIdx);
        }
        auto *advTabs = dlg->findChild<QTabWidget *>(QStringLiteral("advOutTabs"));
        if (advTabs && advTabs->isVisible()) {
            int recTabIdx = (advTabs->count() > 1) ? 1 : -1;
            if (auto *recStandard = dlg->findChild<QWidget *>(QStringLiteral("advOutRecStandard"))) {
                for (int i = 0; i < advTabs->count(); ++i) {
                    QWidget *w = advTabs->widget(i);
                    if (w && (w == recStandard || w->isAncestorOf(recStandard))) {
                        recTabIdx = i;
                        break;
                    }
                }
            }
            if (recTabIdx >= 0) {
                advTabs->setCurrentIndex(recTabIdx);
            }
        }
    });
    onSettingsClicked();
}

QString BottomControlBar::formatElapsed(qint64 seconds)
{
    const qint64 h = seconds / 3600;
    const qint64 m = (seconds % 3600) / 60;
    const qint64 s = seconds % 60;
    return QStringLiteral("%1:%2:%3")
        .arg(h, 2, 10, QChar('0'))
        .arg(m, 2, 10, QChar('0'))
        .arg(s, 2, 10, QChar('0'));
}

void BottomControlBar::syncLicenseState()
{
    if (!licenseBtn_) {
        return;
    }
    LicenseManager *lm = LicenseManager::instance();
    if (!lm) {
        return;
    }
    const LicenseStatusInfo info = lm->statusInfo();
    QString state = QStringLiteral("free");
    QString text;
    QString tip;

    switch (info.status) {
    case LicenseStatusKind::ProSingle:
        state = QStringLiteral("pro");
        text = i18n::tr("BottomBar.LicensePro");
        tip = i18n::tr("BottomBar.LicenseProSingleTip")
                  .arg(info.holderName, info.holderEmail, info.orderId);
        break;
    case LicenseStatusKind::ProPortable:
        state = QStringLiteral("pro");
        text = i18n::tr("BottomBar.LicensePro");
        tip = i18n::tr("BottomBar.LicenseProPortableTip")
                  .arg(info.holderName, info.holderEmail, info.orderId);
        break;
    case LicenseStatusKind::Trial:
        state = QStringLiteral("trial");
        if (info.liveGraceActive) {
            text = i18n::tr("BottomBar.LicenseTrialGrace");
            tip = i18n::tr("License.Status.TrialGraceDesc");
        } else {
            text = i18n::tr("BottomBar.LicenseTrialDays").arg(info.trialDaysRemaining);
            tip = i18n::tr("BottomBar.LicenseTrialTip").arg(info.trialDaysRemaining);
        }
        break;
    case LicenseStatusKind::TrialClockTampered:
    case LicenseStatusKind::Free:
    default:
        state = QStringLiteral("free");
        text = i18n::tr("BottomBar.LicenseFree");
        tip = i18n::tr("BottomBar.LicenseFreeTip");
        break;
    }

    licenseBtn_->setText(text);
    licenseBtn_->setToolTip(tip);
    licenseBtn_->setProperty("licenseState", state);
    licenseBtn_->style()->unpolish(licenseBtn_);
    licenseBtn_->style()->polish(licenseBtn_);
}

void BottomControlBar::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    try {
        auto *self = static_cast<BottomControlBar *>(privateData);
        if (!self || self->shutDown_) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_STREAMING_STARTING:
        case OBS_FRONTEND_EVENT_STREAMING_STARTED:
        case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
        case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
        case OBS_FRONTEND_EVENT_RECORDING_STARTING:
        case OBS_FRONTEND_EVENT_RECORDING_STARTED:
        case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
        case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
        case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
        case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
        case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED:
        case OBS_FRONTEND_EVENT_VIRTUALCAM_STOPPED:
        case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING:
        case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED:
        case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPING:
        case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED: {
            QPointer<BottomControlBar> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_) {
                        guard->syncOutputStates();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        default:
            break;
        }
    } catch (...) {
    }
}
