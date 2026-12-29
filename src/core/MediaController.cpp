#include "core/MediaController.hpp"
#include "core/MediaProbe.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"

#include <QMetaObject>
#include <QPointer>
#include <QTimer>
#include <QtMath>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr int kPollIntervalMs = 200;

float volumePercentToLinear(int percent)
{
    const float clamped = static_cast<float>(std::clamp(percent, 0, 100)) / 100.0f;
    return clamped * clamped * clamped;
}

int linearToVolumePercent(float linear)
{
    const float clamped = std::clamp(linear, 0.0f, 1.0f);
    return std::clamp(qRound(std::cbrt(clamped) * 100.0f), 0, 100);
}

bool isFfmpegSource(obs_source_t *source)
{
    if (!source) {
        return false;
    }
    const char *id = obs_source_get_unversioned_id(source);
    return id && std::strcmp(id, "ffmpeg_source") == 0;
}

bool isMediaPlayingState(enum obs_media_state state)
{
    return state == OBS_MEDIA_STATE_PLAYING ||
           state == OBS_MEDIA_STATE_OPENING ||
           state == OBS_MEDIA_STATE_BUFFERING;
}

QString extractLocalFfmpegFilePath(obs_source_t *source)
{
    if (!isFfmpegSource(source)) {
        return {};
    }
    OBSDataAutoRelease settings = obs_source_get_settings(source);
    if (!settings) {
        return {};
    }
    const bool isLocal = !obs_data_has_user_value(settings, "is_local_file") ||
        obs_data_get_bool(settings, "is_local_file");
    if (!isLocal) {
        return {};
    }
    const char *raw = obs_data_get_string(settings, "local_file");
    return raw ? QString::fromUtf8(raw).trimmed() : QString();
}

} // namespace

MediaController::MediaController(OBSWeakSource sceneWeakSource, QObject *parent)
    : QObject(parent),
      sceneWeak_(std::move(sceneWeakSource))
{
    pollTimer_ = new QTimer(this);
    pollTimer_->setInterval(kPollIntervalMs);
    connect(pollTimer_, &QTimer::timeout, this, &MediaController::pollMediaStatus);

    connectSceneSignals();
    refreshSources();
}

MediaController::~MediaController()
{
    shutDown_.store(true, std::memory_order_release);
    if (pollTimer_) {
        pollTimer_->stop();
    }
    disconnectSignals();
}

bool MediaController::hasMedia() const
{
    return mediaWeak_ != nullptr;
}

bool MediaController::isPlaying() const
{
    return isPlaying_;
}

bool MediaController::isLooping() const
{
    return isLooping_;
}

bool MediaController::hasAudio() const
{
    return !audioWeaks_.empty();
}

bool MediaController::isMuted() const
{
    return isMuted_;
}

int MediaController::volumePercent() const
{
    return volumePercent_;
}

void MediaController::connectSceneSignals()
{
    sceneSignals_.clear();

    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(sceneWeak_);
    if (!sceneSource) {
        return;
    }

    signal_handler_t *sh = obs_source_get_signal_handler(sceneSource);
    if (!sh) {
        return;
    }

    sceneSignals_.emplace_back(sh, "item_add", &MediaController::onSceneChanged, this);
    sceneSignals_.emplace_back(sh, "item_remove", &MediaController::onSceneChanged, this);
    sceneSignals_.emplace_back(sh, "item_visible", &MediaController::onSceneChanged, this);
}

void MediaController::disconnectSignals()
{
    audioSignals_.clear();
    mediaSignals_.clear();
    sceneSignals_.clear();
}

