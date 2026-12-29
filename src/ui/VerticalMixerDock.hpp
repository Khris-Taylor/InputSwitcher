#pragma once

#include "core/AudioBusManager.hpp"

#include <QFrame>
#include <QPointer>
#include <QWidget>

#include <array>
#include <vector>

#include <obs.hpp>

class AudioRoutingDialog;
class AudioVuMeterWidget;
class FloatingDockController;
class InputManager;
class QEvent;
class QGridLayout;
class QHBoxLayout;
class QHideEvent;
class QLabel;
class QMouseEvent;
class QPushButton;
class QResizeEvent;
class QScrollArea;
class QSlider;
class QSplitter;
class QTimer;

class ChannelStripWidget : public QFrame {
    Q_OBJECT

public:
    explicit ChannelStripWidget(const AudioChannelInfo &info,
                                AudioBusManager *busManager,
                                QWidget *parent = nullptr);
    ~ChannelStripWidget() override;

    const QString &channelId() const { return info_.id; }
    const QString &tagColor() const { return tagColor_; }
    const OBSWeakSource &audioWeak() const { return info_.audioWeak; }
    const AudioChannelInfo &channelInfo() const { return info_; }
    void syncFromManager(const AudioChannelInfo &info);
    void setTagColor(const QString &hexColor);
    void setCollapsed(bool collapsed);
    bool isCollapsed() const { return collapsed_; }

signals:
    void dragStarted(ChannelStripWidget *strip);
    void dragMoved(ChannelStripWidget *strip, const QPoint &globalPos);
    void dragFinished(ChannelStripWidget *strip, const QPoint &globalPos);

protected:
    void changeEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private slots:
    void onExternalVolumeChanged(float linearVol);
    void onMuteSignalFromObs(bool muted);
    void refreshFilterButtonState();

private:
    static void onObsVolumeChanged(void *param, calldata_t *cd);
    static void onObsMuteChanged(void *param, calldata_t *cd);
    static void onObsFiltersChanged(void *param, calldata_t *cd);

    void setupUi();
    void applyTheme();
    void applyLinearVolumeToSlider(float linearVol);
    void updateVolumeLabel(float linearVol);
    void openGearContextMenu();

    AudioChannelInfo info_;
    AudioBusManager *busManager_ = nullptr;
    bool updatingFromObs_ = false;
    bool collapsed_ = false;
    bool collapsedInitialized_ = false;
    bool applyingTheme_ = false;
    bool tagColorInitialized_ = false;
    bool leftPressed_ = false;
    bool dragging_ = false;
    QPoint dragStartGlobalPos_;
    int lastPeakTier_ = -1;
    QString tagColor_;

    OBSSignal volumeSignal_;
    OBSSignal muteSignal_;
    OBSSignal filterAddSignal_;
    OBSSignal filterRemoveSignal_;

    QFrame *tagAccentBar_ = nullptr;
    QGridLayout *headerGrid_ = nullptr;
    QLabel *nameLabel_ = nullptr;
    QPushButton *collapseBtn_ = nullptr;
    QWidget *busRowWidget_ = nullptr;
    QLabel *busSummaryLabel_ = nullptr;
    QLabel *peakDbLabel_ = nullptr;
    QLabel *dbLabel_ = nullptr;
    std::array<QPushButton *, AudioBusManager::kBusCount> busButtons_{};
    QSlider *faderSlider_ = nullptr;
    AudioVuMeterWidget *vuMeter_ = nullptr;
    QWidget *muteRowWidget_ = nullptr;
    QPushButton *muteBtn_ = nullptr;
    QPushButton *filtersBtn_ = nullptr;
    QWidget *bottomRowWidget_ = nullptr;
    QPushButton *afvBtn_ = nullptr;
    QPushButton *soloBtn_ = nullptr;
    QPushButton *monitorBtn_ = nullptr;
};

class BusMasterStripWidget : public QFrame {
    Q_OBJECT

public:
    explicit BusMasterStripWidget(int busIdx,
                                  AudioBusManager *busManager,
                                  QWidget *parent = nullptr);
    ~BusMasterStripWidget() override = default;

