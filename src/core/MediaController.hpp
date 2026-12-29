#pragma once

#include <QObject>
#include <QString>

#include <atomic>
#include <cstdint>
#include <vector>

#include <obs.hpp>

class QTimer;

class MediaController : public QObject {
    Q_OBJECT

public:
    explicit MediaController(OBSWeakSource sceneWeakSource, QObject *parent = nullptr);
    ~MediaController() override;

    bool hasMedia() const;
    bool isPlaying() const;
    bool isLooping() const;
    int64_t durationMs() const { return durationMs_; }
    int64_t currentTimeMs() const { return currentTimeMs_; }

    bool hasAudio() const;
    bool isMuted() const;
    int volumePercent() const;

public slots:
    void refreshSources();
    void togglePlayPause();
    void restartMedia();
    void setLooping(bool looping);
    void seekMs(int64_t positionMs);
    void toggleMute();
    void setVolumePercent(int percent);

signals:
    void capabilitiesChanged();
    void mediaStateChanged(bool playing);
    void mediaLoopChanged(bool looping);
    void mediaProgressChanged(qint64 currentMs, qint64 durationMs);
    void audioStateChanged(bool hasAudio, bool muted, int volumePercent);

private slots:
    void pollMediaStatus();

private:
    static void onSceneChanged(void *data, calldata_t *cd);
    static void onMediaSignal(void *data, calldata_t *cd);
    static void onMediaUpdated(void *data, calldata_t *cd);
    static void onAudioMuteSignal(void *data, calldata_t *cd);
    static void onAudioVolumeSignal(void *data, calldata_t *cd);

    void connectSceneSignals();
    void disconnectSignals();
    void collectSceneSources(obs_scene_t *scene,
                             OBSWeakSource &foundMedia,
                             std::vector<OBSWeakSource> &foundAudio,
                             int depth = 0);
    void syncMediaSnapshot();
    void syncAudioSnapshot();
    void syncPollTimerState();
    void cueStoppedMediaAtStart(obs_source_t *mediaSource, bool forceStopFirst);

    OBSWeakSource sceneWeak_;
    OBSWeakSource mediaWeak_;
    std::vector<OBSWeakSource> audioWeaks_;

    std::vector<OBSSignal> sceneSignals_;
    std::vector<OBSSignal> mediaSignals_;
    std::vector<OBSSignal> audioSignals_;

    QTimer *pollTimer_ = nullptr;
    QString lastCuedFilePath_;
    int64_t durationMs_ = 0;
    int64_t currentTimeMs_ = 0;
    bool isPlaying_ = false;
    bool isLooping_ = false;
    bool isMuted_ = false;
    bool cuedStoppedFrame_ = false;
    int volumePercent_ = 100;

    std::atomic<bool> shutDown_{false};
    std::atomic<bool> refreshPending_{false};
    std::atomic<bool> pollPending_{false};
    std::atomic<bool> mediaSyncPending_{false};
    std::atomic<bool> audioSyncPending_{false};
};
