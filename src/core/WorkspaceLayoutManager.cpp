#include "core/WorkspaceLayoutManager.hpp"
#include "core/DskEngine.hpp"
#include "core/HotkeyManager.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/MultistreamManager.hpp"
#include "core/TriggerManager.hpp"
#include "core/Validation.hpp"
#include "core/VerticalProgramManager.hpp"
#include "core/VideoOutputManager.hpp"
#include "ui/BottomControlBar.hpp"
#include "ui/CenterTransitionPanel.hpp"
#include "ui/FloatingDockController.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/MultistreamDialog.hpp"
#include "ui/PlaylistEditorDialog.hpp"
#include "ui/PreviewSelectionBar.hpp"
#include "ui/ShortcutsDialog.hpp"
#include "ui/SwitcherDock.hpp"
#include "ui/ThemeStyle.hpp"
#include "ui/TriggerManagerDialog.hpp"
#include "ui/VerticalMixerDock.hpp"
#include "ui/VerticalProgramDock.hpp"
#include "ui/VideoOutputsDialog.hpp"

#include <obs-frontend-api.h>
#include <util/base.h>

#include <QAction>
#include <QColor>
#include <QDockWidget>
#include <QEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QLayout>
#include <QMainWindow>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPen>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QTabWidget>
#include <QTimer>
#include <QToolBar>

#include <algorithm>
#include <array>

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kAutoStartKey = "switcher/autoStart";
constexpr const char *kSavedStateKey = "switcher/savedClassicState";
constexpr const char *kSavedStudioModeKey = "switcher/savedClassicStudioMode";
constexpr const char *kVerticalVisibleKey = "layout/verticalPanelVisible";
constexpr int kMonitorFrameThickness = 5;
constexpr qreal kMonitorCornerRadius = 7.0;

class TallyEdgeStrip final : public QWidget {
public:
    explicit TallyEdgeStrip(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("InputSwitcherTallyStrip"));
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setAutoFillBackground(false);
        hide();
    }

    void setColors(const QColor &borderColor, const QColor &fillColor)
    {
        borderColor_ = borderColor;
        fillColor_ = fillColor;
        update();
    }

    void setMetrics(const QSize &fullSize, const QPoint &offset)
    {
        if (fullSize_ != fullSize || offset_ != offset) {
            fullSize_ = fullSize;
            offset_ = offset;
            update();
        }
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        if (fullSize_.width() <= 2 || fullSize_.height() <= 2) {
            return;
        }
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const QRectF cardRect = QRectF(0.0, 0.0, fullSize_.width(), fullSize_.height())
                                    .translated(-offset_.x(), -offset_.y());
        const QRectF strokeRect = cardRect.adjusted(1.0, 1.0, -1.0, -1.0);
        QPainterPath fillPath;
        fillPath.addRoundedRect(cardRect, kMonitorCornerRadius, kMonitorCornerRadius);
        p.fillPath(fillPath, fillColor_);
        QPainterPath strokePath;
        strokePath.addRoundedRect(strokeRect, kMonitorCornerRadius - 1.0, kMonitorCornerRadius - 1.0);
        p.strokePath(strokePath, QPen(borderColor_, 2.0));
    }

private:
    QColor borderColor_;
    QColor fillColor_;
    QSize fullSize_;
    QPoint offset_;
};

class MonitorTallyFrame final : public QWidget {
public:
    explicit MonitorTallyFrame(const QColor &borderColor,
                               const QColor &ringFillColor,
                               int ringThickness = kMonitorFrameThickness,
                               QWidget *parent = nullptr)
        : QWidget(parent),
          ringThickness_(ringThickness)
    {
        setObjectName(QStringLiteral("InputSwitcherTallyFrameController"));
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setFixedSize(0, 0);
        hide();

        for (QPointer<TallyEdgeStrip> &strip : strips_) {
            strip = new TallyEdgeStrip(parent);
        }
        setColors(borderColor, ringFillColor);
    }

    ~MonitorTallyFrame() override
    {
        for (QPointer<TallyEdgeStrip> &strip : strips_) {
            if (strip) {
                strip->hide();
                delete strip.data();
                strip = nullptr;
            }
        }
    }

    void setColors(const QColor &borderColor, const QColor &ringFillColor)
    {
        for (const QPointer<TallyEdgeStrip> &strip : strips_) {
            if (strip) {
                strip->setColors(borderColor, ringFillColor);
            }
        }
    }

    void setFrameRect(const QRect &r)
    {
        const int t = std::max(1, ringThickness_);
        if (!r.isValid() || r.width() <= t * 2 || r.height() <= t * 2) {
            hideFrame();
            return;
        }
        const std::array<QRect, 4> rects = {
            QRect(r.x(), r.y(), r.width(), t),                            // top
            QRect(r.x(), r.y() + r.height() - t, r.width(), t),           // bottom
            QRect(r.x(), r.y() + t, t, r.height() - t * 2),               // left
            QRect(r.x() + r.width() - t, r.y() + t, t, r.height() - t * 2), // right
        };
        const std::array<QPoint, 4> offsets = {
            QPoint(0, 0),
            QPoint(0, r.height() - t),
            QPoint(0, t),
            QPoint(r.width() - t, t),
        };
        for (size_t i = 0; i < strips_.size(); ++i) {
            TallyEdgeStrip *strip = strips_[i].data();
            if (!strip) {
                continue;
            }
            if (strip->geometry() != rects[i]) {
                strip->setGeometry(rects[i]);
            }
            strip->setMetrics(r.size(), offsets[i]);
            if (!strip->isVisible()) {
                strip->show();
            }
            strip->raise();
        }
    }

    void hideFrame()
    {
        for (const QPointer<TallyEdgeStrip> &strip : strips_) {
            if (strip && strip->isVisible()) {
                strip->hide();
            }
        }
    }

private:
    std::array<QPointer<TallyEdgeStrip>, 4> strips_;
    int ringThickness_ = kMonitorFrameThickness;
};

QLabel *findTitleLabelInLayout(QLayout *layout, int depth = 0)
{
    if (!layout || depth > 2) {
        return nullptr;
    }
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem *item = layout->itemAt(i);
        if (!item) {
            continue;
        }
        if (QWidget *w = item->widget()) {
            if (auto *lbl = qobject_cast<QLabel *>(w)) {
                const QString obj = lbl->objectName();
                const QString txt = lbl->text().trimmed();
                if (!txt.isEmpty() && obj != QLatin1String("previewScalePercent") && !txt.endsWith(QLatin1Char('%'))) {
                    return lbl;
                }
            }
            if (QLabel *nested = w->findChild<QLabel *>(QStringLiteral("previewLabel"))) {
                return nested;
            }
        }
        if (QLayout *sub = item->layout()) {
            if (QLabel *found = findTitleLabelInLayout(sub, depth + 1)) {
                return found;
            }
        }
    }
    return nullptr;
}