void MediaController::collectSceneSources(obs_scene_t *scene,
                                            OBSWeakSource &foundMedia,
                                            std::vector<OBSWeakSource> &foundAudio,
                                            int depth)
{
    if (!scene || depth > 3) {
        return;
    }

    struct EnumContext {
        MediaController *self = nullptr;
        OBSWeakSource *media = nullptr;
        std::vector<OBSWeakSource> *audio = nullptr;
        int depth = 0;
    } ctx{this, &foundMedia, &foundAudio, depth};

    auto enumCallback = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        auto *c = static_cast<EnumContext *>(param);
        if (!item) {
            return true;
        }

        if (obs_sceneitem_is_group(item)) {
            obs_scene_t *nested = obs_sceneitem_group_get_scene(item);
            if (nested) {
                c->self->collectSceneSources(nested, *c->media, *c->audio, c->depth + 1);
            }
            return true;
        }

        obs_source_t *source = obs_sceneitem_get_source(item);
        if (!source) {
            return true;
        }

        if (obs_scene_t *nestedScene = obs_scene_from_source(source)) {
            if (obs_sceneitem_visible(item)) {
                c->self->collectSceneSources(nestedScene, *c->media, *c->audio, c->depth + 1);
            }
            return true;
        }

        const uint32_t flags = obs_source_get_output_flags(source);
        if ((flags & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0) {
            if (!(*c->media) || isFfmpegSource(source)) {
                *c->media = OBSGetWeakRef(source);
            }
        }
        if ((flags & OBS_SOURCE_AUDIO) != 0) {
            OBSWeakSource weak = OBSGetWeakRef(source);
            if (std::find(c->audio->begin(), c->audio->end(), weak) == c->audio->end()) {
                c->audio->push_back(std::move(weak));
            }
        }

        return true;
    };

    obs_scene_enum_items(scene, enumCallback, &ctx);
}

