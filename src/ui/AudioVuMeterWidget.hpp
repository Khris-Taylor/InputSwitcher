#pragma once

#include <QPixmap>
#include <QWidget>

#include <atomic>
#include <memory>
#include <vector>

#include <obs.hpp>

class QEvent;
class QHideEvent;
class QResizeEvent;
class QShowEvent;

class AudioVuMeterWidget : public QWidget {
    Q_OBJECT

public:
    explicit AudioVuMeterWidget(OBSWeakSource sceneOrAudioWeakSource, QWidget *parent = nullptr);
    explicit AudioVuMeterWidget(QWidget *parent = nullptr);
    ~AudioVuMeterWidget() override;

    void setMuted(bool muted);
    void setHasAudio(bool hasAudio);
    void setSource(OBSWeakSource sceneOrAudioWeakSource);
    void setAuxiliarySource(OBSWeakSource auxWeak);
    void refreshSources();

    // External mode (e.g., peaks coming from obs_add_raw_audio_callback for Buses M..D)
    void setExternalMode(bool external);
    void setExternalLevels(float normalizedLeft, float normalizedRight);
    void setShowScale(bool showScale);
    void setPreFaderMode(bool preFader);
    bool isPreFaderMode() const { return preFaderMode_; }

    float displayPeakNormalized() const { return std::max(displayLeft_, displayRight_); }
    float currentPeakDb() const;

    // Invoked by shared 20Hz UI clock for active, visible non-external meters
    void tickFromSharedClock();
    static void shutdownSharedClock();

signals:
    void peakDbChanged(float peakDb);

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    struct MeterBinding {
        obs_volmeter_t *volmeter = nullptr;
        std::atomic<float> peakLeft{0.0f};
        std::atomic<float> peakRight{0.0f};
        std::atomic<float> rawPeakDb{-100.0f};
        std::atomic<bool> preFader{false};
    };

    static void onVolmeterUpdated(void *param,
                                  const float magnitude[MAX_AUDIO_CHANNELS],
                                  const float peak[MAX_AUDIO_CHANNELS],
                                  const float inputPeak[MAX_AUDIO_CHANNELS]);

    void clearMeters();
    void updateSharedClockRegistration();
    bool applyBallistics(float targetL, float targetR);
    void ensureScaleCache(int width, int height);
    void invalidateScaleCache();

    OBSWeakSource sceneWeak_;
    OBSWeakSource auxSourceWeak_;
    std::vector<std::unique_ptr<MeterBinding>> meters_;

    bool externalMode_ = false;
    bool showScale_ = false;
    bool preFaderMode_ = false;
    bool registeredWithClock_ = false;

    bool hasAudio_ = false;
    bool muted_ = false;
    float displayLeft_ = 0.0f;
    float displayRight_ = 0.0f;
    float holdLeft_ = 0.0f;
    float holdRight_ = 0.0f;
    float rawHoldPeakDb_ = -100.0f;
    int rawHoldTicks_ = 0;
    float lastEmittedPeakDb_ = -100.0f;
    int holdTicksLeft_ = 0;
    int holdTicksRight_ = 0;

    QPixmap scaleCache_;
    QSize scaleCacheLogicalSize_;
    qreal scaleCacheDpr_ = 0.0;
};