QLabel *findPaneTitleLabel(QWidget *paneWidget, QLayout *paneLayout)
{
    if (paneWidget) {
        if (QLabel *direct = paneWidget->findChild<QLabel *>(QStringLiteral("previewLabel"))) {
            return direct;
        }
    }
    QLayout *rootLay = paneLayout ? paneLayout : (paneWidget ? paneWidget->layout() : nullptr);
    return findTitleLabelInLayout(rootLay);
}

bool layoutHasAnyVisibleWidget(QLayout *layout, int depth = 0)
{
    if (!layout || depth > 2) {
        return false;
    }
    for (int i = 0; i < layout->count(); ++i) {
        QLayoutItem *item = layout->itemAt(i);
        if (!item) {
            continue;
        }
        if (QWidget *w = item->widget()) {
            if (w->isVisible()) {
                return true;
            }
        }
        if (QLayout *sub = item->layout()) {
            if (layoutHasAnyVisibleWidget(sub, depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

QRect computePaneRect(QWidget *rootWidget, QWidget *paneWidget, QLayout *paneLayout)
{
    if (!rootWidget) {
        return {};
    }
    if (paneWidget) {
        if (!paneWidget->isVisible()) {
            return {};
        }
        if (paneWidget->parentWidget() == rootWidget) {
            return paneWidget->geometry();
        }
        return QRect(paneWidget->mapTo(rootWidget, QPoint(0, 0)), paneWidget->size());
    }
    if (paneLayout && layoutHasAnyVisibleWidget(paneLayout)) {
        return paneLayout->geometry();
    }
    return {};
}

const std::array<const char *, 5> kStandardObsDockNames = {
    "scenesDock",
    "sourcesDock",
    "mixerDock",
    "transitionsDock",
    "controlsDock",
};

bool isStandardObsDockName(const QString &name)
{
    for (const char *candidate : kStandardObsDockNames) {
        if (name == QLatin1String(candidate)) {
            return true;
        }
    }
    return false;
}

} // namespace

WorkspaceLayoutManager::WorkspaceLayoutManager(QObject *parent)
    : QObject(parent)
{
    loadPreferences();
    ThemeStyle::connectThemeChanged(this, [this]() { applyMonitorTheme(); });
}

WorkspaceLayoutManager::~WorkspaceLayoutManager()
{
    shutdown();
}

void WorkspaceLayoutManager::setDskEngine(DskEngine *dskEngine)
{
    dskEngine_ = dskEngine;
    if (centerPanel_) {
        centerPanel_->setDskEngine(dskEngine_.data());
    }
}

void WorkspaceLayoutManager::setAudioBusManager(AudioBusManager *audioBusManager)
{
    audioBusManager_ = audioBusManager;
    if (centerPanel_) {
        centerPanel_->setAudioBusManager(audioBusManager_.data());
    }
}

void WorkspaceLayoutManager::setVideoOutputManager(VideoOutputManager *videoOutputManager)
{
    if (videoOutputManager_ == videoOutputManager) {
        return;
    }
    if (videoOutputManager_) {
        disconnect(videoOutputManager_, nullptr, this, nullptr);
    }
    videoOutputManager_ = videoOutputManager;
    if (videoOutputManager_) {
        connect(videoOutputManager_, &VideoOutputManager::activeCountChanged, this, [this](int count) {
            if (bottomBar_) {
                bottomBar_->setVideoOutputsActiveCount(count);
            }
        });
        connect(videoOutputManager_, &VideoOutputManager::virtualCamActiveChanged, this, [this](bool active) {
            if (bottomBar_) {
                bottomBar_->setVirtualCamActive(active);
            }
        });
        if (bottomBar_) {
            bottomBar_->setVideoOutputsActiveCount(videoOutputManager_->activeOutputCount());
            bottomBar_->setVirtualCamActive(videoOutputManager_->isVirtualCamActive());
        }
    }
}

void WorkspaceLayoutManager::openVideoOutputsDialog()
{
    if (!videoOutputManager_) {
        return;
    }
    if (!videoOutputsDialog_) {
        videoOutputsDialog_ = new VideoOutputsDialog(videoOutputManager_.data(), mainWindow());
    }
    videoOutputsDialog_->syncUiFromManager();
    videoOutputsDialog_->show();
    videoOutputsDialog_->raise();
    videoOutputsDialog_->activateWindow();
}

void WorkspaceLayoutManager::setMultistreamManager(MultistreamManager *multistreamManager)
{
    if (multistreamManager_ == multistreamManager) {
        return;
    }
    if (multistreamManager_) {
        disconnect(multistreamManager_, nullptr, this, nullptr);
    }
    multistreamManager_ = multistreamManager;
    if (multistreamManager_) {
        connect(multistreamManager_, &MultistreamManager::activeCountChanged, this, [this](int count) {
            if (bottomBar_) {
                bottomBar_->setMultistreamActiveCount(count);
            }
        });
        if (bottomBar_) {
            bottomBar_->setMultistreamManager(multistreamManager_.data());
            bottomBar_->setMultistreamActiveCount(multistreamManager_->activeTargetCount());
        }
    }
}

void WorkspaceLayoutManager::openMultistreamDialog()
{
    if (!multistreamManager_) {
        return;
    }
    if (!multistreamDialog_) {
        multistreamDialog_ = new MultistreamDialog(multistreamManager_.data(), mainWindow());
    }
    multistreamDialog_->syncUiFromManager();
    multistreamDialog_->show();
    multistreamDialog_->raise();
    multistreamDialog_->activateWindow();
}

void WorkspaceLayoutManager::setTriggerManager(TriggerManager *triggerManager, InputManager *inputManager)
{
    if (triggerManager_) {
        disconnect(triggerManager_, nullptr, this, nullptr);
    }
    triggerManager_ = triggerManager;
    if (inputManager) {
        inputManager_ = inputManager;
    }
    if (triggerManager_) {
        if (centerPanel_) {
            triggerManager_->setCenterTransitionPanel(centerPanel_.data());
        }
        connect(triggerManager_, &TriggerManager::triggersChanged,
                this, &WorkspaceLayoutManager::syncTriggerBarState);
        syncTriggerBarState();
    }
}

void WorkspaceLayoutManager::syncTriggerBarState()
{
    if (!bottomBar_ || !triggerManager_) {
        return;
    }
    int active = 0;
    int exhausted = 0;
    triggerManager_->totalSummary(active, exhausted);
    bottomBar_->setTriggersState(active, exhausted, triggerManager_->globalEnabled());
}

void WorkspaceLayoutManager::openTriggerManagerDialog(const QString &filterSceneName)
{
    if (!triggerManager_) {
        return;
    }
    if (!triggerManagerDialog_) {
        InputManager *im = inputManager_.data();
        if (!im) {
            if (auto *switcher = qobject_cast<SwitcherDock *>(switcherWidget_.data())) {
                im = switcher->inputManager();
            }
        }
        triggerManagerDialog_ = new TriggerManagerDialog(triggerManager_.data(), im, mainWindow());
    }
    if (filterSceneName.isEmpty()) {
        triggerManagerDialog_->openGlobalOverview();
    } else {
        triggerManagerDialog_->openForInput(filterSceneName);
    }
}

void WorkspaceLayoutManager::setHotkeyManager(HotkeyManager *hotkeyManager)
{
    if (hotkeyManager_) {
        disconnect(hotkeyManager_, nullptr, this, nullptr);
    }
    hotkeyManager_ = hotkeyManager;
    if (hotkeyManager_) {
        if (centerPanel_) {
            hotkeyManager_->setCenterTransitionPanel(centerPanel_.data());
        }
        connect(hotkeyManager_, &HotkeyManager::shortcutsChanged,
                this, &WorkspaceLayoutManager::syncShortcutsBarState);
        syncShortcutsBarState();
    }
}

void WorkspaceLayoutManager::syncShortcutsBarState()
{
    if (!bottomBar_ || !hotkeyManager_) {
        return;
    }
    bottomBar_->setShortcutsState(hotkeyManager_->activeEnabledRuleCount(),
                                  hotkeyManager_->globalEnabled());
}

void WorkspaceLayoutManager::openShortcutsDialog()
{
    if (!hotkeyManager_) {
        return;
    }
    if (!shortcutsDialog_) {
        InputManager *im = inputManager_.data();
        if (!im) {
            if (auto *switcher = qobject_cast<SwitcherDock *>(switcherWidget_.data())) {
                im = switcher->inputManager();
            }
        }
        shortcutsDialog_ = new ShortcutsDialog(hotkeyManager_.data(), im, mainWindow());
    }
    shortcutsDialog_->openDialog();
}

void WorkspaceLayoutManager::openLicenseDialog(const QString &featureHint)
{
    LicenseDialog::showForFeature(mainWindow(), featureHint);
}

void WorkspaceLayoutManager::setMixerWidget(QWidget *mixerWidget)
{
    mixerWidget_ = mixerWidget;
    if (QDockWidget *mixerDock = findContainerDock(mixerWidget_.data())) {
        mixerDock->removeEventFilter(this);
        mixerDock->installEventFilter(this);
        if (!switcherMode_) {
            mixerDock->setVisible(false);
        }
    }
}

void WorkspaceLayoutManager::setPlaylistWidget(QWidget *playlistWidget)
{
    playlistWidget_ = playlistWidget;
    if (QDockWidget *plDock = findContainerDock(playlistWidget_.data())) {
        plDock->removeEventFilter(this);
        plDock->installEventFilter(this);
        if (!switcherMode_) {
            plDock->setVisible(false);
        }
    }
}

void WorkspaceLayoutManager::setVerticalWidget(QWidget *verticalWidget, VerticalProgramManager *verticalManager)
{
    verticalWidget_ = verticalWidget;
    verticalManager_ = verticalManager;
    if (auto *vDock = qobject_cast<VerticalProgramDock *>(verticalWidget_.data())) {
        connect(vDock, &VerticalProgramDock::hideRequested, this, [this]() {
            setVerticalPanelVisible(false);
        });
        connect(vDock, &VerticalProgramDock::multistreamRequested, this, [this]() {
            openMultistreamDialog();
        });
        if (FloatingDockController *ctrl = vDock->dockController()) {
            ctrl->setPanelVisible(verticalPanelVisible_);
        }
    }
    if (QDockWidget *container = findContainerDock(verticalWidget_.data())) {
        container->removeEventFilter(this);
        container->installEventFilter(this);
        if (!switcherMode_ || !verticalPanelVisible_) {
            container->setVisible(false);
        }
    }
    if (bottomBar_) {
        bottomBar_->setVerticalActive(verticalPanelVisible_);
        if (verticalManager_) {
            bottomBar_->setVerticalRecordingActive(verticalManager_->isRecordingActive());
        }
    }
    if (verticalManager_) {
        connect(verticalManager_, &VerticalProgramManager::recordingStateChanged,
                this, [this](bool active) {
                    if (bottomBar_) {
                        bottomBar_->setVerticalRecordingActive(active);
                    }
                });
        verticalManager_->setPreviewVisible(switcherMode_ && verticalPanelVisible_);
    }
}

void WorkspaceLayoutManager::setVerticalPanelVisible(bool visible)
{
    verticalPanelVisible_ = visible;
    savePreferences();
    if (bottomBar_) {
        bottomBar_->setVerticalActive(visible);
    }
    if (auto *vDock = qobject_cast<VerticalProgramDock *>(verticalWidget_.data())) {
        if (FloatingDockController *ctrl = vDock->dockController()) {
            ctrl->setPanelVisible(switcherMode_ && visible);
        }
    }
    if (verticalManager_) {
        verticalManager_->setPreviewVisible(switcherMode_ && visible);
    }
    emit verticalPanelVisibilityChanged(visible);
}

bool WorkspaceLayoutManager::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == contextBarWidget_ && switcherMode_ && !shutDown_ && event && event->type() == QEvent::Show) {
        QPointer<QWidget> bar = contextBarWidget_;
        QTimer::singleShot(0, this, [bar, this]() {
            if (bar && switcherMode_ && !shutDown_) {
                bar->hide();
            }
        });
    } else if (!switcherMode_ && !shutDown_ && event && event->type() == QEvent::Show) {
        if (auto *dock = qobject_cast<QDockWidget *>(watched)) {
            if (dock == findContainerDock(switcherWidget_.data()) ||
                dock == findContainerDock(mixerWidget_.data()) ||
                dock == findContainerDock(playlistWidget_.data()) ||
                dock == findContainerDock(verticalWidget_.data())) {
                QPointer<QDockWidget> dockGuard(dock);
                QTimer::singleShot(0, this, [dockGuard, this]() {
                    if (dockGuard && !switcherMode_ && !shutDown_) {
                        dockGuard->setVisible(false);
                    }
                });
            }
        }
    } else if (switcherMode_ && !shutDown_ && event && isPreviewOrProgramDescendant(watched)) {
        const QEvent::Type t = event->type();
        if (t == QEvent::ContextMenu) {
            event->accept();
            return true;
        }
        if (t == QEvent::MouseButtonPress || t == QEvent::MouseButtonRelease || t == QEvent::MouseButtonDblClick) {
            if (auto *me = static_cast<QMouseEvent *>(event); me->button() == Qt::RightButton) {
                event->accept();
                return true;
            }
        }
        if (t == QEvent::ChildAdded) {
            QPointer<WorkspaceLayoutManager> guard(this);
            QTimer::singleShot(0, this, [guard]() {
                if (guard && guard->switcherMode_ && !guard->shutDown_) {
                    guard->updateMonitorContextMenuFilters(true);
                }
            });
        }
        if (watched == previewRootWidget_ || watched == previewPaneWidget_ || watched == programPaneWidget_) {
            if (t == QEvent::Resize || t == QEvent::Move) {
                updateMonitorFramesGeometry();
            } else if (t == QEvent::LayoutRequest || t == QEvent::Show || t == QEvent::Hide) {
                QPointer<WorkspaceLayoutManager> guard(this);
                QTimer::singleShot(0, this, [guard]() {
                    if (guard && guard->switcherMode_ && !guard->shutDown_) {
                        guard->updateMonitorFramesGeometry();
                    }
                });
            }
        }
    }
    return QObject::eventFilter(watched, event);
}

QWidget *WorkspaceLayoutManager::findObsContextBar(QMainWindow *mw) const
{
    if (!mw || !mw->centralWidget()) {
        return nullptr;
    }

    QWidget *cw = mw->centralWidget();
    if (QWidget *direct = cw->findChild<QWidget *>(QStringLiteral("contextContainer"))) {
        return direct;
    }

    const QList<QWidget *> children = cw->findChildren<QWidget *>();
    for (QWidget *w : children) {
        if (!w || w == centerPanel_ || w == obsCenterColumn_) {
            continue;
        }
        const QString name = w->objectName();
        const QString cls = QString::fromLatin1(w->metaObject()->className());
        if (name == QLatin1String("contextSubContainer") ||
            name == QLatin1String("sourceToolbar") ||
            cls.contains(QStringLiteral("ContextBar"))) {
            return w;
        }
    }
    return nullptr;
}

void WorkspaceLayoutManager::initialize(QWidget *switcherWidget)
{
    if (initialized_ || shutDown_) {
        return;
    }
    initialized_ = true;
    switcherWidget_ = switcherWidget;

    QMainWindow *mw = mainWindow();
    if (!mw) {
        blog(LOG_WARNING, "[InputSwitcher] Main QMainWindow not available during layout init");
        return;
    }

    // Bottom horizontal toolbar (control & telemetry bar)
    bottomToolBar_ = new QToolBar(obs_inputswitcher::i18n::tr("Plugin.BottomToolbarTitle"), mw);
    bottomToolBar_->setObjectName(QStringLiteral("inputswitcher_bottom_bar"));
    bottomToolBar_->setMovable(false);
    bottomToolBar_->setFloatable(false);
    bottomToolBar_->setContextMenuPolicy(Qt::PreventContextMenu);
    bottomToolBar_->setAllowedAreas(Qt::BottomToolBarArea);

    bottomBar_ = new BottomControlBar(bottomToolBar_);
    bottomToolBar_->addWidget(bottomBar_);
    mw->addToolBar(Qt::BottomToolBarArea, bottomToolBar_);
    bottomToolBar_->hide();

    connect(bottomBar_, &BottomControlBar::exitSwitcherModeRequested, this, [this]() {
        setSwitcherMode(false);
    });
    connect(bottomBar_, &BottomControlBar::autoStartToggled, this, &WorkspaceLayoutManager::setAutoStartSwitcher);
    connect(bottomBar_, &BottomControlBar::addInputRequested, this, &WorkspaceLayoutManager::addInputRequested);
    connect(bottomBar_, &BottomControlBar::multistreamRequested, this, &WorkspaceLayoutManager::openMultistreamDialog);
    connect(bottomBar_, &BottomControlBar::videoOutputsRequested, this, &WorkspaceLayoutManager::openVideoOutputsDialog);
    connect(bottomBar_, &BottomControlBar::verticalToggleRequested, this, &WorkspaceLayoutManager::setVerticalPanelVisible);
    connect(bottomBar_, &BottomControlBar::virtualCamToggleRequested, this, [this](bool checked) {
        if (videoOutputManager_) {
            videoOutputManager_->setVirtualCamActive(checked);
        }
    });
    connect(bottomBar_, &BottomControlBar::triggersRequested, this, [this]() {
        openTriggerManagerDialog();
    });
    connect(bottomBar_, &BottomControlBar::shortcutsRequested, this, &WorkspaceLayoutManager::openShortcutsDialog);
    connect(bottomBar_, &BottomControlBar::licenseRequested, this, [this]() {
        openLicenseDialog();
    });
    bottomBar_->setAutoStartChecked(autoStartSwitcher_);
    bottomBar_->setVerticalActive(verticalPanelVisible_);
    if (videoOutputManager_) {
        bottomBar_->setVideoOutputsActiveCount(videoOutputManager_->activeOutputCount());
        bottomBar_->setVirtualCamActive(videoOutputManager_->isVirtualCamActive());
    }
    if (multistreamManager_) {
        bottomBar_->setMultistreamManager(multistreamManager_.data());
        bottomBar_->setMultistreamActiveCount(multistreamManager_->activeTargetCount());
    }
    syncTriggerBarState();
    syncShortcutsBarState();

    // Tools menu checkable action so user can always toggle InputSwitcher Mode from Tools menu
    auto *actionPtr = static_cast<QAction *>(
        obs_frontend_add_tools_menu_qaction(obs_inputswitcher::i18n::cstr("Plugin.ToolsMenuMode")));
    if (actionPtr) {
        toolsMenuAction_ = actionPtr;
        toolsMenuAction_->setCheckable(true);
        toolsMenuAction_->setChecked(false);
        connect(toolsMenuAction_, &QAction::toggled, this, &WorkspaceLayoutManager::setSwitcherMode);
    }

    auto *licActionPtr = static_cast<QAction *>(
        obs_frontend_add_tools_menu_qaction(obs_inputswitcher::i18n::cstr("Plugin.ToolsMenuLicense")));
    if (licActionPtr) {
        toolsLicenseAction_ = licActionPtr;
        connect(toolsLicenseAction_, &QAction::triggered, this, [this]() {
            openLicenseDialog();
        });
    }

    for (QWidget *panelWidget : {switcherWidget_.data(), mixerWidget_.data(), playlistWidget_.data(), verticalWidget_.data()}) {
        if (QDockWidget *dock = findContainerDock(panelWidget)) {
            dock->removeEventFilter(this);
            dock->installEventFilter(this);
            if (!switcherMode_) {
                dock->setVisible(false);
            }
        }
    }

    if (autoStartSwitcher_) {
        QPointer<WorkspaceLayoutManager> guard(this);
        QTimer::singleShot(150, this, [guard]() {
            if (guard && !guard->shutDown_) {
                guard->setSwitcherMode(true);
            }
        });
    }
}

void WorkspaceLayoutManager::shutdown()
{
    if (shutDown_) {
        return;
    }
    shutDown_ = true;

    if (centerPanel_) {
        centerPanel_->shutdown();
    }
    removeCenterTransitionPanel();
    if (previewFrame_) {
        delete previewFrame_;
        previewFrame_ = nullptr;
    }
    if (programFrame_) {
        delete programFrame_;
        programFrame_ = nullptr;
    }
    if (centerPanel_) {
        delete centerPanel_;
        centerPanel_ = nullptr;
    }

    if (videoOutputsDialog_) {
        videoOutputsDialog_->close();
        delete videoOutputsDialog_.data();
        videoOutputsDialog_ = nullptr;
    }
    if (multistreamDialog_) {
        multistreamDialog_->close();
        delete multistreamDialog_.data();
        multistreamDialog_ = nullptr;
    }
    if (triggerManagerDialog_) {
        triggerManagerDialog_->close();
        delete triggerManagerDialog_.data();
        triggerManagerDialog_ = nullptr;
    }
    if (shortcutsDialog_) {
        shortcutsDialog_->close();
        delete shortcutsDialog_.data();
        shortcutsDialog_ = nullptr;
    }
    if (bottomBar_) {
        bottomBar_->shutdown();
    }

    if (switcherMode_) {
        FloatingDockController::saveAllPlacements();
        if (auto *switcher = qobject_cast<SwitcherDock *>(switcherWidget_.data())) {
            if (FloatingDockController *ctrl = switcher->dockController()) {
                ctrl->prepareForShutdown();
            }
        }
        if (auto *mixer = qobject_cast<VerticalMixerDock *>(mixerWidget_.data())) {
            if (FloatingDockController *ctrl = mixer->dockController()) {
                ctrl->prepareForShutdown();
            }
        }
        if (auto *playlist = qobject_cast<PlaylistEditorDialog *>(playlistWidget_.data())) {
            if (FloatingDockController *ctrl = playlist->dockController()) {
                ctrl->prepareForShutdown();
            }
        }
        if (auto *vDock = qobject_cast<VerticalProgramDock *>(verticalWidget_.data())) {
            if (FloatingDockController *ctrl = vDock->dockController()) {
                ctrl->prepareForShutdown();
            }
        }
        exitSwitcherMode();
    } else {
        auto suspendAndPrepare = [](auto *w) {
            if (!w) {
                return;
            }
            if (FloatingDockController *ctrl = w->dockController()) {
                ctrl->suspendForClassicMode();
                ctrl->prepareForShutdown();
            }
        };
        suspendAndPrepare(qobject_cast<SwitcherDock *>(switcherWidget_.data()));
        suspendAndPrepare(qobject_cast<VerticalMixerDock *>(mixerWidget_.data()));
        suspendAndPrepare(qobject_cast<PlaylistEditorDialog *>(playlistWidget_.data()));
        suspendAndPrepare(qobject_cast<VerticalProgramDock *>(verticalWidget_.data()));
    }

    QMainWindow *mw = mainWindow();
    if (mw && bottomToolBar_) {
        mw->removeToolBar(bottomToolBar_);
        delete bottomToolBar_;
        bottomToolBar_ = nullptr;
        bottomBar_ = nullptr;
    }
}

BottomControlBar *WorkspaceLayoutManager::bottomBar() const
{
    return bottomBar_.data();
}

QMainWindow *WorkspaceLayoutManager::mainWindow() const
{
    return static_cast<QMainWindow *>(obs_frontend_get_main_window());
}

QDockWidget *WorkspaceLayoutManager::findContainerDock(QWidget *widget) const
{
    QWidget *w = widget;
    while (w) {
        if (auto *dock = qobject_cast<QDockWidget *>(w)) {
            return dock;
        }
        w = w->parentWidget();
    }
    return nullptr;
}

bool WorkspaceLayoutManager::hasAnyVisibleStandardDock(QMainWindow *mw) const
{
    if (!mw) {
        return false;
    }
    const QList<QDockWidget *> allDocks = mw->findChildren<QDockWidget *>();
    for (QDockWidget *dock : allDocks) {
        if (dock && isStandardObsDockName(dock->objectName()) && dock->isVisible()) {
            return true;
        }
    }
    return false;
}

void WorkspaceLayoutManager::setSwitcherMode(bool enabled)
{
    if (shutDown_ || switcherMode_ == enabled) {
        return;
    }

    if (enabled) {
        enterSwitcherMode();
    } else {
        exitSwitcherMode();
    }

    if (toolsMenuAction_) {
        QSignalBlocker blocker(toolsMenuAction_);
        toolsMenuAction_->setChecked(switcherMode_);
    }

    emit switcherModeChanged(switcherMode_);
}

void WorkspaceLayoutManager::toggleSwitcherMode()
{
    setSwitcherMode(!switcherMode_);
}

void WorkspaceLayoutManager::setAutoStartSwitcher(bool enabled)
{
    if (autoStartSwitcher_ == enabled) {
        return;
    }
    autoStartSwitcher_ = enabled;
    savePreferences();
    if (bottomBar_) {
        bottomBar_->setAutoStartChecked(autoStartSwitcher_);
    bottomBar_->setVerticalActive(verticalPanelVisible_);
    }
    emit autoStartSwitcherChanged(autoStartSwitcher_);
}

void WorkspaceLayoutManager::installCenterTransitionPanel()
{
    if (shutDown_ || !switcherMode_) {
        return;
    }

    QMainWindow *mw = mainWindow();
    if (!mw || !mw->centralWidget()) {
        return;
    }

    QWidget *cw = mw->centralWidget();
    QSlider *obsTbar = nullptr;
    const QList<QSlider *> sliders = cw->findChildren<QSlider *>();
    for (QSlider *s : sliders) {
        if (s && (s->objectName() == QLatin1String("tBar") || s->maximum() >= 1000)) {
            obsTbar = s;
            break;
        }
    }

    if (!obsTbar) {
        // OBS may finish constructing Studio Mode widgets one event-loop tick later
        QPointer<WorkspaceLayoutManager> guard(this);
        QTimer::singleShot(50, this, [guard]() {
            if (guard && guard->switcherMode_ && !guard->shutDown_) {
                guard->installCenterTransitionPanel();
            }
        });
        return;
    }

    QWidget *centerColumn = obsTbar->parentWidget();
    QBoxLayout *rowLayout = nullptr;
    while (centerColumn && centerColumn != cw) {
        if (QWidget *parent = centerColumn->parentWidget()) {
            if (auto *hbox = qobject_cast<QHBoxLayout *>(parent->layout())) {
                if (hbox->count() >= 3) {
                    rowLayout = hbox;
                    break;
                }
            }
        }
        centerColumn = centerColumn->parentWidget();
    }

    if (!centerColumn || !rowLayout) {
        return;
    }

    obsCenterColumn_ = centerColumn;
    previewProgramRowLayout_ = rowLayout;

    if (!centerPanel_) {
        centerPanel_ = new CenterTransitionPanel(centerColumn->parentWidget());
    }
    centerPanel_->setDskEngine(dskEngine_.data());
    centerPanel_->setAudioBusManager(audioBusManager_.data());
    centerPanel_->setObsTbar(obsTbar);
    if (triggerManager_) {
        triggerManager_->setCenterTransitionPanel(centerPanel_.data());
    }
    if (hotkeyManager_) {
        hotkeyManager_->setCenterTransitionPanel(centerPanel_.data());
    }

    if (rowLayout->indexOf(centerPanel_) < 0) {
        const int idx = std::max(0, rowLayout->indexOf(centerColumn));
        rowLayout->insertWidget(idx, centerPanel_);
    }

    centerColumn->hide();
    centerPanel_->show();

    QWidget *rootWidget = rowLayout->parentWidget();
    if (!rootWidget) {
        return;
    }

    if (previewRootWidget_ != rootWidget) {
        if (previewRootWidget_) {
            previewRootWidget_->removeEventFilter(this);
        }
        if (previewFrame_) {
            delete previewFrame_;
            previewFrame_ = nullptr;
        }
        if (programFrame_) {
            delete programFrame_;
            programFrame_ = nullptr;
        }
        previewRootWidget_ = rootWidget;
        previewRootWidget_->installEventFilter(this);
    }

    auto findPaneInRange = [&](int from, int to, bool skipDisabled,
                               QWidget *&outWidget, QLayout *&outLayout) {
        outWidget = nullptr;
        outLayout = nullptr;
        for (int i = from; i < to; ++i) {
            QLayoutItem *item = rowLayout->itemAt(i);
            if (!item) {
                continue;
            }
            QWidget *w = item->widget();
            QLayout *lay = item->layout();
            if (!w && !lay) {
                continue;
            }
            if (w) {
                if (w == centerColumn || w == centerPanel_ ||
                    (skipDisabled && w->objectName() == QLatin1String("previewDisabledWidget"))) {
                    continue;
                }
                if (w->isVisible() || !outWidget) {
                    outWidget = w;
                    outLayout = w->layout();
                    if (w->isVisible()) {
                        return;
                    }
                }
            } else if (lay && layoutHasAnyVisibleWidget(lay)) {
                outWidget = nullptr;
                outLayout = lay;
                return;
            }
        }
    };

    const int centerIdx = rowLayout->indexOf(centerPanel_);
    QWidget *foundPreviewWidget = nullptr;
    QLayout *foundPreviewLayout = nullptr;
    QWidget *foundProgramWidget = nullptr;
    QLayout *foundProgramLayout = nullptr;
    findPaneInRange(0, centerIdx, true, foundPreviewWidget, foundPreviewLayout);
    findPaneInRange(centerIdx + 1, rowLayout->count(), false, foundProgramWidget, foundProgramLayout);

    auto setupMonitorPane = [&](QWidget *foundWidget,
                                QLayout *foundLayout,
                                QPointer<QWidget> &paneWidget,
                                QPointer<QLayout> &paneLayout,
                                QPointer<QLabel> &titleLabel,
                                QPointer<QWidget> &frame,
                                QMargins &savedMargins,
                                QString &savedLabelStyle,
                                bool &hasSavedState,
                                const QString &borderHex,
                                const QString &ringFillHex,
                                const QString &headerBgHex,
                                const QString &labelTextHex) {
        if (paneWidget != foundWidget) {
            if (paneWidget) {
                paneWidget->removeEventFilter(this);
            }
            paneWidget = foundWidget;
            if (paneWidget) {
                paneWidget->installEventFilter(this);
            }
        }
        if (paneLayout != foundLayout) {
            if (hasSavedState && paneLayout) {
                paneLayout->setContentsMargins(savedMargins);
            }
            paneLayout = foundLayout;
            savedMargins = paneLayout ? paneLayout->contentsMargins() : QMargins();
        }
        QLabel *foundLabel = findPaneTitleLabel(paneWidget.data(), paneLayout.data());
        if (titleLabel != foundLabel) {
            if (hasSavedState && titleLabel) {
                titleLabel->setStyleSheet(savedLabelStyle);
            }
            titleLabel = foundLabel;
            savedLabelStyle = titleLabel ? titleLabel->styleSheet() : QString();
        }
        hasSavedState = true;
        if (paneLayout) {
            paneLayout->setContentsMargins(
                kMonitorFrameThickness, kMonitorFrameThickness, kMonitorFrameThickness, kMonitorFrameThickness);
        }
        if (titleLabel) {
            titleLabel->setStyleSheet(QStringLiteral(
                "background: %1;"
                "color: %2;"
                "border-bottom: 2px solid %3;"
                "font-size: 11px;"
                "font-weight: 800;"
                "letter-spacing: 0.6px;"
                "padding: 4px 10px;"
                "border-top-left-radius: 4px;"
                "border-top-right-radius: 4px;"
            ).arg(headerBgHex, labelTextHex, borderHex));
        }
        if (!frame && (paneWidget || paneLayout)) {
            frame = new MonitorTallyFrame(
                QColor(borderHex),
                QColor(ringFillHex),
                kMonitorFrameThickness,
                previewRootWidget_.data());
        }
    };

    const ThemeStyle::Tokens t = ThemeStyle::tokens();

    setupMonitorPane(foundPreviewWidget,
                     foundPreviewLayout,
                     previewPaneWidget_,
                     previewPaneLayout_,
                     previewTitleLabel_,
                     previewFrame_,
                     savedPreviewMargins_,
                     savedPreviewLabelStyle_,
                     hasSavedPreviewState_,
                     t.pvwBorder,
                     t.pvwTintBg,
                     t.pvwHeaderBg,
                     t.pvwLabelFg);

    if (auto *pvwBox = qobject_cast<QBoxLayout *>(previewPaneLayout_.data())) {
        if (!previewSelBar_) {
            previewSelBar_ = new PreviewSelectionBar(
                previewPaneWidget_ ? previewPaneWidget_.data() : previewRootWidget_.data());
            previewSelBar_->initialize();
        }
        if (pvwBox->indexOf(previewSelBar_) < 0) {
            pvwBox->addWidget(previewSelBar_);
        }
        previewSelBar_->show();
    }

    setupMonitorPane(foundProgramWidget,
                     foundProgramLayout,
                     programPaneWidget_,
                     programPaneLayout_,
                     programTitleLabel_,
                     programFrame_,
                     savedProgramMargins_,
                     savedProgramLabelStyle_,
                     hasSavedProgramState_,
                     t.pgmBorder,
                     t.pgmTintBg,
                     t.pgmHeaderBg,
                     t.pgmLabelFg);

    updateMonitorFramesGeometry();
    updateMonitorContextMenuFilters(true);
    QPointer<WorkspaceLayoutManager> guard(this);
    QTimer::singleShot(0, this, [guard]() {
        if (guard && guard->switcherMode_ && !guard->shutDown_) {
            guard->updateMonitorFramesGeometry();
            guard->updateMonitorContextMenuFilters(true);
        }
    });
    QTimer::singleShot(60, this, [guard]() {
        if (guard && guard->switcherMode_ && !guard->shutDown_) {
            guard->updateMonitorFramesGeometry();
            guard->updateMonitorContextMenuFilters(true);
        }
    });
}

void WorkspaceLayoutManager::applyMonitorTheme()
{
    if (!switcherMode_ || shutDown_) {
        return;
    }

    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    auto updatePane = [](const QPointer<QLabel> &titleLabel,
                         const QPointer<QWidget> &frame,
                         const QString &borderHex,
                         const QString &ringFillHex,
                         const QString &headerBgHex,
                         const QString &labelTextHex) {
        if (titleLabel) {
            titleLabel->setStyleSheet(QStringLiteral(
                "background: %1;"
                "color: %2;"
                "border-bottom: 2px solid %3;"
                "font-size: 11px;"
                "font-weight: 800;"
                "letter-spacing: 0.6px;"
                "padding: 4px 10px;"
                "border-top-left-radius: 4px;"
                "border-top-right-radius: 4px;"
            ).arg(headerBgHex, labelTextHex, borderHex));
        }
        if (auto *tallyFrame = dynamic_cast<MonitorTallyFrame *>(frame.data())) {
            tallyFrame->setColors(QColor(borderHex), QColor(ringFillHex));
        }
    };

    updatePane(previewTitleLabel_, previewFrame_, t.pvwBorder, t.pvwTintBg, t.pvwHeaderBg, t.pvwLabelFg);
    updatePane(programTitleLabel_, programFrame_, t.pgmBorder, t.pgmTintBg, t.pgmHeaderBg, t.pgmLabelFg);
}

bool WorkspaceLayoutManager::isPreviewOrProgramDescendant(QObject *obj) const
{
    auto *w = qobject_cast<QWidget *>(obj);
    if (!w) {
        return false;
    }
    if (w == centerPanel_ || (centerPanel_ && centerPanel_->isAncestorOf(w)) ||
        w == previewSelBar_ || (previewSelBar_ && previewSelBar_->isAncestorOf(w)) ||
        w == obsCenterColumn_ || (obsCenterColumn_ && obsCenterColumn_->isAncestorOf(w)) ||
        w == previewFrame_ || w == programFrame_ ||
        w->objectName() == QLatin1String("InputSwitcherTallyStrip")) {
        return false;
    }
    if (w == previewRootWidget_ || w == previewPaneWidget_ || w == programPaneWidget_) {
        return true;
    }
    return previewRootWidget_ && previewRootWidget_->isAncestorOf(w);
}

void WorkspaceLayoutManager::updateMonitorContextMenuFilters(bool install)
{
    for (const auto &w : filteredMonitorWidgets_) {
        if (w) {
            w->removeEventFilter(this);
        }
    }
    filteredMonitorWidgets_.clear();

    if (!install || !switcherMode_ || shutDown_ || !previewRootWidget_) {
        return;
    }

    const QList<QWidget *> allChildren = previewRootWidget_->findChildren<QWidget *>();
    for (QWidget *w : allChildren) {
        if (!w || !isPreviewOrProgramDescendant(w)) {
            continue;
        }
        w->installEventFilter(this);
        filteredMonitorWidgets_.emplace_back(w);
    }
}

void WorkspaceLayoutManager::updateMonitorFramesGeometry()
{
    auto hideTallyFrame = [](const QPointer<QWidget> &frame) {
        if (auto *tallyFrame = dynamic_cast<MonitorTallyFrame *>(frame.data())) {
            tallyFrame->hideFrame();
        } else if (frame) {
            frame->hide();
        }
    };

    if (!switcherMode_ || shutDown_ || !previewRootWidget_) {
        hideTallyFrame(previewFrame_);
        hideTallyFrame(programFrame_);
        return;
    }

    auto syncFrame = [this, &hideTallyFrame](const QPointer<QWidget> &frame,
                                             const QPointer<QWidget> &paneWidget,
                                             const QPointer<QLayout> &paneLayout) {
        if (!frame) {
            return;
        }
        const QRect r = computePaneRect(previewRootWidget_.data(), paneWidget.data(), paneLayout.data());
        if (!r.isValid() || r.width() < 20 || r.height() < 20) {
            hideTallyFrame(frame);
            return;
        }
        if (auto *tallyFrame = dynamic_cast<MonitorTallyFrame *>(frame.data())) {
            tallyFrame->setFrameRect(r);
        }
    };

    syncFrame(previewFrame_, previewPaneWidget_, previewPaneLayout_);
    syncFrame(programFrame_, programPaneWidget_, programPaneLayout_);
}

void WorkspaceLayoutManager::removeCenterTransitionPanel()
{
    updateMonitorContextMenuFilters(false);
    if (previewSelBar_) {
        previewSelBar_->shutdown();
        if (previewPaneLayout_) {
            previewPaneLayout_->removeWidget(previewSelBar_);
        }
        previewSelBar_->hide();
        delete previewSelBar_.data();
        previewSelBar_ = nullptr;
    }
    if (previewRootWidget_) {
        previewRootWidget_->removeEventFilter(this);
        previewRootWidget_ = nullptr;
    }

    auto restorePane = [this](QPointer<QWidget> &paneWidget,
                              QPointer<QLayout> &paneLayout,
                              QPointer<QLabel> &titleLabel,
                              QPointer<QWidget> &frame,
                              const QMargins &savedMargins,
                              const QString &savedLabelStyle,
                              bool &hasSavedState) {
        if (paneWidget) {
            paneWidget->removeEventFilter(this);
            paneWidget = nullptr;
        }
        if (frame) {
            frame->hide();
            delete frame;
            frame = nullptr;
        }
        if (hasSavedState) {
            if (paneLayout) {
                paneLayout->setContentsMargins(savedMargins);
                paneLayout->activate();
            }
            if (titleLabel) {
                titleLabel->setStyleSheet(savedLabelStyle);
                titleLabel->update();
            }
            hasSavedState = false;
        }
        paneLayout = nullptr;
        titleLabel = nullptr;
    };

    restorePane(previewPaneWidget_, previewPaneLayout_, previewTitleLabel_, previewFrame_,
                savedPreviewMargins_, savedPreviewLabelStyle_, hasSavedPreviewState_);
    restorePane(programPaneWidget_, programPaneLayout_, programTitleLabel_, programFrame_,
                savedProgramMargins_, savedProgramLabelStyle_, hasSavedProgramState_);

    if (previewProgramRowLayout_ && centerPanel_) {
        previewProgramRowLayout_->removeWidget(centerPanel_);
    }
    if (centerPanel_) {
        centerPanel_->setObsTbar(nullptr);
        centerPanel_->hide();
    }
    if (obsCenterColumn_) {
        obsCenterColumn_->show();
    }
}

void WorkspaceLayoutManager::enterSwitcherMode()
{
    QMainWindow *mw = mainWindow();
    if (!mw) {
        return;
    }

    QDockWidget *switcherDock = findContainerDock(switcherWidget_.data());
    QDockWidget *mixerDock = findContainerDock(mixerWidget_.data());
    QDockWidget *playlistDock = findContainerDock(playlistWidget_.data());
    QDockWidget *verticalDock = findContainerDock(verticalWidget_.data());
    const QList<QDockWidget *> allDocks = mw->findChildren<QDockWidget *>();
    const bool classicVisibleNow = hasAnyVisibleStandardDock(mw);

    // Only snapshot classic layout when standard docks are genuinely visible
    if (classicVisibleNow) {
        savedMainWindowState_ = mw->saveState();
        savedStudioMode_ = obs_frontend_preview_program_mode_active();
        hasSnapshot_ = true;

        savedDockVisibility_.clear();
        for (QDockWidget *dock : allDocks) {
            if (!dock || dock == switcherDock || dock == mixerDock || dock == playlistDock || dock == verticalDock ||
                !isStandardObsDockName(dock->objectName())) {
                continue;
            }
            savedDockVisibility_.emplace_back(QPointer<QDockWidget>(dock), dock->isVisible());
        }
        savePreferences();
    } else if (!hasSnapshot_) {
        savedStudioMode_ = obs_frontend_preview_program_mode_active();
    }

    for (QDockWidget *dock : allDocks) {
        if (!dock || dock == switcherDock || dock == mixerDock || dock == playlistDock || dock == verticalDock ||
            !isStandardObsDockName(dock->objectName())) {
            continue;
        }
        dock->setVisible(false);
    }

    // Studio Mode gives side-by-side Preview (left) and Program (right) in the central canvas
    if (!obs_frontend_preview_program_mode_active()) {
        obs_frontend_set_preview_program_mode(true);
    }

    switcherMode_ = true;
    if (auto *vDock = qobject_cast<VerticalProgramDock *>(verticalWidget_.data())) {
        if (FloatingDockController *ctrl = vDock->dockController()) {
            ctrl->setPanelVisible(verticalPanelVisible_);
        }
    }
    FloatingDockController::applySavedLayout(mw);
    if (verticalManager_) {
        verticalManager_->setPreviewVisible(verticalPanelVisible_);
    }

    if (bottomToolBar_) {
        bottomToolBar_->show();
    }

    if (QWidget *ctxBar = findObsContextBar(mw)) {
        if (contextBarWidget_ != ctxBar) {
            if (contextBarWidget_) {
                contextBarWidget_->removeEventFilter(this);
            }
            contextBarWidget_ = ctxBar;
            contextBarWidget_->installEventFilter(this);
        }
        if (!hasContextBarSnapshot_) {
            savedContextBarVisible_ = ctxBar->isVisible();
            hasContextBarSnapshot_ = true;
        }
        ctxBar->hide();
    }

    installCenterTransitionPanel();
    blog(LOG_INFO, "[InputSwitcher] Entered InputSwitcher Mode");
}

void WorkspaceLayoutManager::exitSwitcherMode()
{
    FloatingDockController::saveAllPlacements();
    switcherMode_ = false;
    if (verticalManager_) {
        verticalManager_->setPreviewVisible(false);
    }

    if (auto *switcher = qobject_cast<SwitcherDock *>(switcherWidget_.data())) {
        if (FloatingDockController *ctrl = switcher->dockController()) {
            ctrl->suspendForClassicMode();
        }
    }
    if (auto *mixer = qobject_cast<VerticalMixerDock *>(mixerWidget_.data())) {
        if (FloatingDockController *ctrl = mixer->dockController()) {
            ctrl->suspendForClassicMode();
        }
    }
    if (auto *playlist = qobject_cast<PlaylistEditorDialog *>(playlistWidget_.data())) {
        if (FloatingDockController *ctrl = playlist->dockController()) {
            ctrl->suspendForClassicMode();
        }
    }
    if (auto *vDock = qobject_cast<VerticalProgramDock *>(verticalWidget_.data())) {
        if (FloatingDockController *ctrl = vDock->dockController()) {
            ctrl->suspendForClassicMode();
        }
    }

    removeCenterTransitionPanel();

    if (bottomToolBar_) {
        bottomToolBar_->hide();
    }

    if (contextBarWidget_ && hasContextBarSnapshot_) {
        contextBarWidget_->setVisible(savedContextBarVisible_);
        hasContextBarSnapshot_ = false;
    }

    QMainWindow *mw = mainWindow();
    if (mw) {
        if (!savedMainWindowState_.isEmpty() &&
            static_cast<size_t>(savedMainWindowState_.size()) <= obs_inputswitcher::kMaxLayoutStateBytes) {
            if (!mw->restoreState(savedMainWindowState_)) {
                blog(LOG_WARNING, "[InputSwitcher] Failed to restore saved classic window state; using fallback docks");
            }
        }

        if (!savedDockVisibility_.empty()) {
            for (const auto &entry : savedDockVisibility_) {
                if (entry.first) {
                    entry.first->setVisible(entry.second);
                    if (entry.second) {
                        entry.first->raise();
                    }
                }
            }
        }

        // Fallback guarantee: if no standard dock became visible (e.g. startup in Auto InputSwitcher), force restore
        if (!hasAnyVisibleStandardDock(mw)) {
            restoreDefaultObsDocks(mw);
        }

        if (QDockWidget *swDock = findContainerDock(switcherWidget_.data())) {
            swDock->setVisible(false);
        }
        if (QDockWidget *mixerDock = findContainerDock(mixerWidget_.data())) {
            mixerDock->setVisible(false);
        }
        if (QDockWidget *plDock = findContainerDock(playlistWidget_.data())) {
            plDock->setVisible(false);
        }
        if (QDockWidget *vDock = findContainerDock(verticalWidget_.data())) {
            vDock->setVisible(false);
        }
    }

    if (hasSnapshot_) {
        if (obs_frontend_preview_program_mode_active() != savedStudioMode_) {
            obs_frontend_set_preview_program_mode(savedStudioMode_);
        }
    }

    blog(LOG_INFO, "[InputSwitcher] Restored Classic Mode");
}

void WorkspaceLayoutManager::restoreDefaultObsDocks(QMainWindow *mw)
{
    if (!mw) {
        return;
    }
    const QList<QDockWidget *> allDocks = mw->findChildren<QDockWidget *>();
    for (QDockWidget *dock : allDocks) {
        if (dock && isStandardObsDockName(dock->objectName())) {
            dock->setVisible(true);
            dock->raise();
        }
    }
}

void WorkspaceLayoutManager::savePreferences() const
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kAutoStartKey), autoStartSwitcher_);
    settings.setValue(QString::fromLatin1(kVerticalVisibleKey), verticalPanelVisible_);
    if (!savedMainWindowState_.isEmpty() &&
        static_cast<size_t>(savedMainWindowState_.size()) <= obs_inputswitcher::kMaxLayoutStateBytes) {
        settings.setValue(QString::fromLatin1(kSavedStateKey), savedMainWindowState_.toBase64());
        settings.setValue(QString::fromLatin1(kSavedStudioModeKey), savedStudioMode_);
    }
}

void WorkspaceLayoutManager::loadPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    autoStartSwitcher_ = settings.value(QString::fromLatin1(kAutoStartKey), false).toBool();
    verticalPanelVisible_ = settings.value(QString::fromLatin1(kVerticalVisibleKey), false).toBool();

    const QString encodedState = settings.value(QString::fromLatin1(kSavedStateKey)).toString();
    if (!encodedState.isEmpty()) {
        const QByteArray decoded =
            obs_inputswitcher::decodeBase64Bounded(encodedState, obs_inputswitcher::kMaxLayoutStateBytes);
        if (!decoded.isEmpty()) {
            savedMainWindowState_ = decoded;
            savedStudioMode_ = settings.value(QString::fromLatin1(kSavedStudioModeKey), false).toBool();
        } else {
            savedMainWindowState_.clear();
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid or oversized saved classic window state");
        }
    }
}
