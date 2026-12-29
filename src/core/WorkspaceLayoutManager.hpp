#pragma once

#include <QByteArray>
#include <QMargins>
#include <QObject>
#include <QPointer>
#include <QString>

#include <utility>
#include <vector>

class QAction;
class QBoxLayout;
class QDockWidget;
class QLabel;
class QLayout;
class QMainWindow;
class QSlider;
class QToolBar;
class QWidget;

class AudioBusManager;
class BottomControlBar;
class CenterTransitionPanel;
class DskEngine;
class HotkeyManager;
class InputManager;
class MultistreamDialog;
class MultistreamManager;
class PreviewSelectionBar;
class ShortcutsDialog;
class TriggerManager;
class TriggerManagerDialog;
class VerticalProgramManager;
class VideoOutputManager;
class VideoOutputsDialog;
class QEvent;

class WorkspaceLayoutManager : public QObject {
    Q_OBJECT

public:
    explicit WorkspaceLayoutManager(QObject *parent = nullptr);
    ~WorkspaceLayoutManager() override;

    void setDskEngine(DskEngine *dskEngine);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void setVideoOutputManager(VideoOutputManager *videoOutputManager);
    void setMultistreamManager(MultistreamManager *multistreamManager);
    void setTriggerManager(TriggerManager *triggerManager, InputManager *inputManager = nullptr);
    void setHotkeyManager(HotkeyManager *hotkeyManager);
    void setMixerWidget(QWidget *mixerWidget);
    void setPlaylistWidget(QWidget *playlistWidget);
    void setVerticalWidget(QWidget *verticalWidget, VerticalProgramManager *verticalManager);
    void initialize(QWidget *switcherWidget);
    void shutdown();

    bool isSwitcherMode() const { return switcherMode_; }
    bool isVerticalPanelVisible() const { return verticalPanelVisible_; }
    bool autoStartSwitcher() const { return autoStartSwitcher_; }
    BottomControlBar *bottomBar() const;

public slots:
    void setSwitcherMode(bool enabled);
    void toggleSwitcherMode();
    void setAutoStartSwitcher(bool enabled);
    void setVerticalPanelVisible(bool visible);
    void openTriggerManagerDialog(const QString &filterSceneName = QString());
    void openShortcutsDialog();
    void openLicenseDialog(const QString &featureHint = QString());

signals:
    void switcherModeChanged(bool enabled);
    void autoStartSwitcherChanged(bool enabled);
    void verticalPanelVisibilityChanged(bool visible);
    void addInputRequested();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    QMainWindow *mainWindow() const;
    QDockWidget *findContainerDock(QWidget *widget) const;
    QWidget *findObsContextBar(QMainWindow *mw) const;
    void enterSwitcherMode();
    void exitSwitcherMode();
    void installCenterTransitionPanel();
    void removeCenterTransitionPanel();
    void updateMonitorContextMenuFilters(bool install);
    bool isPreviewOrProgramDescendant(QObject *obj) const;
    void updateMonitorFramesGeometry();
    void applyMonitorTheme();
    void restoreDefaultObsDocks(QMainWindow *mw);
    bool hasAnyVisibleStandardDock(QMainWindow *mw) const;
    void savePreferences() const;
    void loadPreferences();
    void openVideoOutputsDialog();
    void openMultistreamDialog();
    void syncTriggerBarState();
    void syncShortcutsBarState();

    QPointer<QWidget> switcherWidget_;
    QPointer<QWidget> mixerWidget_;
    QPointer<QWidget> playlistWidget_;
    QPointer<QWidget> verticalWidget_;
    QPointer<VerticalProgramManager> verticalManager_;
    QPointer<DskEngine> dskEngine_;
    QPointer<AudioBusManager> audioBusManager_;
    QPointer<VideoOutputManager> videoOutputManager_;
    QPointer<VideoOutputsDialog> videoOutputsDialog_;
    QPointer<MultistreamManager> multistreamManager_;
    QPointer<MultistreamDialog> multistreamDialog_;
    QPointer<TriggerManager> triggerManager_;
    QPointer<InputManager> inputManager_;
    QPointer<TriggerManagerDialog> triggerManagerDialog_;
    QPointer<HotkeyManager> hotkeyManager_;
    QPointer<ShortcutsDialog> shortcutsDialog_;
    QPointer<QAction> toolsMenuAction_;
    QPointer<QAction> toolsLicenseAction_;
    QPointer<QToolBar> bottomToolBar_;
    QPointer<BottomControlBar> bottomBar_;
    QPointer<CenterTransitionPanel> centerPanel_;
    QPointer<PreviewSelectionBar> previewSelBar_;
    QPointer<QWidget> obsCenterColumn_;
    QPointer<QBoxLayout> previewProgramRowLayout_;
    QPointer<QWidget> contextBarWidget_;

    QPointer<QWidget> previewRootWidget_;
    QPointer<QWidget> previewPaneWidget_;
    QPointer<QLayout> previewPaneLayout_;
    QPointer<QLabel> previewTitleLabel_;
    QPointer<QWidget> previewFrame_;
    QMargins savedPreviewMargins_;
    QString savedPreviewLabelStyle_;
    bool hasSavedPreviewState_ = false;

    QPointer<QWidget> programPaneWidget_;
    QPointer<QLayout> programPaneLayout_;
    QPointer<QLabel> programTitleLabel_;
    QPointer<QWidget> programFrame_;
    QMargins savedProgramMargins_;
    QString savedProgramLabelStyle_;
    bool hasSavedProgramState_ = false;

    QByteArray savedMainWindowState_;
    std::vector<std::pair<QPointer<QDockWidget>, bool>> savedDockVisibility_;
    bool savedStudioMode_ = false;
    bool savedContextBarVisible_ = true;
    bool hasContextBarSnapshot_ = false;
    bool hasSnapshot_ = false;
    std::vector<QPointer<QWidget>> filteredMonitorWidgets_;

    bool switcherMode_ = false;
    bool autoStartSwitcher_ = false;
    bool verticalPanelVisible_ = false;
    bool initialized_ = false;
    bool shutDown_ = false;
};
