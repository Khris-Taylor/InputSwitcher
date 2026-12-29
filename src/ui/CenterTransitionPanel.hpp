#pragma once

#include <QElapsedTimer>
#include <QPointer>
#include <QWidget>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <obs.hpp>
#include <obs-frontend-api.h>

class AudioBusManager;
class AudioVuMeterWidget;
class DskEngine;
class QLabel;
class QPushButton;
class QScrollArea;
class QShowEvent;
class QSlider;
class QSpinBox;
class QTimer;
class QVBoxLayout;

class CenterTransitionPanel : public QWidget {
    Q_OBJECT

public:
    struct MergeItemTrack {
        size_t sceneItemIndex = 0;
        int64_t itemId = 0;
        obs_transform_info origInfo{};
        obs_sceneitem_crop origCrop{};
        int origOrderPos = -1;
        bool movedToTop = false;

        float startX = 0.0f;
        float startY = 0.0f;
        float startW = 0.0f;
        float startH = 0.0f;
        float startRot = 0.0f;
        obs_sceneitem_crop startCrop{};

        float targetX = 0.0f;
        float targetY = 0.0f;
        float targetW = 0.0f;
        float targetH = 0.0f;
        float targetRot = 0.0f;
        obs_sceneitem_crop targetCrop{};

        obs_bounds_type animateBoundsType = OBS_BOUNDS_SCALE_INNER;
        bool animateCropToBounds = false;
    };

    explicit CenterTransitionPanel(QWidget *parent = nullptr);
    ~CenterTransitionPanel() override;

    void setObsTbar(QSlider *obsTbar);
    void setDskEngine(DskEngine *dskEngine);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void shutdown();

    void executeTransitionCut();
    void executeTransitionFade(int customDurationMs = -1);
    void executeTransitionMerge();
    bool executeTransitionByName(const QString &transitionName, int customDurationMs = -1);
    bool isFtbActive() const { return ftbActive_; }
    int transitionDurationMs() const;
    void setTransitionDurationMs(int durationMs);
    void applyExternalTbarNormalized(float normalized01, bool bidirectional);
    float currentTbarNormalized() const;
    void setFtbActive(bool active);
    void toggleFtb();

signals:
    void ftbStateChanged(bool active);
    void transitionDurationChanged(int durationMs);
    void tbarNormalizedChanged(float normalized01);

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void changeEvent(QEvent *event) override;

public slots:
    void onCutClicked();
    void onTransClicked();
    void onMergeClicked();

private slots:
    void onDurationChanged(int durationMs);
    void onFtbToggled(bool checked);
    void onTbarMoved(int value);
    void onTbarReleased();
    void restoreSelectedTransition();
    void onMergeTick();
    void syncDskButtons();
    void onMasterMeterTick();

private:
    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);

    void setupUi();
    void applyStyle();
    void rebuildCustomTransitionButtons();
    void updateCustomTransitionHighlights();
    void showCustomTransitionConfigMenu(const QString &transitionName, const QPoint &globalPos);
    void showAddTransitionMenu(const QPoint &globalPos);
    void invokeAddObsTransition(const char *transitionTypeId);
    void invokeRemoveObsTransition(const QString &transitionName);
    void ensureSelectedTransitionActive(int durationMs);
    void ensureFadeTransitionActive(int durationMs);
    void releaseParkedTbar();
    void triggerInstantCut();
    void finishActiveMerge(bool commitCutOnMode2);
    bool ensureFtbInitialized();
    void releaseFtb();
    void syncTbarState();

    QPushButton *cutBtn_ = nullptr;
    QPushButton *transBtn_ = nullptr;
    QPushButton *mergeBtn_ = nullptr;
    QScrollArea *customTransitionsArea_ = nullptr;
    QWidget *customTransitionsContainer_ = nullptr;
    QVBoxLayout *customTransitionsLayout_ = nullptr;
    QPushButton *addTransitionBtn_ = nullptr;
    QSpinBox *durationSpin_ = nullptr;
    QPushButton *ftbBtn_ = nullptr;
    std::array<QPushButton *, 4> dskButtons_{};
    QSlider *tbarSlider_ = nullptr;
    QLabel *masterBadge_ = nullptr;
    AudioVuMeterWidget *masterVuMeter_ = nullptr;
    QTimer *masterMeterTimer_ = nullptr;
    QTimer *mergeTimer_ = nullptr;
    QElapsedTimer mergeElapsed_;

    QPointer<QSlider> obsTbar_;
    QPointer<DskEngine> dskEngine_;
    QPointer<AudioBusManager> audioBusManager_;

    QString selectedTransitionName_;
    bool restoreTransitionAfterCut_ = false;
    bool mergeActive_ = false;
    bool mergeMode2_ = false;
    int mergeDurationMs_ = 300;
    OBSWeakSource mergeSceneWeak_;
    std::vector<MergeItemTrack> mergeTracks_;
    bool draggingTbar_ = false;
    bool tbarParked_ = false;
    bool obsTbarStartAtMax_ = false;
    int lastTbarValue_ = 0;
    bool midiTbarActive_ = false;
    bool midiTbarInvertedDir_ = false;
    bool midiTbarDirInitialized_ = false;
    bool midiTbarWaitReturnZero_ = false;

    uint32_t ftbChannel_ = 0;
    OBSSource ftbTransition_;
    OBSSource ftbBlackSource_;
    bool ftbActive_ = false;

    bool callbackRegistered_ = false;
    bool shutDown_ = false;
    bool applyingTheme_ = false;
};