    void tickMeter(float peakL, float peakR);
    void syncFromState(const AudioBusState &state);
    void setCollapsed(bool collapsed);
    bool isCollapsed() const { return collapsed_; }

protected:
    void changeEvent(QEvent *event) override;

private:
    void applyTheme();
    void updateDbLabel(float deflection);
    void openGearContextMenu();

    int busIdx_ = 0;
    AudioBusManager *busManager_ = nullptr;
    bool syncingUi_ = false;
    bool collapsed_ = false;
    bool collapsedInitialized_ = false;
    bool applyingTheme_ = false;
    int lastPeakTier_ = -1;

    QPushButton *collapseBtn_ = nullptr;
    QLabel *titleLabel_ = nullptr;
    QLabel *trackLabel_ = nullptr;
    QWidget *routeWidget_ = nullptr;
    QPushButton *routeMasterBtn_ = nullptr;
    QSlider *faderSlider_ = nullptr;
    AudioVuMeterWidget *vuMeter_ = nullptr;
    QLabel *peakDbLabel_ = nullptr;
    QLabel *dbLabel_ = nullptr;
    QPushButton *muteBtn_ = nullptr;
    QPushButton *filtersBtn_ = nullptr;
    QWidget *bottomRowWidget_ = nullptr;
    QPushButton *soloBtn_ = nullptr;
    QPushButton *monitorBtn_ = nullptr;
};

class VerticalMixerDock : public QWidget {
    Q_OBJECT

public:
    explicit VerticalMixerDock(AudioBusManager *busManager, QWidget *parent = nullptr);
    ~VerticalMixerDock() override;

    void setInputManager(InputManager *inputManager);
    void ensureDockFeatures();
    bool isDetached() const;
    void setDetached(bool detached);
    FloatingDockController *dockController() const { return dockController_; }
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;

private slots:
    void rebuildChannels();
    void onChannelStateChanged(const QString &channelId);
    void onBusStatesChanged();
    void onSoloStateChanged(bool anySolo);
    void onBusMeterTick();
    void refreshChannelTagColors();
    void openAudioRoutingDialog();
    void onSplitterMoved(int pos, int index);

private:
    QString resolveChannelTagColor(const AudioChannelInfo &info) const;
    void setupUi();
    void applyTheme();
    void updateResponsiveLayout();
    void applySplitterSizes();
    void loadSplitterPreferences();
    void saveSplitterPreferences() const;
    void relayoutChannels(bool force);
    void relayoutBuses(bool force);
    void updateDropTarget(ChannelStripWidget *draggedStrip, const QPoint &globalPos, bool commitMove);
    void updateFloatButtonState();
    void updateOutputsButtonTooltip();

    AudioBusManager *busManager_ = nullptr;
    QPointer<InputManager> inputManager_;
    FloatingDockController *dockController_ = nullptr;
    QPointer<AudioRoutingDialog> routingDialog_;

    QWidget *headerWidget_ = nullptr;
    QLabel *headerTitle_ = nullptr;
    QPushButton *outputsBtn_ = nullptr;
    QPushButton *clearSoloBtn_ = nullptr;
    QPushButton *moveDockBtn_ = nullptr;
    QPushButton *floatToggleBtn_ = nullptr;
    QSplitter *bodySplitter_ = nullptr;
    QScrollArea *channelsScroll_ = nullptr;
    QWidget *channelsContainer_ = nullptr;
    QFrame *dropIndicator_ = nullptr;
    QLabel *emptyLabel_ = nullptr;
    QScrollArea *busesScroll_ = nullptr;
    QWidget *busesContainer_ = nullptr;

    std::vector<ChannelStripWidget *> channelStrips_;
    std::array<BusMasterStripWidget *, AudioBusManager::kBusCount> busStrips_{};
    QTimer *busMeterTimer_ = nullptr;
    QTimer *splitterSaveTimer_ = nullptr;
    QSize lastChannelsViewportSize_;
    QSize lastBusesViewportSize_;
    int userOutputsWidth_ = 0;
    bool hasUserOutputsWidth_ = false;
    bool applyingSplitterSizes_ = false;
    bool applyingTheme_ = false;
};