void MediaController::refreshSources()
{
    mediaSignals_.clear();
    audioSignals_.clear();

    OBSWeakSource foundMedia;
    std::vector<OBSWeakSource> foundAudio;

    OBSSourceAutoRelease sceneSource = OBSGetStrongRef(sceneWeak_);
    if (sceneSource) {
        obs_scene_t *scene = obs_scene_from_source(sceneSource);
        if (scene) {
            collectSceneSources(scene, foundMedia, foundAudio);
        } else {
            const uint32_t flags = obs_source_get_output_flags(sceneSource);
            if ((flags & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0) {
                foundMedia = sceneWeak_;
            }
            if ((flags & OBS_SOURCE_AUDIO) != 0) {
                foundAudio.push_back(sceneWeak_);
            }
        }
    }

    mediaWeak_ = std::move(foundMedia);
    audioWeaks_ = std::move(foundAudio);

    if (mediaWeak_) {
        OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
        if (mediaSource) {
            signal_handler_t *sh = obs_source_get_signal_handler(mediaSource);
            if (sh) {
                mediaSignals_.emplace_back(sh, "media_play", &MediaController::onMediaSignal, this);
                mediaSignals_.emplace_back(sh, "media_pause", &MediaController::onMediaSignal, this);
                mediaSignals_.emplace_back(sh, "media_restart", &MediaController::onMediaSignal, this);
                mediaSignals_.emplace_back(sh, "media_stopped", &MediaController::onMediaSignal, this);
                mediaSignals_.emplace_back(sh, "media_ended", &MediaController::onMediaSignal, this);
                mediaSignals_.emplace_back(sh, "update", &MediaController::onMediaUpdated, this);
            }
        }
    } else {
        if (pollTimer_) {
            pollTimer_->stop();
        }
        durationMs_ = 0;
        currentTimeMs_ = 0;
        isPlaying_ = false;
        isLooping_ = false;
    }

    for (const OBSWeakSource &audioWeak : audioWeaks_) {
        OBSSourceAutoRelease audioSource = OBSGetStrongRef(audioWeak);
        if (!audioSource) {
            continue;
        }
        signal_handler_t *sh = obs_source_get_signal_handler(audioSource);
        if (sh) {
            audioSignals_.emplace_back(sh, "mute", &MediaController::onAudioMuteSignal, this);
            audioSignals_.emplace_back(sh, "volume", &MediaController::onAudioVolumeSignal, this);
        }
    }

    emit capabilitiesChanged();
    syncMediaSnapshot();
    syncAudioSnapshot();
}

void MediaController::syncPollTimerState()
{
    if (!pollTimer_) {
        return;
    }
    const bool shouldPoll = (mediaWeak_ != nullptr) && isPlaying_;
    if (shouldPoll && !pollTimer_->isActive()) {
        pollTimer_->start();
    } else if (!shouldPoll && pollTimer_->isActive()) {
        pollTimer_->stop();
    }
}

void MediaController::cueStoppedMediaAtStart(obs_source_t *mediaSource, bool forceStopFirst)
{
    if (!mediaSource) {
        return;
    }
    if (forceStopFirst) {
        obs_source_media_stop(mediaSource);
    }
    const QString localFile = extractLocalFfmpegFilePath(mediaSource);
    if (!localFile.isEmpty() && obs_inputswitcher::isSafeRegularMediaFile(localFile)) {
        if (obs_inputswitcher::media::classifyFileMediaKind(localFile) ==
            obs_inputswitcher::media::FileMediaKind::Video) {
            obs_inputswitcher::media::cueFirstVideoFrame(mediaSource, localFile);
        } else {
            obs_source_output_video(mediaSource, nullptr);
        }
        lastCuedFilePath_ = localFile;
        cuedStoppedFrame_ = true;
    } else {
        lastCuedFilePath_.clear();
        cuedStoppedFrame_ = false;
    }
}

void MediaController::syncMediaSnapshot()
{
    OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
    if (!mediaSource) {
        isPlaying_ = false;
        isLooping_ = false;
        currentTimeMs_ = 0;
        durationMs_ = 0;
        lastCuedFilePath_.clear();
        cuedStoppedFrame_ = false;
        syncPollTimerState();
        emit mediaStateChanged(false);
        emit mediaLoopChanged(false);
        emit mediaProgressChanged(0, 0);
        return;
    }

    const enum obs_media_state state = obs_source_media_get_state(mediaSource);
    const bool playing = isMediaPlayingState(state);
    int64_t duration = std::max<int64_t>(0, obs_source_media_get_duration(mediaSource));
    int64_t current = std::clamp<int64_t>(obs_source_media_get_time(mediaSource), 0, duration > 0 ? duration : INT64_MAX);

    const QString localFile = extractLocalFfmpegFilePath(mediaSource.Get());
    if (playing || state == OBS_MEDIA_STATE_PAUSED) {
        cuedStoppedFrame_ = false;
    } else if (!localFile.isEmpty() && obs_inputswitcher::isSafeRegularMediaFile(localFile)) {
        if (duration <= 0) {
            duration = std::max<int64_t>(0, obs_inputswitcher::media::probeFileDurationMs(localFile));
            current = 0;
        }
        if (obs_inputswitcher::media::classifyFileMediaKind(localFile) ==
                obs_inputswitcher::media::FileMediaKind::Video &&
            (!cuedStoppedFrame_ || lastCuedFilePath_ != localFile || obs_source_get_width(mediaSource) == 0)) {
            cueStoppedMediaAtStart(mediaSource.Get(), false);
        }
    }

    OBSDataAutoRelease settings = obs_source_get_settings(mediaSource);
    const bool looping = settings ? obs_data_get_bool(settings, "looping") : false;

    isPlaying_ = playing;
    syncPollTimerState();
    emit mediaStateChanged(isPlaying_);

    isLooping_ = looping;
    emit mediaLoopChanged(isLooping_);

    currentTimeMs_ = current;
    durationMs_ = duration;
    emit mediaProgressChanged(currentTimeMs_, durationMs_);
}

void MediaController::syncAudioSnapshot()
{
    if (audioWeaks_.empty()) {
        isMuted_ = false;
        volumePercent_ = 100;
        emit audioStateChanged(false, false, 100);
        return;
    }

    bool allMuted = true;
    bool foundAny = false;
    float primaryVolume = 1.0f;
    bool gotPrimaryVolume = false;

    // Prefer media source as primary reference if it also outputs audio
    for (const OBSWeakSource &weak : audioWeaks_) {
        OBSSourceAutoRelease src = OBSGetStrongRef(weak);
        if (!src) {
            continue;
        }
        foundAny = true;
        if (!obs_source_muted(src)) {
            allMuted = false;
        }
        if (!gotPrimaryVolume || weak == mediaWeak_) {
            primaryVolume = obs_source_get_volume(src);
            gotPrimaryVolume = true;
        }
    }

    isMuted_ = foundAny && allMuted;
    volumePercent_ = linearToVolumePercent(primaryVolume);
    emit audioStateChanged(foundAny, isMuted_, volumePercent_);
}

void MediaController::pollMediaStatus()
{
    OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
    if (!mediaSource) {
        if (pollTimer_) {
            pollTimer_->stop();
        }
        return;
    }

    const enum obs_media_state state = obs_source_media_get_state(mediaSource);
    const bool playing = isMediaPlayingState(state);
    int64_t duration = std::max<int64_t>(0, obs_source_media_get_duration(mediaSource));
    int64_t current = std::max<int64_t>(0, obs_source_media_get_time(mediaSource));
    if (duration > 0) {
        current = std::min(current, duration);
    }

    const QString localFile = extractLocalFfmpegFilePath(mediaSource.Get());
    if (playing || state == OBS_MEDIA_STATE_PAUSED) {
        cuedStoppedFrame_ = false;
    } else if (!localFile.isEmpty() && obs_inputswitcher::isSafeRegularMediaFile(localFile)) {
        if (duration <= 0) {
            duration = std::max<int64_t>(0, obs_inputswitcher::media::probeFileDurationMs(localFile));
            current = 0;
        }
        if (obs_inputswitcher::media::classifyFileMediaKind(localFile) ==
                obs_inputswitcher::media::FileMediaKind::Video &&
            (!cuedStoppedFrame_ || lastCuedFilePath_ != localFile || obs_source_get_width(mediaSource) == 0)) {
            cueStoppedMediaAtStart(mediaSource.Get(), false);
        }
    }

    if (playing != isPlaying_) {
        isPlaying_ = playing;
        syncPollTimerState();
        emit mediaStateChanged(isPlaying_);
    } else {
        syncPollTimerState();
    }

    if (current != currentTimeMs_ || duration != durationMs_) {
        currentTimeMs_ = current;
        durationMs_ = duration;
        emit mediaProgressChanged(currentTimeMs_, durationMs_);
    }
}

void MediaController::togglePlayPause()
{
    OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
    if (!mediaSource) {
        return;
    }

    const enum obs_media_state state = obs_source_media_get_state(mediaSource);
    if (isMediaPlayingState(state)) {
        obs_source_media_play_pause(mediaSource, true);
    } else if (state == OBS_MEDIA_STATE_PAUSED) {
        cuedStoppedFrame_ = false;
        obs_source_media_play_pause(mediaSource, false);
    } else {
        cuedStoppedFrame_ = false;
        obs_source_media_restart(mediaSource);
    }

    pollMediaStatus();
}

void MediaController::restartMedia()
{
    OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
    if (!mediaSource) {
        return;
    }

    const enum obs_media_state state = obs_source_media_get_state(mediaSource);
    if (isMediaPlayingState(state)) {
        cuedStoppedFrame_ = false;
        obs_source_media_restart(mediaSource);
        pollMediaStatus();
        return;
    }

    if (isFfmpegSource(mediaSource.Get())) {
        cueStoppedMediaAtStart(mediaSource.Get(), true);
        const QString localFile = extractLocalFfmpegFilePath(mediaSource.Get());
        isPlaying_ = false;
        currentTimeMs_ = 0;
        durationMs_ = (!localFile.isEmpty())
            ? std::max<int64_t>(0, obs_inputswitcher::media::probeFileDurationMs(localFile))
            : 0;
        syncPollTimerState();
        emit mediaStateChanged(false);
        emit mediaProgressChanged(0, durationMs_);
        return;
    }

    if (state == OBS_MEDIA_STATE_PAUSED) {
        obs_source_media_set_time(mediaSource, 0);
        obs_source_media_play_pause(mediaSource, true);
    } else {
        obs_source_media_stop(mediaSource);
    }
    pollMediaStatus();
}

void MediaController::setLooping(bool looping)
{
    OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
    if (!mediaSource) {
        return;
    }

    OBSDataAutoRelease settings = obs_source_get_settings(mediaSource);
    if (!settings) {
        return;
    }

    const enum obs_media_state prevState = obs_source_media_get_state(mediaSource);
    const bool wasPlaying = isMediaPlayingState(prevState);
    const bool wasPaused = (prevState == OBS_MEDIA_STATE_PAUSED);
    const int64_t prevTime = std::max<int64_t>(0, obs_source_media_get_time(mediaSource));

    obs_data_set_bool(settings, "looping", looping);
    obs_source_update(mediaSource, settings);

    if (!wasPlaying) {
        if (wasPaused) {
            obs_source_media_play_pause(mediaSource, true);
            obs_source_media_set_time(mediaSource, prevTime);
        } else if (isFfmpegSource(mediaSource.Get())) {
            cueStoppedMediaAtStart(mediaSource.Get(), true);
        }
    }

    isLooping_ = looping;
    emit mediaLoopChanged(isLooping_);
    syncMediaSnapshot();
}

void MediaController::seekMs(int64_t positionMs)
{
    OBSSourceAutoRelease mediaSource = OBSGetStrongRef(mediaWeak_);
    if (!mediaSource) {
        return;
    }

    const enum obs_media_state state = obs_source_media_get_state(mediaSource);
    if (!isMediaPlayingState(state) && state != OBS_MEDIA_STATE_PAUSED) {
        return;
    }

    const int64_t duration = std::max<int64_t>(0, obs_source_media_get_duration(mediaSource));
    const int64_t clamped = duration > 0 ? std::clamp<int64_t>(positionMs, 0, duration) : std::max<int64_t>(0, positionMs);

    obs_source_media_set_time(mediaSource, clamped);
    currentTimeMs_ = clamped;
    durationMs_ = duration;
    emit mediaProgressChanged(currentTimeMs_, durationMs_);
}

void MediaController::toggleMute()
{
    if (audioWeaks_.empty()) {
        return;
    }

    const bool targetMuted = !isMuted_;
    for (const OBSWeakSource &weak : audioWeaks_) {
        OBSSourceAutoRelease src = OBSGetStrongRef(weak);
        if (src) {
            obs_source_set_muted(src, targetMuted);
        }
    }

    syncAudioSnapshot();
}

void MediaController::setVolumePercent(int percent)
{
    if (audioWeaks_.empty()) {
        return;
    }

    const int clamped = std::clamp(percent, 0, 100);
    const float linear = volumePercentToLinear(clamped);

    for (const OBSWeakSource &weak : audioWeaks_) {
        OBSSourceAutoRelease src = OBSGetStrongRef(weak);
        if (src) {
            obs_source_set_volume(src, linear);
        }
    }

    volumePercent_ = clamped;
    emit audioStateChanged(true, isMuted_, volumePercent_);
}

void MediaController::onSceneChanged(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("MediaController::onSceneChanged", [&]() {
        (void)cd;
        auto *self = static_cast<MediaController *>(data);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        if (self->refreshPending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        QPointer<MediaController> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->refreshPending_.store(false, std::memory_order_release);
                    guard->refreshSources();
                }
            },
            Qt::QueuedConnection);
    });
}

