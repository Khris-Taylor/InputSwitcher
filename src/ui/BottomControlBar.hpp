#pragma once

#include <QElapsedTimer>
#include <QPointer>
#include <QString>
#include <QWidget>
#include <memory>

#include <obs-frontend-api.h>

struct os_cpu_usage_info;

class GpuMonitor;
class MultistreamManager;
class QDialog;
class QEvent;
class QHideEvent;
class QLabel;
class QPoint;
class QPushButton;
class QShowEvent;
class QTimer;

class BottomControlBar : public QWidget {
    Q_OBJECT

public:
    explicit BottomControlBar(QWidget *parent = nullptr);
    ~BottomControlBar() override;

    void shutdown();
    void setAutoStartChecked(bool checked);
    void setMultistreamManager(MultistreamManager *manager);
    void setMultistreamActiveCount(int count);
    void setVideoOutputsActiveCount(int count);
    void setVerticalActive(bool visible);
    void setVerticalRecordingActive(bool active);
    void setVirtualCamActive(bool active);
    void setTriggersState(int activeCount, int exhaustedCount, bool globalEnabled);
    void setShortcutsState(int activeCount, bool globalEnabled);
    void syncLicenseState();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void changeEvent(QEvent *event) override;

signals:
    void exitSwitcherModeRequested();
    void autoStartToggled(bool checked);
    void addInputRequested();
    void multistreamRequested();
    void videoOutputsRequested();
    void verticalToggleRequested(bool visible);
    void virtualCamToggleRequested(bool checked);
    void triggersRequested();
    void shortcutsRequested();
    void licenseRequested();

private slots:
    void syncAllStates();
    void updateStats();
    void showStreamContextMenu(const QPoint &pos);
    void showRecordContextMenu(const QPoint &pos);
    void showReplayContextMenu(const QPoint &pos);
    void showObsQuickMenu();
    void openStatsDialog();
    void onRecordToggled(bool checked);
    void onRecordPauseClicked();
    void onVirtualCamToggled(bool checked);
    void onReplayClicked();
    void onSettingsClicked();
    void openRecordingSettings();

private:
    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);

    void setupUi();
    void applyBarStyle();
    void attachObsStatusBarGpuWidget();
    void detachObsStatusBarGpuWidget();
    void applyObsStatusGpuStyle();
    void syncOutputStates();
    void updateStreamButtonVisual();
    void showRecordingRequirementInfo(const QString &message);
    static QString formatElapsed(qint64 seconds);

    QPushButton *classicModeBtn_ = nullptr;
    QPushButton *autoStartBtn_ = nullptr;
    QPushButton *addInputBtn_ = nullptr;

    QPushButton *streamBtn_ = nullptr;
    QPushButton *recordBtn_ = nullptr;
    QPushButton *pauseRecBtn_ = nullptr;
    QPushButton *virtualCamBtn_ = nullptr;
    QPushButton *videoOutputsBtn_ = nullptr;
    QPushButton *verticalBtn_ = nullptr;
    QPushButton *triggersBtn_ = nullptr;
    QPushButton *shortcutsBtn_ = nullptr;
    QPushButton *replayBtn_ = nullptr;
    QPushButton *licenseBtn_ = nullptr;
    QPushButton *settingsBtn_ = nullptr;
    QPointer<QDialog> statsDialog_;
    QLabel *statsGpuNameLbl_ = nullptr;
    QLabel *statsFpsVal_ = nullptr;
    QLabel *statsFrameTimeVal_ = nullptr;
    QLabel *statsCpuVal_ = nullptr;
    QLabel *statsGpuVal_ = nullptr;
    QLabel *statsGpuEncLbl_ = nullptr;
    QLabel *statsGpuEncVal_ = nullptr;
    QLabel *statsGpuVramLbl_ = nullptr;
    QLabel *statsGpuVramVal_ = nullptr;
    QLabel *statsMemVal_ = nullptr;
    QLabel *statsLagVal_ = nullptr;
    QLabel *statsSkipVal_ = nullptr;
    QLabel *statsDropVal_ = nullptr;
    struct os_cpu_usage_info *cpuUsageInfo_ = nullptr;
    std::unique_ptr<GpuMonitor> gpuMonitor_;

    QTimer *statsTimer_ = nullptr;
    QPointer<MultistreamManager> multistreamManager_;
    int multistreamActiveCount_ = 0;
    QElapsedTimer streamElapsed_;
    QElapsedTimer recordElapsed_;
    qint64 recordAccumulatedMs_ = 0;
    bool recordPausedState_ = false;
    bool streamTimerRunning_ = false;
    bool recordTimerRunning_ = false;

    bool callbackRegistered_ = false;
    bool shutDown_ = false;
    bool applyingTheme_ = false;
    bool managedVirtualCam_ = false;
    QPointer<QPushButton> obsStatusGpuBtn_;
    QString lastObsStatusGpuAlertState_;
};
