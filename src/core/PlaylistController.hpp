#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QString>
#include <QStringList>

#include <obs.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

class QTimer;

enum class PlaylistMediaType {
    Video = 0,
    Audio = 1,
    Image = 2,
};

enum class PlaylistTransitionMode {
    Cut = 0,
    Fade = 1,
};

struct PlaylistItem {
    QString id;
    QString filePath;
    QString displayName;
    PlaylistMediaType mediaType = PlaylistMediaType::Video;
    bool enabled = true;
    int imageDurationSec = 5;
    qint64 mediaDurationMs = 0;
};

struct PlaylistSnapshot {
    bool isPlaylist = false;
    QString sceneName;
    std::vector<PlaylistItem> items;
    int currentIndex = -1;
    bool playing = false;
    bool paused = false;
    bool autoplayOnProgram = true;
    bool autoAdvance = true;
    bool loopPlaylist = true;
    bool stopOnLeaveProgram = false;
    bool restartOnLeaveProgram = false;
    PlaylistTransitionMode transitionMode = PlaylistTransitionMode::Cut;
    int transitionDurationMs = 500;
    qint64 currentMs = 0;
    qint64 durationMs = 0;
};

struct SerializedPlaylistData {
    QString sceneName;
    std::vector<PlaylistItem> items;
    int currentIndex = -1;
    bool autoplayOnProgram = true;
    bool autoAdvance = true;
    bool loopPlaylist = true;
    bool stopOnLeaveProgram = false;
    bool restartOnLeaveProgram = false;
    PlaylistTransitionMode transitionMode = PlaylistTransitionMode::Cut;
    int transitionDurationMs = 500;
};

class PlaylistController : public QObject {
    Q_OBJECT

public:
    explicit PlaylistController(QObject *parent = nullptr);
    ~PlaylistController() override;

    static PlaylistMediaType classifyFileMediaType(const QString &filePath);
    static qint64 probeMediaFileDurationMs(const QString &filePath);

    bool isPlaylistScene(const QString &sceneName) const;
    bool isPlaylistScene(const OBSWeakSource &sceneWeak) const;
    bool canCreateNewPlaylist() const;
    bool isPlaylistLockedByLicense(const QString &sceneName) const;
    bool isPlaylistLockedByLicense(const OBSWeakSource &sceneWeak) const;
    QStringList playlistSceneNames() const;
    OBSWeakSource playlistSceneWeak(const QString &sceneName) const;

    PlaylistSnapshot snapshot(const QString &sceneName) const;
    PlaylistSnapshot snapshot(const OBSWeakSource &sceneWeak) const;

    void registerPlaylistScene(const QString &sceneName, obs_scene_t *scene);
    bool duplicatePlaylist(const QString &sourceSceneName,
                           const QString &targetSceneName,
                           obs_scene_t *targetScene);
    void removePlaylist(const QString &sceneName);
    void onSceneRenamed(const QString &oldName, const QString &newName);
    void clearAll();
    void onProgramSceneChanged(const OBSWeakSource &programSceneWeak);
    void rebindAllScenes();

    void addFiles(const OBSWeakSource &sceneWeak, const QStringList &filePaths);
    void setItemEnabled(const OBSWeakSource &sceneWeak, int index, bool enabled);
    void setItemImageDuration(const OBSWeakSource &sceneWeak, int index, int durationSec);
    void moveItem(const OBSWeakSource &sceneWeak, int fromIndex, int toIndex);
    void removeItemAt(const OBSWeakSource &sceneWeak, int index);
    void clearItems(const OBSWeakSource &sceneWeak);
    void setAutoplayOnProgram(const OBSWeakSource &sceneWeak, bool enabled);
    void setAutoAdvance(const OBSWeakSource &sceneWeak, bool enabled);
    void setLoopPlaylist(const OBSWeakSource &sceneWeak, bool enabled);
    void setStopOnLeaveProgram(const OBSWeakSource &sceneWeak, bool enabled);
    void setRestartOnLeaveProgram(const OBSWeakSource &sceneWeak, bool enabled);
    void setTransitionMode(const OBSWeakSource &sceneWeak, PlaylistTransitionMode mode);
    void setTransitionDurationMs(const OBSWeakSource &sceneWeak, int durationMs);
    void requestPauseAutoAdvanceAfterItemEnd(const QString &sceneName);

public slots:
    void play(const OBSWeakSource &sceneWeak);
    void pause(const OBSWeakSource &sceneWeak);
    void stop(const OBSWeakSource &sceneWeak);
    void togglePlayPause(const OBSWeakSource &sceneWeak);
    void restartCurrentItem(const OBSWeakSource &sceneWeak);
    void nextItem(const OBSWeakSource &sceneWeak);
    void previousItem(const OBSWeakSource &sceneWeak);
    void playItemAt(const OBSWeakSource &sceneWeak, int index);
    void selectItemAt(const OBSWeakSource &sceneWeak, int index, bool enableIfDisabled = false);
    void seekMs(const OBSWeakSource &sceneWeak, qint64 positionMs);