void MediaController::onMediaSignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("MediaController::onMediaSignal", [&]() {
        (void)cd;
        auto *self = static_cast<MediaController *>(data);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        if (self->pollPending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        QPointer<MediaController> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->pollPending_.store(false, std::memory_order_release);
                    guard->pollMediaStatus();
                }
            },
            Qt::QueuedConnection);
    });
}

void MediaController::onMediaUpdated(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("MediaController::onMediaUpdated", [&]() {
        (void)cd;
        auto *self = static_cast<MediaController *>(data);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        if (self->mediaSyncPending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        QPointer<MediaController> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->mediaSyncPending_.store(false, std::memory_order_release);
                    guard->syncMediaSnapshot();
                }
            },
            Qt::QueuedConnection);
    });
}

void MediaController::onAudioMuteSignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("MediaController::onAudioMuteSignal", [&]() {
        (void)cd;
        auto *self = static_cast<MediaController *>(data);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        if (self->audioSyncPending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        QPointer<MediaController> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->audioSyncPending_.store(false, std::memory_order_release);
                    guard->syncAudioSnapshot();
                }
            },
            Qt::QueuedConnection);
    });
}

void MediaController::onAudioVolumeSignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("MediaController::onAudioVolumeSignal", [&]() {
        (void)cd;
        auto *self = static_cast<MediaController *>(data);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        if (self->audioSyncPending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        QPointer<MediaController> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->audioSyncPending_.store(false, std::memory_order_release);
                    guard->syncAudioSnapshot();
                }
            },
            Qt::QueuedConnection);
    });
}