    static std::vector<SerializedPlaylistData> parseFromObsData(obs_data_t *rootObj);
    void saveToObsData(obs_data_t *rootObj) const;
    void applyLoadedPlaylists(const std::vector<SerializedPlaylistData> &loaded);

signals:
    void playlistChanged(const QString &sceneName);
    void playbackProgressChanged(const QString &sceneName, qint64 currentMs, qint64 durationMs, bool playing);
    void playlistItemEnded(const QString &sceneName,
                           int itemIndex,
                           const QString &itemId,
                           const QString &itemDisplayName);
    void playlistCompleted(const QString &sceneName);

private slots:
    void onTick();

private:
    struct MediaSignalContext {
        PlaylistController *controller = nullptr;
        uint64_t instanceId = 0;
        int slot = 0;
        std::atomic<uint64_t> generation{0};
    };

    struct PlaylistInstance {
        uint64_t instanceId = 0;
        QString sceneName;
        OBSWeakSource sceneWeak;
        OBSWeakSource ffmpegWeak;
        OBSWeakSource imageWeak;
        OBSWeakSource ffmpegBWeak;
        OBSWeakSource imageBWeak;
        int64_t ffmpegItemId = -1;
        int64_t imageItemId = -1;
        int64_t ffmpegBItemId = -1;
        int64_t imageBItemId = -1;
        int activeSlot = 0;

        std::vector<PlaylistItem> items;
        int currentIndex = -1;
        bool playing = false;
        bool paused = false;
        bool autoplayOnProgram = true;
        bool autoAdvance = true;
        bool loopPlaylist = true;
        bool stopOnLeaveProgram = false;
        bool restartOnLeaveProgram = false;
        PlaylistTransitionMode transitionMode = PlaylistTransitionMode::Cut;
        int transitionDurationMs = 500;

        std::array<OBSSource, 3> fadeTransitions;
        bool crossfadeActive = false;
        int crossfadeOutgoingSlot = -1;
        int crossfadeDurationMs = 500;
        QElapsedTimer crossfadeElapsed;

        qint64 currentMs = 0;
        qint64 durationMs = 0;

        uint64_t generation = 0;
        bool startedConfirm = false;
        bool suppressNextAutoAdvance = false;
        QElapsedTimer imageElapsedTimer;
        qint64 imagePausedAccumMs = 0;

        std::unique_ptr<MediaSignalContext> signalCtx;
        std::unique_ptr<MediaSignalContext> signalCtxB;
        std::vector<OBSSignal> mediaSignals;
        std::vector<OBSSignal> mediaSignalsB;
    };

    static void onMediaPlaySignal(void *data, calldata_t *cd);
    static void onMediaStartedSignal(void *data, calldata_t *cd);
    static void onMediaPauseSignal(void *data, calldata_t *cd);
    static void onMediaStoppedSignal(void *data, calldata_t *cd);
    static void onMediaEndedSignal(void *data, calldata_t *cd);

    static QString resolveSceneName(const OBSWeakSource &sceneWeak);
    static QString makeUniqueSourceName(const QString &baseName);
    static bool isLikelyOrphanPlaylistScene(obs_scene_t *scene);

    PlaylistInstance *findInstanceBySceneName(const QString &sceneName);
    const PlaylistInstance *findInstanceBySceneName(const QString &sceneName) const;
    PlaylistInstance *findInstanceByWeak(const OBSWeakSource &sceneWeak);
    const PlaylistInstance *findInstanceByWeak(const OBSWeakSource &sceneWeak) const;
    PlaylistInstance *findInstanceById(uint64_t instanceId);

    void ensureSceneChildSources(PlaylistInstance &inst, obs_scene_t *scene);
    void attachFfmpegSignals(PlaylistInstance &inst, int slot, obs_source_t *ffmpegSrc);
    void detachSignals(PlaylistInstance &inst);
    void finishCrossfade(PlaylistInstance &inst, bool clearBothTransitions);
    void detachAllTransitions(PlaylistInstance &inst);
    void saveInstanceToSceneSettings(const PlaylistInstance &inst) const;
    bool loadInstanceFromSceneSettings(obs_source_t *sceneSource, SerializedPlaylistData &outData) const;

    int findNextEnabledIndex(const PlaylistInstance &inst, int fromIndex, bool wrapAround) const;
    int findPrevEnabledIndex(const PlaylistInstance &inst, int fromIndex, bool wrapAround) const;
    int firstEnabledIndex(const PlaylistInstance &inst) const;

    bool loadAndStartItem(PlaylistInstance &inst, int index, int remainingHops);
    void cueCurrentItemAtStart(PlaylistInstance &inst);
    void clearActiveMediaSources(PlaylistInstance &inst);
    void handleItemFinished(PlaylistInstance &inst);
    void syncTickTimerState();

    std::map<QString, std::unique_ptr<PlaylistInstance>> playlists_;
    QTimer *tickTimer_ = nullptr;
    uint64_t nextInstanceId_ = 0;
    OBSWeakSource lastProgramWeak_;
    std::atomic<bool> shutDown_{false};
};
