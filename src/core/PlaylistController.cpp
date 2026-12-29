#include "core/PlaylistController.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/MediaProbe.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"

#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QTimer>
#include <QUuid>

#include <obs-frontend-api.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr int kTickIntervalMs = 150;
constexpr int kCrossfadeTickIntervalMs = 33;
constexpr int64_t kMaxMediaDurationMs = 365LL * 24LL * 3600LL * 1000LL;
constexpr const char *kChildVideoAudioSuffix = " [Fonte]";
constexpr const char *kChildImageSuffix = " [Imagem]";
constexpr const char *kChildVideoAudioBSuffix = " [Fonte B]";
constexpr const char *kChildImageBSuffix = " [Imagem B]";
constexpr const char *kXfadeFilterName = "__ips_pl_xfade";

bool checkPlaylistEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
        }
    }

    if (!proof.rawLicenseKey.isEmpty()) {
        QString cleaned;
        cleaned.reserve(proof.rawLicenseKey.size());
        for (const QChar ch : proof.rawLicenseKey) {
            if (!ch.isSpace()) {
                cleaned.append(ch);
            }
        }
        const QString prefix = QString::fromLatin1(lg::kLicensePrefix);
        const int dot = cleaned.indexOf(QLatin1Char('.'), prefix.size());
        if (cleaned.startsWith(prefix, Qt::CaseInsensitive) && dot > prefix.size() && dot < cleaned.size() - 1) {
            const QByteArray payload = lg::detail::base64UrlDecode(cleaned.mid(prefix.size(), dot - prefix.size()));
            const QByteArray sig = lg::detail::base64UrlDecode(cleaned.mid(dot + 1));
            if (!payload.isEmpty() && sig.size() == 64 &&
                crypto_ed25519_check(reinterpret_cast<const uint8_t *>(sig.constData()),
                                     pub.data(),
                                     reinterpret_cast<const uint8_t *>(payload.constData()),
                                     static_cast<size_t>(payload.size())) == 0) {
                const QJsonObject obj = QJsonDocument::fromJson(payload).object();
                const QString ed = obj.value(QStringLiteral("ed")).toString();
                const QString oid = obj.value(QStringLiteral("id")).toString().trimmed();
                if (obj.value(QStringLiteral("v")).toInt(0) == 1 && !oid.isEmpty() &&
                    !obj.value(QStringLiteral("name")).toString().trimmed().isEmpty() &&
                    !obj.value(QStringLiteral("email")).toString().trimmed().isEmpty() &&
                    !lg::detail::isOrderIdRevoked(oid)) {
                    if (ed == QLatin1String("PRO_PORTABLE")) {
                        return true;
                    }
                    if (ed == QLatin1String("PRO_SINGLE")) {
                        const QString keyMid = lg::detail::normalizeHexMachineId(obj.value(QStringLiteral("mid")).toString());
                        const QString curMid = lg::detail::normalizeHexMachineId(proof.machineIdHex);
                        if (keyMid.size() == 16) {
                            if (keyMid == curMid) {
                                return true;
                            }
                            for (const QString &cand : proof.machineIdCandidates) {
                                if (lg::detail::normalizeHexMachineId(cand) == keyMid) {
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (proof.trialClockTampered ||
        proof.trialFirstSeenUtc <= 0 || proof.evaluatedNowUtc <= 0 || proof.trialSealMac.size() != 32) {
        return false;
    }
    const QByteArray mac = lg::detail::computeTrialHmac(
        proof.trialFirstSeenUtc, proof.trialLastSeenUtc, proof.trialClockTampered, proof.machineIdHex, pub);
    if (!lg::detail::constantTimeEqual(proof.trialSealMac, mac)) {
        return false;
    }
    if (proof.trialLastSeenUtc > 0 &&
        (proof.evaluatedNowUtc + lg::kClockRollbackToleranceSec) < proof.trialLastSeenUtc) {
        return false;
    }
    return (proof.evaluatedNowUtc < proof.trialFirstSeenUtc + lg::kTrialDurationSec) ||
           proof.liveBroadcastGrace;
}
constexpr float kHalfPi = 1.5707963267948966f;

bool isSourceType(obs_source_t *source, const char *targetId)
{
    if (!source || !targetId) {
        return false;
    }
    const char *uid = obs_source_get_unversioned_id(source);
    return uid && std::strcmp(uid, targetId) == 0;
}

void fitSceneItemFullscreen(obs_sceneitem_t *item)
{
    if (!item) {
        return;
    }
    obs_video_info ovi = {};
    if (!obs_get_video_info(&ovi) || ovi.base_width == 0 || ovi.base_height == 0) {
        return;
    }
    const float w = static_cast<float>(ovi.base_width);
    const float h = static_cast<float>(ovi.base_height);
    struct vec2 centerPos = { w * 0.5f, h * 0.5f };
    struct vec2 bounds = { w, h };

    obs_sceneitem_set_alignment(item, OBS_ALIGN_CENTER);
    obs_sceneitem_set_pos(item, &centerPos);
    obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
    obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
    obs_sceneitem_set_bounds(item, &bounds);
}

void clearImageSourceFile(obs_source_t *imageSrc)
{
    if (!imageSrc) {
        return;
    }
    OBSDataAutoRelease imgSettings = obs_source_get_settings(imageSrc);
    if (imgSettings) {
        obs_data_set_string(imgSettings, "file", "");
        obs_data_set_bool(imgSettings, "unload", false);
        obs_source_update(imageSrc, imgSettings.Get());
    }
}

void clearFfmpegSourceMedia(obs_source_t *ffmpegSrc)
{
    if (!ffmpegSrc) {
        return;
    }
    obs_source_media_stop(ffmpegSrc);
    obs_source_output_video(ffmpegSrc, nullptr);
    OBSDataAutoRelease settings = obs_source_get_settings(ffmpegSrc);
    if (settings) {
        obs_data_set_string(settings, "local_file", "");
        obs_data_set_bool(settings, "clear_on_media_end", true);
        obs_data_set_bool(settings, "looping", false);
        obs_data_set_bool(settings, "restart_on_activate", false);
        obs_data_set_bool(settings, "close_when_inactive", false);
        obs_source_update(ffmpegSrc, settings.Get());
    }
}

float linearGainToXfadeDb(float gain)
{
    if (!std::isfinite(gain) || gain <= 1e-4f) {
        return -80.0f;
    }
    return std::clamp(20.0f * std::log10(gain), -80.0f, 0.0f);
}

void setPlaylistXfadeGainDb(obs_source_t *src, float db, bool removeIfUnity)
{
    if (!src) {
        return;
    }
    const float clampedDb = std::isfinite(db) ? std::clamp(db, -80.0f, 0.0f) : 0.0f;
    OBSSourceAutoRelease existing = obs_source_get_filter_by_name(src, kXfadeFilterName);
    if (!existing) {
        if (removeIfUnity && clampedDb >= -0.05f) {
            return;
        }
        OBSDataAutoRelease settings = obs_data_create();
        obs_data_set_double(settings, "db", static_cast<double>(clampedDb));
        OBSSourceAutoRelease created = obs_source_create_private("gain_filter", kXfadeFilterName, settings.Get());
        if (created) {
            obs_source_filter_add(src, created.Get());
        }
        return;
    }

    if (removeIfUnity && clampedDb >= -0.05f) {
        obs_source_filter_remove(src, existing.Get());
        return;
    }

    OBSDataAutoRelease settings = obs_source_get_settings(existing.Get());
    if (settings) {
        obs_data_set_double(settings, "db", static_cast<double>(clampedDb));
        obs_source_update(existing.Get(), settings.Get());
    }
}

void detachSceneItemTransitions(obs_sceneitem_t *item)
{
    if (!item) {
        return;
    }
    obs_sceneitem_set_transition(item, true, nullptr);
    obs_sceneitem_set_transition(item, false, nullptr);
}

obs_sceneitem_t *findSceneItemBySource(obs_scene_t *scene, obs_source_t *targetSrc)
{
    if (!scene || !targetSrc) {
        return nullptr;
    }
    struct SearchCtx {
        obs_source_t *target = nullptr;
        obs_sceneitem_t *found = nullptr;
    } ctx{ targetSrc, nullptr };

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("PlaylistController::findSceneItemBySource", true, [&]() {
            auto *c = static_cast<SearchCtx *>(param);
            if (item && obs_sceneitem_get_source(item) == c->target) {
                c->found = item;
                return false;
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, enumCb, &ctx);
    return ctx.found;
}

std::vector<OBSSource> collectPlaylistSceneCopies(obs_source_t *canonicalSceneSrc,
                                                  obs_source_t *ffA,
                                                  obs_source_t *imgA,
                                                  obs_source_t *ffB,
                                                  obs_source_t *imgB)
{
    std::vector<OBSSource> result;
    result.reserve(3);

    auto appendUnique = [&result](obs_source_t *candidateSrc, bool requireChildMatch,
                                  obs_source_t *c1, obs_source_t *c2, obs_source_t *c3, obs_source_t *c4) {
        if (!candidateSrc) {
            return;
        }
        for (const OBSSource &existing : result) {
            if (existing.Get() == candidateSrc) {
                return;
            }
        }
        obs_scene_t *sc = obs_scene_from_source(candidateSrc);
        if (!sc) {
            return;
        }
        if (requireChildMatch) {
            const bool hasAnyChild =
                (c1 && findSceneItemBySource(sc, c1)) ||
                (c2 && findSceneItemBySource(sc, c2)) ||
                (c3 && findSceneItemBySource(sc, c3)) ||
                (c4 && findSceneItemBySource(sc, c4));
            if (!hasAnyChild) {
                return;
            }
        }
        OBSSource ref(candidateSrc);
        if (ref) {
            result.push_back(std::move(ref));
        }
    };

    appendUnique(canonicalSceneSrc, false, nullptr, nullptr, nullptr, nullptr);

    OBSSourceAutoRelease out0 = obs_get_output_source(0);
    if (!out0) {
        return result;
    }

    if (obs_source_get_type(out0.Get()) == OBS_SOURCE_TYPE_TRANSITION) {
        OBSSourceAutoRelease activePgm = obs_transition_get_active_source(out0.Get());
        appendUnique(activePgm.Get(), true, ffA, imgA, ffB, imgB);
        OBSSourceAutoRelease srcA = obs_transition_get_source(out0.Get(), OBS_TRANSITION_SOURCE_A);
        appendUnique(srcA.Get(), true, ffA, imgA, ffB, imgB);
        OBSSourceAutoRelease srcB = obs_transition_get_source(out0.Get(), OBS_TRANSITION_SOURCE_B);
        appendUnique(srcB.Get(), true, ffA, imgA, ffB, imgB);
    } else {
        appendUnique(out0.Get(), true, ffA, imgA, ffB, imgB);
    }
    return result;
}

obs_source_t *ensureFadeTransitionForSlot(std::array<OBSSource, 3> &transitions, size_t copyIdx)
{
    if (copyIdx >= transitions.size()) {
        return nullptr;
    }
    if (!transitions[copyIdx]) {
        const QByteArray nameUtf8 = QStringLiteral("ips_pl_fade_%1").arg(copyIdx).toUtf8();
        OBSSourceAutoRelease raw = obs_source_create_private("fade_transition", nameUtf8.constData(), nullptr);
        transitions[copyIdx] = raw.Get();
    }
    return transitions[copyIdx].Get();
}

void writePlaylistFieldsToObsData(obs_data_t *plObj,
                                  int currentIndex,
                                  bool autoplayOnProgram,
                                  bool autoAdvance,
                                  bool loopPlaylist,
                                  bool stopOnLeaveProgram,
                                  bool restartOnLeaveProgram,
                                  PlaylistTransitionMode transitionMode,
                                  int transitionDurationMs,
                                  const std::vector<PlaylistItem> &items)
{
    if (!plObj) {
        return;
    }
    obs_data_set_bool(plObj, "autoplay_on_program", autoplayOnProgram);
    obs_data_set_bool(plObj, "auto_advance", autoAdvance);
    obs_data_set_bool(plObj, "loop_playlist", loopPlaylist);
    obs_data_set_bool(plObj, "stop_on_leave_program", stopOnLeaveProgram);
    obs_data_set_bool(plObj, "restart_on_leave_program", restartOnLeaveProgram);
    obs_data_set_string(plObj, "transition_mode",
                        transitionMode == PlaylistTransitionMode::Fade ? "fade" : "cut");
    obs_data_set_int(plObj, "transition_duration_ms", std::clamp(transitionDurationMs, 100, 5000));
    obs_data_set_int(plObj, "current_index", currentIndex);

    OBSDataArrayAutoRelease arr = obs_data_array_create();
    for (const PlaylistItem &item : items) {
        OBSDataAutoRelease itemData = obs_data_create();
        const QByteArray idUtf8 = item.id.toUtf8();
        const QByteArray pathUtf8 = item.filePath.toUtf8();
        const QByteArray nameUtf8 = item.displayName.toUtf8();
        obs_data_set_string(itemData, "id", idUtf8.constData());
        obs_data_set_string(itemData, "file_path", pathUtf8.constData());
        obs_data_set_string(itemData, "display_name", nameUtf8.constData());
        obs_data_set_int(itemData, "media_type", static_cast<long long>(item.mediaType));
        obs_data_set_bool(itemData, "enabled", item.enabled);
        obs_data_set_int(itemData, "image_duration_sec", item.imageDurationSec);
        obs_data_set_int(itemData, "media_duration_ms", item.mediaDurationMs);
        obs_data_array_push_back(arr, itemData);
    }
    obs_data_set_array(plObj, "items", arr);
}

SerializedPlaylistData readPlaylistFieldsFromObsData(const QString &sceneName, obs_data_t *plObj)
{
    SerializedPlaylistData data;
    data.sceneName = sceneName;
    if (!plObj) {
        return data;
    }

    data.autoplayOnProgram = obs_data_has_user_value(plObj, "autoplay_on_program")
        ? obs_data_get_bool(plObj, "autoplay_on_program")
        : true;
    data.autoAdvance = obs_data_has_user_value(plObj, "auto_advance")
        ? obs_data_get_bool(plObj, "auto_advance")
        : true;
    data.loopPlaylist = obs_data_has_user_value(plObj, "loop_playlist")
        ? obs_data_get_bool(plObj, "loop_playlist")
        : true;
    data.stopOnLeaveProgram = obs_data_has_user_value(plObj, "stop_on_leave_program")
        ? obs_data_get_bool(plObj, "stop_on_leave_program")
        : false;
    data.restartOnLeaveProgram = obs_data_has_user_value(plObj, "restart_on_leave_program")
        ? obs_data_get_bool(plObj, "restart_on_leave_program")
        : false;
    if (obs_data_has_user_value(plObj, "transition_mode")) {
        const char *rawMode = obs_data_get_string(plObj, "transition_mode");
        data.transitionMode = (rawMode && QString::fromUtf8(rawMode).compare(QLatin1String("fade"), Qt::CaseInsensitive) == 0)
            ? PlaylistTransitionMode::Fade
            : PlaylistTransitionMode::Cut;
    }
    data.transitionDurationMs = obs_data_has_user_value(plObj, "transition_duration_ms")
        ? obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(plObj, "transition_duration_ms"), 100, 5000)
        : 500;
    data.currentIndex = obs_data_has_user_value(plObj, "current_index")
        ? obs_inputswitcher::safeClampInt64ToInt(
              obs_data_get_int(plObj, "current_index"), -1, obs_inputswitcher::kMaxPlaylistItems)
        : -1;

    OBSDataArrayAutoRelease arr = obs_data_get_array(plObj, "items");
    if (arr) {
        const size_t rawCount = obs_data_array_count(arr);
        const size_t count = obs_inputswitcher::safeClampCount(
            rawCount, static_cast<size_t>(obs_inputswitcher::kMaxPlaylistItems));
        if (rawCount > count) {
            blog(LOG_WARNING,
                 "[InputSwitcher] Playlist '%s' item count (%zu) capped at %zu",
                 sceneName.toUtf8().constData(),
                 rawCount,
                 count);
        }
        data.items.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            OBSDataAutoRelease itemData = obs_data_array_item(arr, i);
            if (!itemData) {
                continue;
            }
            const char *rawPath = obs_data_get_string(itemData, "file_path");
            const QString path = rawPath ? QString::fromUtf8(rawPath).trimmed() : QString();
            if (path.isEmpty() || path.contains(QChar(0))) {
                continue;
            }
            const char *rawId = obs_data_get_string(itemData, "id");
            const char *rawDisp = obs_data_get_string(itemData, "display_name");
            const int64_t typeRaw = obs_data_get_int(itemData, "media_type");

            PlaylistItem item;
            item.id = (rawId && *rawId) ? obs_inputswitcher::sanitizeDisplayName(QString::fromUtf8(rawId), 64)
                                        : QUuid::createUuid().toString(QUuid::WithoutBraces);
            if (item.id.isEmpty()) {
                item.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            }
            item.filePath = path;
            const QString rawDisplayStr = (rawDisp && *rawDisp) ? QString::fromUtf8(rawDisp) : QFileInfo(path).fileName();
            item.displayName = obs_inputswitcher::sanitizeDisplayName(rawDisplayStr);
            if (item.displayName.isEmpty()) {
                item.displayName = obs_inputswitcher::sanitizeDisplayName(QFileInfo(path).fileName());
            }
            item.mediaType = obs_inputswitcher::isValidEnumValue(
                                 typeRaw, PlaylistMediaType::Video, PlaylistMediaType::Image)
                ? static_cast<PlaylistMediaType>(typeRaw)
                : PlaylistController::classifyFileMediaType(path);
            item.enabled = obs_data_has_user_value(itemData, "enabled")
                ? obs_data_get_bool(itemData, "enabled")
                : true;
            item.imageDurationSec = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_has_user_value(itemData, "image_duration_sec")
                    ? obs_data_get_int(itemData, "image_duration_sec")
                    : 5,
                1,
                3600);
            const int64_t rawDurMs = obs_data_has_user_value(itemData, "media_duration_ms")
                ? obs_data_get_int(itemData, "media_duration_ms")
                : 0;
            item.mediaDurationMs = std::clamp<qint64>(rawDurMs, 0, kMaxMediaDurationMs);
            if (item.mediaType != PlaylistMediaType::Image && item.mediaDurationMs <= 0) {
                item.mediaDurationMs = PlaylistController::probeMediaFileDurationMs(item.filePath);
            }
            data.items.push_back(std::move(item));
        }
    }
    return data;
}

} // namespace

PlaylistController::PlaylistController(QObject *parent)
    : QObject(parent)
{
    tickTimer_ = new QTimer(this);
    tickTimer_->setInterval(kTickIntervalMs);
    connect(tickTimer_, &QTimer::timeout, this, &PlaylistController::onTick);
}

PlaylistController::~PlaylistController()
{
    shutDown_.store(true, std::memory_order_release);
    if (tickTimer_) {
        tickTimer_->stop();
    }
    clearAll();
}

PlaylistMediaType PlaylistController::classifyFileMediaType(const QString &filePath)
{
    switch (obs_inputswitcher::media::classifyFileMediaKind(filePath)) {
    case obs_inputswitcher::media::FileMediaKind::Image:
        return PlaylistMediaType::Image;
    case obs_inputswitcher::media::FileMediaKind::Audio:
        return PlaylistMediaType::Audio;
    case obs_inputswitcher::media::FileMediaKind::Video:
    default:
        return PlaylistMediaType::Video;
    }
}

qint64 PlaylistController::probeMediaFileDurationMs(const QString &filePath)
{
    return obs_inputswitcher::media::probeFileDurationMs(filePath);
}

QString PlaylistController::resolveSceneName(const OBSWeakSource &sceneWeak)
{
    if (!sceneWeak) {
        return {};
    }
    OBSSourceAutoRelease src = OBSGetStrongRef(sceneWeak);
    if (!src) {
        return {};
    }
    const char *raw = obs_source_get_name(src.Get());
    return raw ? QString::fromUtf8(raw) : QString();
}

QString PlaylistController::makeUniqueSourceName(const QString &baseName)
{
    const QString sanitized = obs_inputswitcher::sanitizeDisplayName(baseName);
    const QString clean = sanitized.isEmpty() ? QStringLiteral("Playlist Media") : sanitized;
    auto exists = [](const QString &candidate) {
        const QByteArray utf8 = candidate.toUtf8();
        OBSSourceAutoRelease existing = obs_get_source_by_name(utf8.constData());
        return existing != nullptr;
    };

    if (!exists(clean)) {
        return clean;
    }
    for (int i = 2; i < 1000; ++i) {
        const QString cand = QStringLiteral("%1 (%2)").arg(clean).arg(i);
        if (!exists(cand)) {
            return cand;
        }
    }
    return QStringLiteral("%1 (%2)").arg(
        clean, QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));
}

PlaylistController::PlaylistInstance *PlaylistController::findInstanceBySceneName(const QString &sceneName)
{
    auto it = playlists_.find(sceneName);
    return (it != playlists_.end()) ? it->second.get() : nullptr;
}

const PlaylistController::PlaylistInstance *PlaylistController::findInstanceBySceneName(const QString &sceneName) const
{
    auto it = playlists_.find(sceneName);
    return (it != playlists_.cend()) ? it->second.get() : nullptr;
}

PlaylistController::PlaylistInstance *PlaylistController::findInstanceByWeak(const OBSWeakSource &sceneWeak)
{
    const QString name = resolveSceneName(sceneWeak);
    return name.isEmpty() ? nullptr : findInstanceBySceneName(name);
}

const PlaylistController::PlaylistInstance *PlaylistController::findInstanceByWeak(const OBSWeakSource &sceneWeak) const
{
    const QString name = resolveSceneName(sceneWeak);
    return name.isEmpty() ? nullptr : findInstanceBySceneName(name);
}

PlaylistController::PlaylistInstance *PlaylistController::findInstanceById(uint64_t instanceId)
{
    for (auto &pair : playlists_) {
        if (pair.second && pair.second->instanceId == instanceId) {
            return pair.second.get();
        }
    }
    return nullptr;
}

bool PlaylistController::isLikelyOrphanPlaylistScene(obs_scene_t *scene)
{
    if (!scene) {
        return false;
    }
    obs_source_t *sceneSrc = obs_scene_get_source(scene);
    const char *rawSceneName = sceneSrc ? obs_source_get_name(sceneSrc) : nullptr;
    const QString sceneName = rawSceneName ? QString::fromUtf8(rawSceneName) : QString();
    if (sceneName.isEmpty()) {
        return false;
    }

    struct ProbeCtx {
        QString ffmpegPrefix;
        QString imagePrefix;
        bool hasFontFfmpeg = false;
        bool hasImageItem = false;
    } ctx{
        sceneName + QStringLiteral(" [Fonte"),
        sceneName + QStringLiteral(" [Imagem"),
    };

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("PlaylistController::isLikelyOrphanPlaylistScene", true, [&]() {
            if (!item) {
                return true;
            }
            auto *c = static_cast<ProbeCtx *>(param);
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            const char *rawName = obs_source_get_name(src);
            const QString srcName = rawName ? QString::fromUtf8(rawName) : QString();
            if (isSourceType(src, "ffmpeg_source") && srcName.startsWith(c->ffmpegPrefix)) {
                c->hasFontFfmpeg = true;
            } else if (isSourceType(src, "image_source") && srcName.startsWith(c->imagePrefix)) {
                c->hasImageItem = true;
            }
            return !(c->hasFontFfmpeg && c->hasImageItem);
        });
    };

    obs_scene_enum_items(scene, enumCb, &ctx);
    return ctx.hasFontFfmpeg && ctx.hasImageItem;
}

bool PlaylistController::isPlaylistScene(const QString &sceneName) const
{
    return findInstanceBySceneName(sceneName) != nullptr;
}

bool PlaylistController::isPlaylistScene(const OBSWeakSource &sceneWeak) const
{
    return findInstanceByWeak(sceneWeak) != nullptr;
}

QStringList PlaylistController::playlistSceneNames() const
{
    QStringList names;
    names.reserve(static_cast<qsizetype>(playlists_.size()));
    for (const auto &pair : playlists_) {
        if (pair.second) {
            names.append(pair.first);
        }
    }
    return names;
}

OBSWeakSource PlaylistController::playlistSceneWeak(const QString &sceneName) const
{
    const PlaylistInstance *inst = findInstanceBySceneName(sceneName);
    if (inst && inst->sceneWeak) {
        return inst->sceneWeak;
    }
    if (sceneName.isEmpty()) {
        return {};
    }
    const QByteArray nameUtf8 = sceneName.toUtf8();
    OBSSourceAutoRelease src = obs_get_source_by_name(nameUtf8.constData());
    return src ? OBSGetWeakRef(src.Get()) : OBSWeakSource();
}

PlaylistSnapshot PlaylistController::snapshot(const QString &sceneName) const
{
    PlaylistSnapshot snap;
    const PlaylistInstance *inst = findInstanceBySceneName(sceneName);
    if (!inst) {
        return snap;
    }
    snap.isPlaylist = true;
    snap.sceneName = inst->sceneName;
    snap.items = inst->items;
    snap.currentIndex = inst->currentIndex;
    snap.playing = inst->playing;
    snap.paused = inst->paused;
    snap.autoplayOnProgram = inst->autoplayOnProgram;
    snap.autoAdvance = inst->autoAdvance;
    snap.loopPlaylist = inst->loopPlaylist;
    snap.stopOnLeaveProgram = inst->stopOnLeaveProgram;
    snap.restartOnLeaveProgram = inst->restartOnLeaveProgram;
    snap.transitionMode = inst->transitionMode;
    snap.transitionDurationMs = inst->transitionDurationMs;
    snap.currentMs = inst->currentMs;
    snap.durationMs = inst->durationMs;
    return snap;
}

PlaylistSnapshot PlaylistController::snapshot(const OBSWeakSource &sceneWeak) const
{
    return snapshot(resolveSceneName(sceneWeak));
}

void PlaylistController::detachSignals(PlaylistInstance &inst)
{
    inst.mediaSignals.clear();
    inst.mediaSignalsB.clear();
}

void PlaylistController::attachFfmpegSignals(PlaylistInstance &inst, int slot, obs_source_t *ffmpegSrc)
{
    auto &signalsVec = (slot == 1) ? inst.mediaSignalsB : inst.mediaSignals;
    auto &ctxPtr = (slot == 1) ? inst.signalCtxB : inst.signalCtx;
    signalsVec.clear();
    if (!ffmpegSrc) {
        return;
    }

    if (!ctxPtr) {
        ctxPtr = std::make_unique<MediaSignalContext>();
    }
    ctxPtr->controller = this;
    ctxPtr->instanceId = inst.instanceId;
    ctxPtr->slot = slot;
    ctxPtr->generation.store(inst.generation, std::memory_order_release);

    signal_handler_t *sh = obs_source_get_signal_handler(ffmpegSrc);
    if (!sh) {
        return;
    }

    signalsVec.emplace_back(sh, "media_play", &PlaylistController::onMediaPlaySignal, ctxPtr.get());
    signalsVec.emplace_back(sh, "media_started", &PlaylistController::onMediaStartedSignal, ctxPtr.get());
    signalsVec.emplace_back(sh, "media_pause", &PlaylistController::onMediaPauseSignal, ctxPtr.get());
    signalsVec.emplace_back(sh, "media_stopped", &PlaylistController::onMediaStoppedSignal, ctxPtr.get());
    signalsVec.emplace_back(sh, "media_ended", &PlaylistController::onMediaEndedSignal, ctxPtr.get());
}

void PlaylistController::detachAllTransitions(PlaylistInstance &inst)
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inst.sceneWeak);
    OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(inst.ffmpegWeak);
    OBSSourceAutoRelease imageSrc = OBSGetStrongRef(inst.imageWeak);
    OBSSourceAutoRelease ffmpegBSrc = OBSGetStrongRef(inst.ffmpegBWeak);
    OBSSourceAutoRelease imageBSrc = OBSGetStrongRef(inst.imageBWeak);

    const auto sceneCopies = collectPlaylistSceneCopies(
        sceneSrc.Get(), ffmpegSrc.Get(), imageSrc.Get(), ffmpegBSrc.Get(), imageBSrc.Get());
    for (const OBSSource &copySrc : sceneCopies) {
        obs_scene_t *sc = obs_scene_from_source(copySrc.Get());
        if (!sc) {
            continue;
        }
        detachSceneItemTransitions(findSceneItemBySource(sc, ffmpegSrc.Get()));
        detachSceneItemTransitions(findSceneItemBySource(sc, imageSrc.Get()));
        detachSceneItemTransitions(findSceneItemBySource(sc, ffmpegBSrc.Get()));
        detachSceneItemTransitions(findSceneItemBySource(sc, imageBSrc.Get()));
    }
    if (ffmpegSrc) {
        setPlaylistXfadeGainDb(ffmpegSrc.Get(), 0.0f, true);
    }
    if (ffmpegBSrc) {
        setPlaylistXfadeGainDb(ffmpegBSrc.Get(), 0.0f, true);
    }
    inst.crossfadeActive = false;
    inst.crossfadeOutgoingSlot = -1;
}

void PlaylistController::finishCrossfade(PlaylistInstance &inst, bool clearBothTransitions)
{
    const int outSlot = (inst.crossfadeOutgoingSlot == 0 || inst.crossfadeOutgoingSlot == 1)
        ? inst.crossfadeOutgoingSlot
        : (1 - inst.activeSlot);

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inst.sceneWeak);
    OBSSourceAutoRelease ffA = OBSGetStrongRef(inst.ffmpegWeak);
    OBSSourceAutoRelease imgA = OBSGetStrongRef(inst.imageWeak);
    OBSSourceAutoRelease ffB = OBSGetStrongRef(inst.ffmpegBWeak);
    OBSSourceAutoRelease imgB = OBSGetStrongRef(inst.imageBWeak);

    OBSSourceAutoRelease outFfSrc = OBSGetStrongRef(outSlot == 1 ? inst.ffmpegBWeak : inst.ffmpegWeak);
    OBSSourceAutoRelease outImgSrc = OBSGetStrongRef(outSlot == 1 ? inst.imageBWeak : inst.imageWeak);

    const auto sceneCopies = collectPlaylistSceneCopies(
        sceneSrc.Get(), ffA.Get(), imgA.Get(), ffB.Get(), imgB.Get());
    for (const OBSSource &copySrc : sceneCopies) {
        obs_scene_t *sc = obs_scene_from_source(copySrc.Get());
        if (!sc) {
            continue;
        }
        detachSceneItemTransitions(findSceneItemBySource(sc, ffA.Get()));
        detachSceneItemTransitions(findSceneItemBySource(sc, imgA.Get()));
        detachSceneItemTransitions(findSceneItemBySource(sc, ffB.Get()));
        detachSceneItemTransitions(findSceneItemBySource(sc, imgB.Get()));

        if (inst.playing) {
            if (obs_sceneitem_t *outFfItem = findSceneItemBySource(sc, outFfSrc.Get())) {
                obs_sceneitem_set_visible(outFfItem, false);
            }
            if (obs_sceneitem_t *outImgItem = findSceneItemBySource(sc, outImgSrc.Get())) {
                obs_sceneitem_set_visible(outImgItem, false);
            }
        }
    }

    if (inst.playing || clearBothTransitions) {
        if (inst.playing) {
            clearFfmpegSourceMedia(outFfSrc.Get());
            clearImageSourceFile(outImgSrc.Get());
        }
        setPlaylistXfadeGainDb(outFfSrc.Get(), 0.0f, true);
        OBSSourceAutoRelease inFfSrc = OBSGetStrongRef(inst.activeSlot == 1 ? inst.ffmpegBWeak : inst.ffmpegWeak);
        setPlaylistXfadeGainDb(inFfSrc.Get(), 0.0f, true);
    }

    inst.crossfadeActive = false;
    inst.crossfadeOutgoingSlot = -1;
    syncTickTimerState();
}

void PlaylistController::ensureSceneChildSources(PlaylistInstance &inst, obs_scene_t *scene)
{
    if (!scene) {
        return;
    }

    obs_source_t *sceneSource = obs_scene_get_source(scene);
    inst.sceneWeak = sceneSource ? OBSGetWeakRef(sceneSource) : OBSWeakSource();

    struct SearchCtx {
        obs_sceneitem_t *ffmpegItem = nullptr;
        obs_sceneitem_t *imageItem = nullptr;
        obs_sceneitem_t *ffmpegBItem = nullptr;
        obs_sceneitem_t *imageBItem = nullptr;
    } search;

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("PlaylistController::ensureSceneChildSources", true, [&]() {
            if (!item) {
                return true;
            }
            auto *ctx = static_cast<SearchCtx *>(param);
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            const char *rawName = obs_source_get_name(src);
            const QString srcName = rawName ? QString::fromUtf8(rawName) : QString();
            if (isSourceType(src, "ffmpeg_source")) {
                if (srcName.endsWith(QLatin1String(kChildVideoAudioBSuffix))) {
                    if (!ctx->ffmpegBItem) {
                        ctx->ffmpegBItem = item;
                    }
                } else if (!ctx->ffmpegItem) {
                    ctx->ffmpegItem = item;
                }
            } else if (isSourceType(src, "image_source")) {
                if (srcName.endsWith(QLatin1String(kChildImageBSuffix))) {
                    if (!ctx->imageBItem) {
                        ctx->imageBItem = item;
                    }
                } else if (!ctx->imageItem) {
                    ctx->imageItem = item;
                }
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, enumCb, &search);

    auto createFfmpegChild = [scene](const QString &baseName) -> std::pair<obs_sceneitem_t *, OBSSource> {
        const QString srcName = makeUniqueSourceName(baseName);
        const QByteArray nameUtf8 = srcName.toUtf8();
        OBSDataAutoRelease settings = obs_data_create();
        obs_data_set_bool(settings, "is_local_file", true);
        obs_data_set_string(settings, "local_file", "");
        obs_data_set_bool(settings, "looping", false);
        obs_data_set_bool(settings, "restart_on_activate", false);
        obs_data_set_bool(settings, "close_when_inactive", false);
        obs_data_set_bool(settings, "clear_on_media_end", true);

        OBSSourceAutoRelease raw = obs_source_create("ffmpeg_source", nameUtf8.constData(), settings, nullptr);
        obs_sceneitem_t *item = raw ? obs_scene_add(scene, raw.Get()) : nullptr;
        if (item) {
            fitSceneItemFullscreen(item);
        }
        OBSSource owned(raw.Get());
        return { item, owned };
    };

    auto createImageChild = [scene](const QString &baseName) -> std::pair<obs_sceneitem_t *, OBSSource> {
        const QString imgName = makeUniqueSourceName(baseName);
        const QByteArray nameUtf8 = imgName.toUtf8();
        OBSDataAutoRelease settings = obs_data_create();
        obs_data_set_string(settings, "file", "");
        obs_data_set_bool(settings, "unload", false);

        OBSSourceAutoRelease raw = obs_source_create("image_source", nameUtf8.constData(), settings, nullptr);
        obs_sceneitem_t *item = raw ? obs_scene_add(scene, raw.Get()) : nullptr;
        if (item) {
            fitSceneItemFullscreen(item);
        }
        OBSSource owned(raw.Get());
        return { item, owned };
    };

    obs_sceneitem_t *ffmpegItem = search.ffmpegItem;
    OBSSource ffmpegOwned;
    obs_source_t *ffmpegSrc = ffmpegItem ? obs_sceneitem_get_source(ffmpegItem) : nullptr;
    if (!ffmpegSrc) {
        auto res = createFfmpegChild(inst.sceneName + QLatin1String(kChildVideoAudioSuffix));
        ffmpegItem = res.first;
        ffmpegOwned = res.second;
        ffmpegSrc = ffmpegOwned.Get();
    }
    if (ffmpegItem) {
        // Slot A starts visible in normal idle/Slot 0 playback to keep mixer AFV active.
        obs_sceneitem_set_visible(ffmpegItem, inst.activeSlot != 1 || !inst.playing);
        inst.ffmpegItemId = obs_sceneitem_get_id(ffmpegItem);
    }
    inst.ffmpegWeak = ffmpegSrc ? OBSGetWeakRef(ffmpegSrc) : OBSWeakSource();

    obs_sceneitem_t *imageItem = search.imageItem;
    OBSSource imageOwned;
    obs_source_t *imageSrc = imageItem ? obs_sceneitem_get_source(imageItem) : nullptr;
    if (!imageSrc) {
        auto res = createImageChild(inst.sceneName + QLatin1String(kChildImageSuffix));
        imageItem = res.first;
        imageOwned = res.second;
        imageSrc = imageOwned.Get();
    }
    const bool showingImgSlotA = inst.playing && inst.activeSlot == 0 &&
        inst.currentIndex >= 0 &&
        inst.currentIndex < static_cast<int>(inst.items.size()) &&
        inst.items[static_cast<size_t>(inst.currentIndex)].mediaType == PlaylistMediaType::Image;
    if (imageItem) {
        inst.imageItemId = obs_sceneitem_get_id(imageItem);
        obs_sceneitem_set_visible(imageItem, showingImgSlotA);
        if (!showingImgSlotA) {
            clearImageSourceFile(imageSrc);
        } else {
            obs_sceneitem_set_order(imageItem, OBS_ORDER_MOVE_TOP);
        }
    }
    inst.imageWeak = imageSrc ? OBSGetWeakRef(imageSrc) : OBSWeakSource();

    obs_sceneitem_t *ffmpegBItem = search.ffmpegBItem;
    OBSSource ffmpegBOwned;
    obs_source_t *ffmpegBSrc = ffmpegBItem ? obs_sceneitem_get_source(ffmpegBItem) : nullptr;
    if (!ffmpegBSrc) {
        auto res = createFfmpegChild(inst.sceneName + QLatin1String(kChildVideoAudioBSuffix));
        ffmpegBItem = res.first;
        ffmpegBOwned = res.second;
        ffmpegBSrc = ffmpegBOwned.Get();
    }
    if (ffmpegBItem) {
        obs_sceneitem_set_visible(ffmpegBItem, inst.playing && inst.activeSlot == 1);
        inst.ffmpegBItemId = obs_sceneitem_get_id(ffmpegBItem);
    }
    inst.ffmpegBWeak = ffmpegBSrc ? OBSGetWeakRef(ffmpegBSrc) : OBSWeakSource();

    obs_sceneitem_t *imageBItem = search.imageBItem;
    OBSSource imageBOwned;
    obs_source_t *imageBSrc = imageBItem ? obs_sceneitem_get_source(imageBItem) : nullptr;
    if (!imageBSrc) {
        auto res = createImageChild(inst.sceneName + QLatin1String(kChildImageBSuffix));
        imageBItem = res.first;
        imageBOwned = res.second;
        imageBSrc = imageBOwned.Get();
    }
    const bool showingImgSlotB = inst.playing && inst.activeSlot == 1 &&
        inst.currentIndex >= 0 &&
        inst.currentIndex < static_cast<int>(inst.items.size()) &&
        inst.items[static_cast<size_t>(inst.currentIndex)].mediaType == PlaylistMediaType::Image;
    if (imageBItem) {
        inst.imageBItemId = obs_sceneitem_get_id(imageBItem);
        obs_sceneitem_set_visible(imageBItem, showingImgSlotB);
        if (!showingImgSlotB) {
            clearImageSourceFile(imageBSrc);
        } else {
            obs_sceneitem_set_order(imageBItem, OBS_ORDER_MOVE_TOP);
        }
    }
    inst.imageBWeak = imageBSrc ? OBSGetWeakRef(imageBSrc) : OBSWeakSource();

    attachFfmpegSignals(inst, 0, ffmpegSrc);
    attachFfmpegSignals(inst, 1, ffmpegBSrc);
}

void PlaylistController::saveInstanceToSceneSettings(const PlaylistInstance &inst) const
{
    if (shutDown_.load(std::memory_order_acquire) || inst.sceneName.isEmpty()) {
        return;
    }

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inst.sceneWeak);
    if (!sceneSrc) {
        const QByteArray nameUtf8 = inst.sceneName.toUtf8();
        sceneSrc = obs_get_source_by_name(nameUtf8.constData());
    }
    if (!sceneSrc) {
        return;
    }

    OBSDataAutoRelease priv = obs_source_get_private_settings(sceneSrc.Get());
    if (!priv) {
        return;
    }

    OBSDataAutoRelease plObj = obs_data_create();
    writePlaylistFieldsToObsData(plObj.Get(),
                                 inst.currentIndex,
                                 inst.autoplayOnProgram,
                                 inst.autoAdvance,
                                 inst.loopPlaylist,
                                 inst.stopOnLeaveProgram,
                                 inst.restartOnLeaveProgram,
                                 inst.transitionMode,
                                 inst.transitionDurationMs,
                                 inst.items);
    obs_data_set_obj(priv.Get(), "inputswitcher_playlist", plObj.Get());
}

bool PlaylistController::loadInstanceFromSceneSettings(obs_source_t *sceneSource,
                                                       SerializedPlaylistData &outData) const
{
    if (!sceneSource) {
        return false;
    }
    OBSDataAutoRelease priv = obs_source_get_private_settings(sceneSource);
    if (!priv) {
        return false;
    }
    OBSDataAutoRelease plObj = obs_data_get_obj(priv.Get(), "inputswitcher_playlist");
    if (!plObj) {
        return false;
    }
    const char *rawName = obs_source_get_name(sceneSource);
    const QString sceneName = rawName ? QString::fromUtf8(rawName) : QString();
    if (sceneName.isEmpty()) {
        return false;
    }
    outData = readPlaylistFieldsFromObsData(sceneName, plObj.Get());
    return true;
}

void PlaylistController::registerPlaylistScene(const QString &sceneName, obs_scene_t *scene)
{
    if (sceneName.isEmpty() || !scene) {
        return;
    }

    PlaylistInstance *inst = findInstanceBySceneName(sceneName);
    if (!inst) {
        auto created = std::make_unique<PlaylistInstance>();
        created->instanceId = ++nextInstanceId_;
        created->sceneName = sceneName;
        inst = created.get();
        playlists_.emplace(sceneName, std::move(created));
    }

    ensureSceneChildSources(*inst, scene);
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

bool PlaylistController::canCreateNewPlaylist() const
{
    const int allowed = checkPlaylistEntitlement(LicenseManager::currentGlobalProof())
                            ? obs_inputswitcher::license_gate::kProMaxPlaylists
                            : obs_inputswitcher::license_gate::kFreeMaxPlaylists;
    return static_cast<int>(playlists_.size()) < allowed;
}

bool PlaylistController::isPlaylistLockedByLicense(const QString &sceneName) const
{
    const int allowed = checkPlaylistEntitlement(LicenseManager::currentGlobalProof())
                            ? obs_inputswitcher::license_gate::kProMaxPlaylists
                            : obs_inputswitcher::license_gate::kFreeMaxPlaylists;
    if (static_cast<int>(playlists_.size()) <= allowed) {
        return false;
    }
    int idx = 0;
    for (const auto &kv : playlists_) {
        if (kv.first == sceneName) {
            return idx >= allowed;
        }
        ++idx;
    }
    return false;
}

bool PlaylistController::isPlaylistLockedByLicense(const OBSWeakSource &sceneWeak) const
{
    const PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst) {
        return false;
    }
    return isPlaylistLockedByLicense(inst->sceneName);
}

bool PlaylistController::duplicatePlaylist(const QString &sourceSceneName,
                                           const QString &targetSceneName,
                                           obs_scene_t *targetScene)
{
    if (!canCreateNewPlaylist()) {
        return false;
    }
    if (sourceSceneName.isEmpty() || targetSceneName.isEmpty() || !targetScene) {
        return false;
    }

    const PlaylistInstance *srcInst = findInstanceBySceneName(sourceSceneName);
    if (!srcInst) {
        return false;
    }

    std::vector<PlaylistItem> copiedItems;
    copiedItems.reserve(srcInst->items.size());
    for (PlaylistItem item : srcInst->items) {
        item.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        copiedItems.push_back(std::move(item));
    }

    const int copiedCurrentIndex = (!copiedItems.empty() &&
        srcInst->currentIndex >= 0 &&
        srcInst->currentIndex < static_cast<int>(copiedItems.size()))
        ? srcInst->currentIndex
        : (copiedItems.empty() ? -1 : 0);
    const bool autoplay = srcInst->autoplayOnProgram;
    const bool autoAdv = srcInst->autoAdvance;
    const bool loopPl = srcInst->loopPlaylist;
    const bool stopLeave = srcInst->stopOnLeaveProgram;
    const bool restartLeave = srcInst->restartOnLeaveProgram;
    const PlaylistTransitionMode tMode = srcInst->transitionMode;
    const int tDurMs = srcInst->transitionDurationMs;

    registerPlaylistScene(targetSceneName, targetScene);

    PlaylistInstance *dstInst = findInstanceBySceneName(targetSceneName);
    if (!dstInst) {
        return false;
    }

    dstInst->items = std::move(copiedItems);
    dstInst->autoplayOnProgram = autoplay;
    dstInst->autoAdvance = autoAdv;
    dstInst->loopPlaylist = loopPl;
    dstInst->stopOnLeaveProgram = stopLeave;
    dstInst->restartOnLeaveProgram = restartLeave;
    dstInst->transitionMode = tMode;
    dstInst->transitionDurationMs = tDurMs;
    dstInst->playing = false;
    dstInst->paused = false;
    dstInst->currentIndex = copiedCurrentIndex;

    if (dstInst->currentIndex >= 0) {
        cueCurrentItemAtStart(*dstInst);
    } else {
        dstInst->currentMs = 0;
        dstInst->durationMs = 0;
        clearActiveMediaSources(*dstInst);
    }

    saveInstanceToSceneSettings(*dstInst);
    emit playlistChanged(dstInst->sceneName);
    return true;
}

void PlaylistController::rebindAllScenes()
{
    obs_frontend_source_list list = {};
    obs_frontend_get_scenes(&list);

    QHash<QString, obs_scene_t *> scenesByName;
    QHash<QString, obs_source_t *> sceneSourcesByName;
    QStringList orderedSceneNames;
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *src = list.sources.array[i];
        if (!src) {
            continue;
        }
        obs_scene_t *sc = obs_scene_from_source(src);
        const char *raw = obs_source_get_name(src);
        const QString name = (sc && raw && *raw) ? QString::fromUtf8(raw) : QString();
        if (name.isEmpty()) {
            continue;
        }
        scenesByName.insert(name, sc);
        sceneSourcesByName.insert(name, src);
        orderedSceneNames.append(name);
    }

    QSet<QString> newlyRecovered;
    for (const QString &name : orderedSceneNames) {
        if (findInstanceBySceneName(name)) {
            continue;
        }
        obs_source_t *src = sceneSourcesByName.value(name, nullptr);
        obs_scene_t *sc = scenesByName.value(name, nullptr);
        SerializedPlaylistData recovered;
        if (loadInstanceFromSceneSettings(src, recovered)) {
            auto inst = std::make_unique<PlaylistInstance>();
            inst->instanceId = ++nextInstanceId_;
            inst->sceneName = name;
            inst->items = std::move(recovered.items);
            inst->autoplayOnProgram = recovered.autoplayOnProgram;
            inst->autoAdvance = recovered.autoAdvance;
            inst->loopPlaylist = recovered.loopPlaylist;
            inst->stopOnLeaveProgram = recovered.stopOnLeaveProgram;
            inst->restartOnLeaveProgram = recovered.restartOnLeaveProgram;
            inst->transitionMode = recovered.transitionMode;
            inst->transitionDurationMs = recovered.transitionDurationMs;
            if (!inst->items.empty()) {
                if (recovered.currentIndex >= 0 &&
                    recovered.currentIndex < static_cast<int>(inst->items.size()) &&
                    inst->items[static_cast<size_t>(recovered.currentIndex)].enabled) {
                    inst->currentIndex = recovered.currentIndex;
                } else {
                    inst->currentIndex = firstEnabledIndex(*inst);
                }
            }
            playlists_.emplace(name, std::move(inst));
            newlyRecovered.insert(name);
        } else if (isLikelyOrphanPlaylistScene(sc)) {
            auto inst = std::make_unique<PlaylistInstance>();
            inst->instanceId = ++nextInstanceId_;
            inst->sceneName = name;
            playlists_.emplace(name, std::move(inst));
            newlyRecovered.insert(name);
        }
    }

    for (auto &pair : playlists_) {
        if (!pair.second) {
            continue;
        }
        PlaylistInstance &inst = *pair.second;
        obs_scene_t *sc = scenesByName.value(pair.first, nullptr);
        if (!sc) {
            continue;
        }
        OBSSourceAutoRelease boundSceneSrc = OBSGetStrongRef(inst.sceneWeak);
        obs_source_t *expectedSceneSrc = obs_scene_get_source(sc);
        const bool needsBind = (boundSceneSrc.Get() != expectedSceneSrc) ||
            !inst.ffmpegWeak || !inst.imageWeak ||
            !inst.ffmpegBWeak || !inst.imageBWeak;
        if (needsBind) {
            ensureSceneChildSources(inst, sc);
        }
        if ((needsBind || newlyRecovered.contains(pair.first)) &&
            !inst.playing &&
            inst.currentIndex >= 0) {
            cueCurrentItemAtStart(inst);
        } else if (needsBind || newlyRecovered.contains(pair.first)) {
            saveInstanceToSceneSettings(inst);
        }
    }

    obs_frontend_source_list_free(&list);
}

void PlaylistController::removePlaylist(const QString &sceneName)
{
    auto it = playlists_.find(sceneName);
    if (it == playlists_.end()) {
        return;
    }

    std::unique_ptr<PlaylistInstance> removed = std::move(it->second);
    playlists_.erase(it);

    if (removed) {
        removed->playing = false;
        removed->paused = false;
        removed->currentMs = 0;
        removed->durationMs = 0;
        removed->imagePausedAccumMs = 0;

        clearActiveMediaSources(*removed);
        detachAllTransitions(*removed);
        removed->fadeTransitions.fill(nullptr);

        OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(removed->ffmpegWeak);
        OBSSourceAutoRelease imageSrc = OBSGetStrongRef(removed->imageWeak);
        OBSSourceAutoRelease ffmpegBSrc = OBSGetStrongRef(removed->ffmpegBWeak);
        OBSSourceAutoRelease imageBSrc = OBSGetStrongRef(removed->imageBWeak);
        detachSignals(*removed);

        auto isSourceShared = [this](obs_source_t *target) {
            if (!target) {
                return false;
            }
            for (const auto &pair : playlists_) {
                if (!pair.second) {
                    continue;
                }
                OBSSourceAutoRelease otherFfmpeg = OBSGetStrongRef(pair.second->ffmpegWeak);
                if (otherFfmpeg.Get() == target) {
                    return true;
                }
                OBSSourceAutoRelease otherImage = OBSGetStrongRef(pair.second->imageWeak);
                if (otherImage.Get() == target) {
                    return true;
                }
                OBSSourceAutoRelease otherFfmpegB = OBSGetStrongRef(pair.second->ffmpegBWeak);
                if (otherFfmpegB.Get() == target) {
                    return true;
                }
                OBSSourceAutoRelease otherImageB = OBSGetStrongRef(pair.second->imageBWeak);
                if (otherImageB.Get() == target) {
                    return true;
                }
            }
            return false;
        };

        if (ffmpegSrc && !obs_source_removed(ffmpegSrc.Get()) && !isSourceShared(ffmpegSrc.Get())) {
            obs_source_remove(ffmpegSrc.Get());
        }
        if (imageSrc && !obs_source_removed(imageSrc.Get()) && !isSourceShared(imageSrc.Get())) {
            obs_source_remove(imageSrc.Get());
        }
        if (ffmpegBSrc && !obs_source_removed(ffmpegBSrc.Get()) && !isSourceShared(ffmpegBSrc.Get())) {
            obs_source_remove(ffmpegBSrc.Get());
        }
        if (imageBSrc && !obs_source_removed(imageBSrc.Get()) && !isSourceShared(imageBSrc.Get())) {
            obs_source_remove(imageBSrc.Get());
        }
    }

    syncTickTimerState();
    emit playbackProgressChanged(sceneName, 0, 0, false);
    emit playlistChanged(sceneName);
}

void PlaylistController::onSceneRenamed(const QString &oldName, const QString &newName)
{
    if (oldName.isEmpty() || newName.isEmpty() || oldName == newName) {
        return;
    }
    auto it = playlists_.find(oldName);
    if (it == playlists_.end()) {
        return;
    }
    auto node = std::move(it->second);
    playlists_.erase(it);
    if (node) {
        node->sceneName = newName;
        PlaylistInstance *ptr = node.get();
        playlists_.emplace(newName, std::move(node));
        saveInstanceToSceneSettings(*ptr);
        emit playlistChanged(newName);
    }
}

void PlaylistController::clearAll()
{
    for (auto &pair : playlists_) {
        if (pair.second) {
            detachAllTransitions(*pair.second);
            pair.second->fadeTransitions.fill(nullptr);
            detachSignals(*pair.second);
        }
    }
    playlists_.clear();
    lastProgramWeak_ = nullptr;
    syncTickTimerState();
}

void PlaylistController::onProgramSceneChanged(const OBSWeakSource &programSceneWeak)
{
    if (shutDown_.load(std::memory_order_acquire)) {
        lastProgramWeak_ = programSceneWeak;
        return;
    }

    OBSSourceAutoRelease progSrc = OBSGetStrongRef(programSceneWeak);
    OBSSourceAutoRelease prevSrc = OBSGetStrongRef(lastProgramWeak_);
    lastProgramWeak_ = programSceneWeak;

    if (progSrc.Get() == prevSrc.Get()) {
        return;
    }

    if (prevSrc) {
        const char *rawPrevName = obs_source_get_name(prevSrc.Get());
        const QString prevName = rawPrevName ? QString::fromUtf8(rawPrevName) : QString();
        if (PlaylistInstance *prevInst = findInstanceBySceneName(prevName)) {
            const int count = static_cast<int>(prevInst->items.size());
            const bool prevValidCur = prevInst->currentIndex >= 0 &&
                prevInst->currentIndex < count &&
                prevInst->items[static_cast<size_t>(prevInst->currentIndex)].enabled;
            const int targetIdx = prevValidCur ? prevInst->currentIndex : firstEnabledIndex(*prevInst);

            if (prevInst->stopOnLeaveProgram && prevInst->restartOnLeaveProgram) {
                if (prevInst->currentIndex != targetIdx) {
                    prevInst->currentIndex = targetIdx;
                }
                cueCurrentItemAtStart(*prevInst);
            } else if (prevInst->stopOnLeaveProgram) {
                if (prevInst->playing && !prevInst->paused) {
                    const OBSWeakSource prevWeak = OBSGetWeakRef(prevSrc.Get());
                    pause(prevWeak);
                }
            } else if (prevInst->restartOnLeaveProgram) {
                if (prevInst->playing && !prevInst->paused && targetIdx >= 0) {
                    loadAndStartItem(*prevInst, targetIdx, count);
                } else {
                    if (prevInst->currentIndex != targetIdx) {
                        prevInst->currentIndex = targetIdx;
                    }
                    cueCurrentItemAtStart(*prevInst);
                }
            }
        }
    }

    if (!progSrc) {
        return;
    }

    const char *rawName = obs_source_get_name(progSrc.Get());
    const QString progName = rawName ? QString::fromUtf8(rawName) : QString();
    PlaylistInstance *inst = findInstanceBySceneName(progName);
    if (!inst || !inst->autoplayOnProgram) {
        return;
    }
    if (inst->playing && !inst->paused) {
        return;
    }

    const int count = static_cast<int>(inst->items.size());
    if (inst->playing && inst->paused &&
        inst->currentIndex >= 0 &&
        inst->currentIndex < count &&
        inst->items[static_cast<size_t>(inst->currentIndex)].enabled) {
        play(programSceneWeak);
        return;
    }

    int startIdx = inst->currentIndex;
    if (startIdx < 0 ||
        startIdx >= count ||
        !inst->items[static_cast<size_t>(startIdx)].enabled) {
        startIdx = firstEnabledIndex(*inst);
    }
    if (startIdx >= 0) {
        loadAndStartItem(*inst, startIdx, count);
    }
}

int PlaylistController::firstEnabledIndex(const PlaylistInstance &inst) const
{
    for (size_t i = 0; i < inst.items.size(); ++i) {
        if (inst.items[i].enabled) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int PlaylistController::findNextEnabledIndex(const PlaylistInstance &inst, int fromIndex, bool wrapAround) const
{
    const int count = static_cast<int>(inst.items.size());
    if (count <= 0) {
        return -1;
    }

    const int start = std::clamp(fromIndex + 1, 0, count);
    for (int i = start; i < count; ++i) {
        if (inst.items[static_cast<size_t>(i)].enabled) {
            return i;
        }
    }

    if (wrapAround) {
        const int wrapLimit = std::clamp(fromIndex + 1, 0, count);
        for (int i = 0; i < wrapLimit; ++i) {
            if (inst.items[static_cast<size_t>(i)].enabled) {
                return i;
            }
        }
    }
    return -1;
}

int PlaylistController::findPrevEnabledIndex(const PlaylistInstance &inst, int fromIndex, bool wrapAround) const
{
    const int count = static_cast<int>(inst.items.size());
    if (count <= 0) {
        return -1;
    }

    const int start = std::clamp(fromIndex - 1, -1, count - 1);
    for (int i = start; i >= 0; --i) {
        if (inst.items[static_cast<size_t>(i)].enabled) {
            return i;
        }
    }

    if (wrapAround) {
        for (int i = count - 1; i >= std::max(0, fromIndex); --i) {
            if (inst.items[static_cast<size_t>(i)].enabled) {
                return i;
            }
        }
    }
    return -1;
}

void PlaylistController::clearActiveMediaSources(PlaylistInstance &inst)
{
    ++inst.generation;
    if (inst.signalCtx) {
        inst.signalCtx->generation.store(inst.generation, std::memory_order_release);
    }
    if (inst.signalCtxB) {
        inst.signalCtxB->generation.store(inst.generation, std::memory_order_release);
    }
    inst.startedConfirm = false;
    detachAllTransitions(inst);
    inst.activeSlot = 0;

    OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(inst.ffmpegWeak);
    clearFfmpegSourceMedia(ffmpegSrc.Get());

    OBSSourceAutoRelease ffmpegBSrc = OBSGetStrongRef(inst.ffmpegBWeak);
    clearFfmpegSourceMedia(ffmpegBSrc.Get());

    OBSSourceAutoRelease imageSrc = OBSGetStrongRef(inst.imageWeak);
    clearImageSourceFile(imageSrc.Get());

    OBSSourceAutoRelease imageBSrc = OBSGetStrongRef(inst.imageBWeak);
    clearImageSourceFile(imageBSrc.Get());

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inst.sceneWeak);
    const auto sceneCopies = collectPlaylistSceneCopies(
        sceneSrc.Get(), ffmpegSrc.Get(), imageSrc.Get(), ffmpegBSrc.Get(), imageBSrc.Get());
    for (const OBSSource &copySrc : sceneCopies) {
        obs_scene_t *scene = obs_scene_from_source(copySrc.Get());
        if (!scene) {
            continue;
        }
        if (obs_sceneitem_t *ffBItem = findSceneItemBySource(scene, ffmpegBSrc.Get())) {
            obs_sceneitem_set_visible(ffBItem, false);
        }
        if (obs_sceneitem_t *imgBItem = findSceneItemBySource(scene, imageBSrc.Get())) {
            obs_sceneitem_set_visible(imgBItem, false);
        }
        if (obs_sceneitem_t *ffItem = findSceneItemBySource(scene, ffmpegSrc.Get())) {
            obs_sceneitem_set_order(ffItem, OBS_ORDER_MOVE_BOTTOM);
            obs_sceneitem_set_visible(ffItem, true);
        }
        if (obs_sceneitem_t *imgItem = findSceneItemBySource(scene, imageSrc.Get())) {
            obs_sceneitem_set_order(imgItem, OBS_ORDER_MOVE_TOP);
            obs_sceneitem_set_visible(imgItem, false);
        }
    }
}

void PlaylistController::cueCurrentItemAtStart(PlaylistInstance &inst)
{
    if (!inst.ffmpegWeak || !inst.imageWeak || !inst.ffmpegBWeak || !inst.imageBWeak) {
        OBSSourceAutoRelease scSrc = OBSGetStrongRef(inst.sceneWeak);
        obs_scene_t *sc = scSrc ? obs_scene_from_source(scSrc.Get()) : nullptr;
        if (sc) {
            ensureSceneChildSources(inst, sc);
        }
    }

    inst.playing = false;
    inst.paused = false;
    inst.currentMs = 0;
    inst.durationMs = 0;
    inst.imagePausedAccumMs = 0;
    clearActiveMediaSources(inst);

    if (inst.currentIndex >= 0 && inst.currentIndex < static_cast<int>(inst.items.size())) {
        const PlaylistItem &item = inst.items[static_cast<size_t>(inst.currentIndex)];
        if (item.enabled && obs_inputswitcher::isSafeRegularMediaFile(item.filePath)) {
            OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inst.sceneWeak);
            OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(inst.ffmpegWeak);
            OBSSourceAutoRelease imageSrc = OBSGetStrongRef(inst.imageWeak);
            OBSSourceAutoRelease ffmpegBSrc = OBSGetStrongRef(inst.ffmpegBWeak);
            OBSSourceAutoRelease imageBSrc = OBSGetStrongRef(inst.imageBWeak);
            const auto sceneCopies = collectPlaylistSceneCopies(
                sceneSrc.Get(), ffmpegSrc.Get(), imageSrc.Get(), ffmpegBSrc.Get(), imageBSrc.Get());

            if (item.mediaType == PlaylistMediaType::Image) {
                if (imageSrc) {
                    OBSDataAutoRelease imgSettings = obs_source_get_settings(imageSrc.Get());
                    if (imgSettings) {
                        const QByteArray pathUtf8 = item.filePath.toUtf8();
                        obs_data_set_string(imgSettings, "file", pathUtf8.constData());
                        obs_data_set_bool(imgSettings, "unload", false);
                        obs_source_update(imageSrc.Get(), imgSettings.Get());
                    }
                }
                for (const OBSSource &copySrc : sceneCopies) {
                    obs_scene_t *scene = obs_scene_from_source(copySrc.Get());
                    if (!scene) {
                        continue;
                    }
                    if (obs_sceneitem_t *imgItem = findSceneItemBySource(scene, imageSrc.Get())) {
                        obs_sceneitem_set_order(imgItem, OBS_ORDER_MOVE_TOP);
                        obs_sceneitem_set_visible(imgItem, true);
                    }
                }
                inst.durationMs = static_cast<qint64>(std::clamp(item.imageDurationSec, 1, 3600)) * 1000LL;
            } else if (item.mediaType == PlaylistMediaType::Video) {
                obs_inputswitcher::media::cueFirstVideoFrame(ffmpegSrc.Get(), item.filePath);
                for (const OBSSource &copySrc : sceneCopies) {
                    obs_scene_t *scene = obs_scene_from_source(copySrc.Get());
                    if (!scene) {
                        continue;
                    }
                    if (obs_sceneitem_t *ffItem = findSceneItemBySource(scene, ffmpegSrc.Get())) {
                        obs_sceneitem_set_visible(ffItem, true);
                        obs_sceneitem_force_update_transform(ffItem);
                    }
                }
                inst.durationMs = std::max<qint64>(0, item.mediaDurationMs);
            } else {
                inst.durationMs = std::max<qint64>(0, item.mediaDurationMs);
            }
        }
    }

    syncTickTimerState();
    saveInstanceToSceneSettings(inst);
    emit playbackProgressChanged(inst.sceneName, inst.currentMs, inst.durationMs, false);
    emit playlistChanged(inst.sceneName);
}

bool PlaylistController::loadAndStartItem(PlaylistInstance &inst, int index, int remainingHops)
{
    const int count = static_cast<int>(inst.items.size());
    int curIdx = index;
    int hops = std::min(std::max(0, remainingHops), count);

    while (true) {
        if (count == 0 || curIdx < 0 || curIdx >= count) {
            inst.playing = false;
            inst.paused = false;
            inst.currentMs = 0;
            inst.durationMs = 0;
            clearActiveMediaSources(inst);
            syncTickTimerState();
            emit playbackProgressChanged(inst.sceneName, 0, 0, false);
            emit playlistChanged(inst.sceneName);
            return false;
        }

        const PlaylistItem &candidate = inst.items[static_cast<size_t>(curIdx)];
        QString rejectReason;
        if (candidate.enabled && obs_inputswitcher::isSafeRegularMediaFile(candidate.filePath, &rejectReason)) {
            break;
        }

        if (candidate.enabled) {
            const QByteArray plUtf8 = inst.sceneName.toUtf8();
            const QByteArray pathUtf8 = candidate.filePath.toUtf8();
            const QByteArray reasonUtf8 = rejectReason.toUtf8();
            blog(LOG_WARNING,
                 "[InputSwitcher] Playlist '%s': skipping invalid item (%s): %s",
                 plUtf8.constData(),
                 reasonUtf8.constData(),
                 pathUtf8.constData());
        }

        if (hops > 0) {
            const int fallbackIdx = findNextEnabledIndex(inst, curIdx, inst.loopPlaylist);
            if (fallbackIdx >= 0 && fallbackIdx != curIdx) {
                curIdx = fallbackIdx;
                --hops;
                continue;
            }
        }

        inst.playing = false;
        inst.paused = false;
        inst.currentMs = 0;
        inst.durationMs = 0;
        clearActiveMediaSources(inst);
        syncTickTimerState();
        emit playbackProgressChanged(inst.sceneName, 0, 0, false);
        emit playlistChanged(inst.sceneName);
        return false;
    }

    const PlaylistItem &item = inst.items[static_cast<size_t>(curIdx)];

    // Garante que as fontes internas ainda estejam válidas
    if (!inst.ffmpegWeak || !inst.imageWeak || !inst.ffmpegBWeak || !inst.imageBWeak) {
        OBSSourceAutoRelease scSrc = OBSGetStrongRef(inst.sceneWeak);
        obs_scene_t *sc = scSrc ? obs_scene_from_source(scSrc.Get()) : nullptr;
        if (sc) {
            ensureSceneChildSources(inst, sc);
        }
    }

    const bool wantFade = (inst.transitionMode == PlaylistTransitionMode::Fade) &&
        inst.playing && !inst.paused;

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inst.sceneWeak);
    OBSSourceAutoRelease ffA = OBSGetStrongRef(inst.ffmpegWeak);
    OBSSourceAutoRelease imgA = OBSGetStrongRef(inst.imageWeak);
    OBSSourceAutoRelease ffB = OBSGetStrongRef(inst.ffmpegBWeak);
    OBSSourceAutoRelease imgB = OBSGetStrongRef(inst.imageBWeak);
    const auto sceneCopies = collectPlaylistSceneCopies(
        sceneSrc.Get(), ffA.Get(), imgA.Get(), ffB.Get(), imgB.Get());

    if (wantFade) {
        if (inst.crossfadeActive) {
            finishCrossfade(inst, true);
        } else {
            detachAllTransitions(inst);
        }

        const int oldSlot = (inst.activeSlot == 1) ? 1 : 0;
        const int newSlot = 1 - oldSlot;
        inst.activeSlot = newSlot;

        const int durMs = std::clamp(inst.transitionDurationMs, 100, 5000);

        ++inst.generation;
        if (inst.signalCtx) {
            inst.signalCtx->generation.store(inst.generation, std::memory_order_release);
        }
        if (inst.signalCtxB) {
            inst.signalCtxB->generation.store(inst.generation, std::memory_order_release);
        }
        inst.startedConfirm = false;
        inst.currentIndex = curIdx;
        inst.playing = true;
        inst.paused = false;
        inst.currentMs = 0;

        OBSSourceAutoRelease inFfSrc = OBSGetStrongRef(newSlot == 1 ? inst.ffmpegBWeak : inst.ffmpegWeak);
        OBSSourceAutoRelease inImgSrc = OBSGetStrongRef(newSlot == 1 ? inst.imageBWeak : inst.imageWeak);
        OBSSourceAutoRelease outFfSrc = OBSGetStrongRef(oldSlot == 1 ? inst.ffmpegBWeak : inst.ffmpegWeak);
        OBSSourceAutoRelease outImgSrc = OBSGetStrongRef(oldSlot == 1 ? inst.imageBWeak : inst.imageWeak);

        for (const OBSSource &copySrc : sceneCopies) {
            obs_scene_t *scene = obs_scene_from_source(copySrc.Get());
            if (!scene) {
                continue;
            }
            if (obs_sceneitem_t *inFfItem = findSceneItemBySource(scene, inFfSrc.Get())) {
                obs_sceneitem_set_transition(inFfItem, true, nullptr);
                obs_sceneitem_set_visible(inFfItem, false);
            }
            if (obs_sceneitem_t *inImgItem = findSceneItemBySource(scene, inImgSrc.Get())) {
                obs_sceneitem_set_transition(inImgItem, true, nullptr);
                obs_sceneitem_set_visible(inImgItem, false);
            }
        }

        setPlaylistXfadeGainDb(outFfSrc.Get(), 0.0f, false);

        if (item.mediaType == PlaylistMediaType::Image) {
            clearFfmpegSourceMedia(inFfSrc.Get());
            setPlaylistXfadeGainDb(inFfSrc.Get(), 0.0f, true);

            if (inImgSrc) {
                OBSDataAutoRelease imgSettings = obs_source_get_settings(inImgSrc.Get());
                if (imgSettings) {
                    const QByteArray pathUtf8 = item.filePath.toUtf8();
                    obs_data_set_string(imgSettings, "file", pathUtf8.constData());
                    obs_data_set_bool(imgSettings, "unload", false);
                    obs_source_update(inImgSrc.Get(), imgSettings.Get());
                }
            }
            for (size_t copyIdx = 0; copyIdx < sceneCopies.size(); ++copyIdx) {
                obs_scene_t *scene = obs_scene_from_source(sceneCopies[copyIdx].Get());
                if (!scene) {
                    continue;
                }
                if (obs_sceneitem_t *inFfItem = findSceneItemBySource(scene, inFfSrc.Get())) {
                    obs_sceneitem_set_order(inFfItem, OBS_ORDER_MOVE_BOTTOM);
                    obs_sceneitem_set_visible(inFfItem, true);
                }
                if (obs_sceneitem_t *inImgItem = findSceneItemBySource(scene, inImgSrc.Get())) {
                    obs_sceneitem_set_order(inImgItem, OBS_ORDER_MOVE_TOP);
                    if (obs_source_t *tr = ensureFadeTransitionForSlot(inst.fadeTransitions, copyIdx)) {
                        obs_sceneitem_set_transition(inImgItem, true, tr);
                        obs_sceneitem_set_transition_duration(inImgItem, true, static_cast<uint32_t>(durMs));
                    }
                    obs_sceneitem_set_visible(inImgItem, true);
                }
            }

            inst.durationMs = static_cast<qint64>(std::clamp(item.imageDurationSec, 1, 3600)) * 1000LL;
            inst.imagePausedAccumMs = 0;
            inst.imageElapsedTimer.restart();
        } else if (item.mediaType == PlaylistMediaType::Video) {
            clearImageSourceFile(inImgSrc.Get());
            setPlaylistXfadeGainDb(inFfSrc.Get(), -60.0f, false);

            if (inFfSrc) {
                OBSDataAutoRelease settings = obs_source_get_settings(inFfSrc.Get());
                if (settings) {
                    const QByteArray pathUtf8 = item.filePath.toUtf8();
                    obs_data_set_bool(settings, "is_local_file", true);
                    obs_data_set_string(settings, "local_file", pathUtf8.constData());
                    obs_data_set_bool(settings, "looping", false);
                    obs_data_set_bool(settings, "restart_on_activate", false);
                    obs_data_set_bool(settings, "close_when_inactive", false);
                    obs_data_set_bool(settings, "clear_on_media_end", false);
                    obs_source_update(inFfSrc.Get(), settings.Get());
                }
                obs_source_media_restart(inFfSrc.Get());
            }
            for (size_t copyIdx = 0; copyIdx < sceneCopies.size(); ++copyIdx) {
                obs_scene_t *scene = obs_scene_from_source(sceneCopies[copyIdx].Get());
                if (!scene) {
                    continue;
                }
                if (obs_sceneitem_t *inFfItem = findSceneItemBySource(scene, inFfSrc.Get())) {
                    obs_sceneitem_set_order(inFfItem, OBS_ORDER_MOVE_TOP);
                    if (obs_source_t *tr = ensureFadeTransitionForSlot(inst.fadeTransitions, copyIdx)) {
                        obs_sceneitem_set_transition(inFfItem, true, tr);
                        obs_sceneitem_set_transition_duration(inFfItem, true, static_cast<uint32_t>(durMs));
                    }
                    obs_sceneitem_set_visible(inFfItem, true);
                }
            }
            inst.durationMs = std::max<qint64>(0, item.mediaDurationMs);
        } else {
            // Audio-only: fade out previous visual layer if any, and bring new audio slot online
            clearImageSourceFile(inImgSrc.Get());
            setPlaylistXfadeGainDb(inFfSrc.Get(), -60.0f, false);

            if (inFfSrc) {
                OBSDataAutoRelease settings = obs_source_get_settings(inFfSrc.Get());
                if (settings) {
                    const QByteArray pathUtf8 = item.filePath.toUtf8();
                    obs_data_set_bool(settings, "is_local_file", true);
                    obs_data_set_string(settings, "local_file", pathUtf8.constData());
                    obs_data_set_bool(settings, "looping", false);
                    obs_data_set_bool(settings, "restart_on_activate", false);
                    obs_data_set_bool(settings, "close_when_inactive", false);
                    obs_data_set_bool(settings, "clear_on_media_end", false);
                    obs_source_update(inFfSrc.Get(), settings.Get());
                }
                obs_source_media_restart(inFfSrc.Get());
            }
            for (size_t copyIdx = 0; copyIdx < sceneCopies.size(); ++copyIdx) {
                obs_scene_t *scene = obs_scene_from_source(sceneCopies[copyIdx].Get());
                if (!scene) {
                    continue;
                }
                obs_sceneitem_t *outImgItem = findSceneItemBySource(scene, outImgSrc.Get());
                obs_sceneitem_t *outFfItem = findSceneItemBySource(scene, outFfSrc.Get());
                if (outImgItem && obs_sceneitem_visible(outImgItem)) {
                    if (obs_source_t *tr = ensureFadeTransitionForSlot(inst.fadeTransitions, copyIdx)) {
                        obs_sceneitem_set_transition(outImgItem, false, tr);
                        obs_sceneitem_set_transition_duration(outImgItem, false, static_cast<uint32_t>(durMs));
                    }
                    obs_sceneitem_set_visible(outImgItem, false);
                } else if (outFfItem && obs_sceneitem_visible(outFfItem)) {
                    if (obs_source_t *tr = ensureFadeTransitionForSlot(inst.fadeTransitions, copyIdx)) {
                        obs_sceneitem_set_transition(outFfItem, false, tr);
                        obs_sceneitem_set_transition_duration(outFfItem, false, static_cast<uint32_t>(durMs));
                    }
                    obs_sceneitem_set_visible(outFfItem, false);
                }
                if (obs_sceneitem_t *inFfItem = findSceneItemBySource(scene, inFfSrc.Get())) {
                    obs_sceneitem_set_order(inFfItem, OBS_ORDER_MOVE_BOTTOM);
                    obs_sceneitem_set_visible(inFfItem, true);
                }
            }
            inst.durationMs = std::max<qint64>(0, item.mediaDurationMs);
        }

        inst.crossfadeActive = true;
        inst.crossfadeOutgoingSlot = oldSlot;
        inst.crossfadeDurationMs = durMs;
        inst.crossfadeElapsed.restart();
    } else {
        finishCrossfade(inst, true);
        detachAllTransitions(inst);
        inst.activeSlot = 0;

        ++inst.generation;
        if (inst.signalCtx) {
            inst.signalCtx->generation.store(inst.generation, std::memory_order_release);
        }
        if (inst.signalCtxB) {
            inst.signalCtxB->generation.store(inst.generation, std::memory_order_release);
        }
        inst.startedConfirm = false;
        inst.currentIndex = curIdx;
        inst.playing = true;
        inst.paused = false;
        inst.currentMs = 0;

        // Garante Slot B limpo e oculto em modo Cut ou início a partir de Stop/Pause
        clearFfmpegSourceMedia(ffB.Get());
        clearImageSourceFile(imgB.Get());

        if (item.mediaType == PlaylistMediaType::Image) {
            clearFfmpegSourceMedia(ffA.Get());

            if (imgA) {
                OBSDataAutoRelease imgSettings = obs_source_get_settings(imgA.Get());
                if (imgSettings) {
                    const QByteArray pathUtf8 = item.filePath.toUtf8();
                    obs_data_set_string(imgSettings, "file", pathUtf8.constData());
                    obs_data_set_bool(imgSettings, "unload", false);
                    obs_source_update(imgA.Get(), imgSettings.Get());
                }
            }
            for (const OBSSource &copySrc : sceneCopies) {
                obs_scene_t *scene = obs_scene_from_source(copySrc.Get());
                if (!scene) {
                    continue;
                }
                if (obs_sceneitem_t *ffBItem = findSceneItemBySource(scene, ffB.Get())) {
                    obs_sceneitem_set_visible(ffBItem, false);
                }
                if (obs_sceneitem_t *imgBItem = findSceneItemBySource(scene, imgB.Get())) {
                    obs_sceneitem_set_visible(imgBItem, false);
                }
                if (obs_sceneitem_t *ffItem = findSceneItemBySource(scene, ffA.Get())) {
                    obs_sceneitem_set_order(ffItem, OBS_ORDER_MOVE_BOTTOM);
                    obs_sceneitem_set_visible(ffItem, true);
                }
                if (obs_sceneitem_t *imgItem = findSceneItemBySource(scene, imgA.Get())) {
                    obs_sceneitem_set_order(imgItem, OBS_ORDER_MOVE_TOP);
                    obs_sceneitem_set_visible(imgItem, true);
                }
            }

            inst.durationMs = static_cast<qint64>(std::clamp(item.imageDurationSec, 1, 3600)) * 1000LL;
            inst.imagePausedAccumMs = 0;
            inst.imageElapsedTimer.restart();
        } else {
            clearImageSourceFile(imgA.Get());

            if (ffA) {
                OBSDataAutoRelease settings = obs_source_get_settings(ffA.Get());
                if (settings) {
                    const QByteArray pathUtf8 = item.filePath.toUtf8();
                    obs_data_set_bool(settings, "is_local_file", true);
                    obs_data_set_string(settings, "local_file", pathUtf8.constData());
                    obs_data_set_bool(settings, "looping", false);
                    obs_data_set_bool(settings, "restart_on_activate", false);
                    obs_data_set_bool(settings, "close_when_inactive", false);
                    obs_data_set_bool(settings, "clear_on_media_end", false);
                    obs_source_update(ffA.Get(), settings.Get());
                }
                obs_source_media_restart(ffA.Get());
            }
            for (const OBSSource &copySrc : sceneCopies) {
                obs_scene_t *scene = obs_scene_from_source(copySrc.Get());
                if (!scene) {
                    continue;
                }
                if (obs_sceneitem_t *ffBItem = findSceneItemBySource(scene, ffB.Get())) {
                    obs_sceneitem_set_visible(ffBItem, false);
                }
                if (obs_sceneitem_t *imgBItem = findSceneItemBySource(scene, imgB.Get())) {
                    obs_sceneitem_set_visible(imgBItem, false);
                }
                if (obs_sceneitem_t *ffItem = findSceneItemBySource(scene, ffA.Get())) {
                    obs_sceneitem_set_order(ffItem, OBS_ORDER_MOVE_BOTTOM);
                    obs_sceneitem_set_visible(ffItem, true);
                }
                if (obs_sceneitem_t *imgItem = findSceneItemBySource(scene, imgA.Get())) {
                    obs_sceneitem_set_visible(imgItem, false);
                }
            }
            inst.durationMs = std::max<qint64>(0, item.mediaDurationMs);
        }
    }

    syncTickTimerState();
    saveInstanceToSceneSettings(inst);
    emit playbackProgressChanged(inst.sceneName, inst.currentMs, inst.durationMs, true);
    emit playlistChanged(inst.sceneName);
    return true;
}

void PlaylistController::handleItemFinished(PlaylistInstance &inst)
{
    if (!inst.playing) {
        return;
    }

    inst.suppressNextAutoAdvance = false;
    const int endedIdx = inst.currentIndex;
    if (endedIdx >= 0 && endedIdx < static_cast<int>(inst.items.size())) {
        const PlaylistItem &endedItem = inst.items[static_cast<size_t>(endedIdx)];
        emit playlistItemEnded(inst.sceneName, endedIdx, endedItem.id, endedItem.displayName);
    }

    if (inst.suppressNextAutoAdvance) {
        inst.suppressNextAutoAdvance = false;
        int nextCueIdx = findNextEnabledIndex(inst, endedIdx, false);
        if (nextCueIdx < 0 && inst.loopPlaylist) {
            nextCueIdx = firstEnabledIndex(inst);
        }
        if (nextCueIdx >= 0) {
            inst.currentIndex = nextCueIdx;
            cueCurrentItemAtStart(inst);
            return;
        }
    }

    if (!inst.autoAdvance) {
        inst.playing = false;
        inst.paused = false;
        inst.currentMs = inst.durationMs;
        syncTickTimerState();
        emit playbackProgressChanged(inst.sceneName, inst.currentMs, inst.durationMs, false);
        emit playlistChanged(inst.sceneName);
        return;
    }

    int nextIdx = findNextEnabledIndex(inst, inst.currentIndex, false);
    if (nextIdx >= 0) {
        loadAndStartItem(inst, nextIdx, static_cast<int>(inst.items.size()));
        return;
    }

    if (inst.loopPlaylist) {
        const int wrapIdx = firstEnabledIndex(inst);
        if (wrapIdx >= 0) {
            loadAndStartItem(inst, wrapIdx, static_cast<int>(inst.items.size()));
            return;
        }
    }

    inst.playing = false;
    inst.paused = false;
    inst.currentMs = inst.durationMs;
    syncTickTimerState();
    emit playbackProgressChanged(inst.sceneName, inst.currentMs, inst.durationMs, false);
    emit playlistChanged(inst.sceneName);
    emit playlistCompleted(inst.sceneName);
}

void PlaylistController::syncTickTimerState()
{
    if (!tickTimer_) {
        return;
    }
    bool anyPlaying = false;
    bool anyCrossfading = false;
    for (const auto &pair : playlists_) {
        if (pair.second && pair.second->playing && !pair.second->paused) {
            anyPlaying = true;
            if (pair.second->crossfadeActive) {
                anyCrossfading = true;
            }
        }
    }
    const int desiredInterval = anyCrossfading ? kCrossfadeTickIntervalMs : kTickIntervalMs;
    if (tickTimer_->interval() != desiredInterval) {
        tickTimer_->setInterval(desiredInterval);
    }
    if (anyPlaying && !tickTimer_->isActive()) {
        tickTimer_->start();
    } else if (!anyPlaying && tickTimer_->isActive()) {
        tickTimer_->stop();
    }
}

void PlaylistController::onTick()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    std::vector<QString> finishedCrossfades;
    std::vector<QString> finishedScenes;

    for (auto &pair : playlists_) {
        PlaylistInstance *inst = pair.second.get();
        if (!inst || !inst->playing || inst->paused) {
            continue;
        }
        if (inst->crossfadeActive) {
            const qint64 elapsed = inst->crossfadeElapsed.elapsed();
            const float durF = static_cast<float>(std::max(100, inst->crossfadeDurationMs));
            const float progress = std::clamp(static_cast<float>(elapsed) / durF, 0.0f, 1.0f);
            const float outGain = std::cos(progress * kHalfPi);
            const float inGain = std::sin(progress * kHalfPi);

            const int outSlot = (inst->crossfadeOutgoingSlot == 0 || inst->crossfadeOutgoingSlot == 1)
                ? inst->crossfadeOutgoingSlot
                : (1 - inst->activeSlot);
            OBSSourceAutoRelease outFf = OBSGetStrongRef(outSlot == 1 ? inst->ffmpegBWeak : inst->ffmpegWeak);
            OBSSourceAutoRelease inFf = OBSGetStrongRef(inst->activeSlot == 1 ? inst->ffmpegBWeak : inst->ffmpegWeak);
            setPlaylistXfadeGainDb(outFf.Get(), linearGainToXfadeDb(outGain), false);
            setPlaylistXfadeGainDb(inFf.Get(), linearGainToXfadeDb(inGain), false);

            if (elapsed >= static_cast<qint64>(inst->crossfadeDurationMs) + 60) {
                finishedCrossfades.push_back(inst->sceneName);
            }
        }

        if (inst->currentIndex < 0 || inst->currentIndex >= static_cast<int>(inst->items.size())) {
            continue;
        }

        const PlaylistItem &item = inst->items[static_cast<size_t>(inst->currentIndex)];
        if (item.mediaType == PlaylistMediaType::Image) {
            const qint64 elapsed = inst->imagePausedAccumMs + inst->imageElapsedTimer.elapsed();
            inst->currentMs = std::clamp<qint64>(elapsed, 0, inst->durationMs);
            emit playbackProgressChanged(inst->sceneName, inst->currentMs, inst->durationMs, true);
            if (elapsed >= inst->durationMs) {
                finishedScenes.push_back(inst->sceneName);
            }
        } else {
            const OBSWeakSource &activeWeak = (inst->activeSlot == 1) ? inst->ffmpegBWeak : inst->ffmpegWeak;
            OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(activeWeak);
            if (!ffmpegSrc) {
                continue;
            }
            const enum obs_media_state state = obs_source_media_get_state(ffmpegSrc.Get());
            if (state == OBS_MEDIA_STATE_PLAYING) {
                inst->startedConfirm = true;
            }

            const qint64 dur = std::max<qint64>(0, obs_source_media_get_duration(ffmpegSrc.Get()));
            qint64 cur = std::max<qint64>(0, obs_source_media_get_time(ffmpegSrc.Get()));
            if (dur > 0) {
                cur = std::min(cur, dur);
            }
            bool discoveredDuration = false;
            if (dur > 0) {
                PlaylistItem &mutableItem = inst->items[static_cast<size_t>(inst->currentIndex)];
                if (mutableItem.mediaDurationMs <= 0) {
                    mutableItem.mediaDurationMs = std::clamp<qint64>(dur, 0, kMaxMediaDurationMs);
                    discoveredDuration = true;
                }
            }
            if (cur != inst->currentMs || dur != inst->durationMs) {
                inst->currentMs = cur;
                inst->durationMs = dur;
                emit playbackProgressChanged(inst->sceneName, cur, dur, true);
            }
            if (discoveredDuration) {
                emit playlistChanged(inst->sceneName);
            }

            const bool tailPreTrigger =
                inst->autoAdvance &&
                inst->transitionMode == PlaylistTransitionMode::Fade &&
                !inst->crossfadeActive &&
                !inst->suppressNextAutoAdvance &&
                inst->startedConfirm &&
                dur > static_cast<qint64>(inst->transitionDurationMs) + 250 &&
                cur > 200 &&
                (dur - cur) <= inst->transitionDurationMs &&
                findNextEnabledIndex(*inst, inst->currentIndex, inst->loopPlaylist) >= 0;

            if (tailPreTrigger || (inst->startedConfirm && state == OBS_MEDIA_STATE_ENDED)) {
                finishedScenes.push_back(inst->sceneName);
            }
        }
    }

    for (const QString &name : finishedCrossfades) {
        if (PlaylistInstance *inst = findInstanceBySceneName(name)) {
            if (inst->crossfadeActive) {
                finishCrossfade(*inst, false);
            }
        }
    }

    for (const QString &name : finishedScenes) {
        if (PlaylistInstance *inst = findInstanceBySceneName(name)) {
            handleItemFinished(*inst);
        }
    }
}

void PlaylistController::addFiles(const OBSWeakSource &sceneWeak, const QStringList &filePaths)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || filePaths.isEmpty()) {
        return;
    }

    for (const QString &path : filePaths) {
        if (inst->items.size() >= static_cast<size_t>(obs_inputswitcher::kMaxPlaylistItems)) {
            blog(LOG_WARNING,
                 "[InputSwitcher] Playlist '%s' reached maximum limit of %d items",
                 inst->sceneName.toUtf8().constData(),
                 obs_inputswitcher::kMaxPlaylistItems);
            break;
        }
        const QString cleaned = path.trimmed();
        if (cleaned.isEmpty()) {
            continue;
        }
        QString rejectReason;
        if (!obs_inputswitcher::isSafeRegularMediaFile(cleaned, &rejectReason)) {
            blog(LOG_WARNING,
                 "[InputSwitcher] Playlist '%s': ignoring invalid path (%s): %s",
                 inst->sceneName.toUtf8().constData(),
                 rejectReason.toUtf8().constData(),
                 cleaned.toUtf8().constData());
            continue;
        }
        const QFileInfo fi(cleaned);
        PlaylistItem item;
        item.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        item.filePath = cleaned;
        item.displayName = obs_inputswitcher::sanitizeDisplayName(
            fi.fileName().isEmpty() ? cleaned : fi.fileName());
        if (item.displayName.isEmpty()) {
            item.displayName = QStringLiteral("Media");
        }
        item.mediaType = classifyFileMediaType(cleaned);
        item.enabled = true;
        item.imageDurationSec = 5;
        if (item.mediaType != PlaylistMediaType::Image) {
            item.mediaDurationMs = probeMediaFileDurationMs(cleaned);
        }
        inst->items.push_back(std::move(item));
    }

    const int prevCurIndex = inst->currentIndex;
    if (inst->currentIndex < 0) {
        inst->currentIndex = firstEnabledIndex(*inst);
    }

    if (!inst->playing && prevCurIndex != inst->currentIndex && inst->currentIndex >= 0) {
        cueCurrentItemAtStart(*inst);
        return;
    }

    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setItemEnabled(const OBSWeakSource &sceneWeak, int index, bool enabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || index < 0 || index >= static_cast<int>(inst->items.size())) {
        return;
    }
    PlaylistItem &item = inst->items[static_cast<size_t>(index)];
    if (item.enabled == enabled) {
        return;
    }
    item.enabled = enabled;

    if (!enabled && inst->playing && inst->currentIndex == index) {
        int nextIdx = findNextEnabledIndex(*inst, index, inst->loopPlaylist);
        if (nextIdx >= 0 && nextIdx != index) {
            loadAndStartItem(*inst, nextIdx, static_cast<int>(inst->items.size()));
            return;
        }
        stop(sceneWeak);
        return;
    }

    const int prevCurIndex = inst->currentIndex;
    if (!enabled && !inst->playing && inst->currentIndex == index) {
        inst->currentIndex = firstEnabledIndex(*inst);
        cueCurrentItemAtStart(*inst);
        return;
    }

    if (enabled && inst->currentIndex < 0) {
        inst->currentIndex = index;
    }

    if (!inst->playing && prevCurIndex != inst->currentIndex && inst->currentIndex >= 0) {
        cueCurrentItemAtStart(*inst);
        return;
    }

    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setItemImageDuration(const OBSWeakSource &sceneWeak, int index, int durationSec)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || index < 0 || index >= static_cast<int>(inst->items.size())) {
        return;
    }
    const int clamped = std::clamp(durationSec, 1, 3600);
    PlaylistItem &item = inst->items[static_cast<size_t>(index)];
    if (item.imageDurationSec == clamped) {
        return;
    }
    item.imageDurationSec = clamped;

    if (inst->playing && inst->currentIndex == index && item.mediaType == PlaylistMediaType::Image) {
        inst->durationMs = static_cast<qint64>(clamped) * 1000LL;
        emit playbackProgressChanged(inst->sceneName, inst->currentMs, inst->durationMs, !inst->paused);
    }
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::moveItem(const OBSWeakSource &sceneWeak, int fromIndex, int toIndex)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst) {
        return;
    }
    const int count = static_cast<int>(inst->items.size());
    if (fromIndex < 0 || fromIndex >= count || toIndex < 0 || toIndex >= count || fromIndex == toIndex) {
        return;
    }

    PlaylistItem moved = std::move(inst->items[static_cast<size_t>(fromIndex)]);
    inst->items.erase(inst->items.begin() + fromIndex);
    inst->items.insert(inst->items.begin() + toIndex, std::move(moved));

    if (inst->currentIndex == fromIndex) {
        inst->currentIndex = toIndex;
    } else if (fromIndex < inst->currentIndex && toIndex >= inst->currentIndex) {
        --inst->currentIndex;
    } else if (fromIndex > inst->currentIndex && toIndex <= inst->currentIndex) {
        ++inst->currentIndex;
    }

    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::removeItemAt(const OBSWeakSource &sceneWeak, int index)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || index < 0 || index >= static_cast<int>(inst->items.size())) {
        return;
    }

    const bool removingCurrent = (inst->currentIndex == index);
    const bool wasPlaying = inst->playing;

    inst->items.erase(inst->items.begin() + index);

    if (inst->items.empty()) {
        inst->currentIndex = -1;
        stop(sceneWeak);
        return;
    }

    if (index < inst->currentIndex) {
        --inst->currentIndex;
    } else if (removingCurrent) {
        if (inst->currentIndex >= static_cast<int>(inst->items.size())) {
            inst->currentIndex = static_cast<int>(inst->items.size()) - 1;
        }
        if (wasPlaying) {
            int nextIdx = findNextEnabledIndex(*inst, index - 1, inst->loopPlaylist);
            if (nextIdx >= 0) {
                loadAndStartItem(*inst, nextIdx, static_cast<int>(inst->items.size()));
                return;
            }
            stop(sceneWeak);
            return;
        }
        inst->currentIndex = firstEnabledIndex(*inst);
        cueCurrentItemAtStart(*inst);
        return;
    }

    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::clearItems(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst) {
        return;
    }
    inst->items.clear();
    inst->currentIndex = -1;
    stop(sceneWeak);
}

void PlaylistController::setAutoplayOnProgram(const OBSWeakSource &sceneWeak, bool enabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->autoplayOnProgram == enabled) {
        return;
    }
    inst->autoplayOnProgram = enabled;
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setAutoAdvance(const OBSWeakSource &sceneWeak, bool enabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->autoAdvance == enabled) {
        return;
    }
    inst->autoAdvance = enabled;
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setLoopPlaylist(const OBSWeakSource &sceneWeak, bool enabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->loopPlaylist == enabled) {
        return;
    }
    inst->loopPlaylist = enabled;
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setStopOnLeaveProgram(const OBSWeakSource &sceneWeak, bool enabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->stopOnLeaveProgram == enabled) {
        return;
    }
    inst->stopOnLeaveProgram = enabled;
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setRestartOnLeaveProgram(const OBSWeakSource &sceneWeak, bool enabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->restartOnLeaveProgram == enabled) {
        return;
    }
    inst->restartOnLeaveProgram = enabled;
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setTransitionMode(const OBSWeakSource &sceneWeak, PlaylistTransitionMode mode)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->transitionMode == mode) {
        return;
    }
    inst->transitionMode = mode;
    if (mode == PlaylistTransitionMode::Cut && inst->crossfadeActive) {
        finishCrossfade(*inst, true);
    }
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::setTransitionDurationMs(const OBSWeakSource &sceneWeak, int durationMs)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    const int clamped = std::clamp(durationMs, 100, 5000);
    if (!inst || inst->transitionDurationMs == clamped) {
        return;
    }
    inst->transitionDurationMs = clamped;
    saveInstanceToSceneSettings(*inst);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::requestPauseAutoAdvanceAfterItemEnd(const QString &sceneName)
{
    if (PlaylistInstance *inst = findInstanceBySceneName(sceneName)) {
        inst->suppressNextAutoAdvance = true;
    }
}

void PlaylistController::play(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || isPlaylistLockedByLicense(inst->sceneName)) {
        return;
    }

    if (inst->playing && !inst->paused) {
        return;
    }

    if (inst->paused &&
        inst->currentIndex >= 0 &&
        inst->currentIndex < static_cast<int>(inst->items.size()) &&
        inst->items[static_cast<size_t>(inst->currentIndex)].enabled) {
        inst->paused = false;
        const PlaylistItem &item = inst->items[static_cast<size_t>(inst->currentIndex)];
        if (item.mediaType == PlaylistMediaType::Image) {
            inst->imageElapsedTimer.restart();
        } else {
            const OBSWeakSource &activeWeak = (inst->activeSlot == 1) ? inst->ffmpegBWeak : inst->ffmpegWeak;
            OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(activeWeak);
            if (ffmpegSrc) {
                obs_source_media_play_pause(ffmpegSrc.Get(), false);
            }
        }
        syncTickTimerState();
        emit playbackProgressChanged(inst->sceneName, inst->currentMs, inst->durationMs, true);
        emit playlistChanged(inst->sceneName);
        return;
    }

    int startIdx = inst->currentIndex;
    if (startIdx < 0 ||
        startIdx >= static_cast<int>(inst->items.size()) ||
        !inst->items[static_cast<size_t>(startIdx)].enabled) {
        startIdx = firstEnabledIndex(*inst);
    }
    if (startIdx >= 0) {
        loadAndStartItem(*inst, startIdx, static_cast<int>(inst->items.size()));
    }
}

void PlaylistController::pause(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || !inst->playing || inst->paused) {
        return;
    }
    if (inst->currentIndex < 0 || inst->currentIndex >= static_cast<int>(inst->items.size())) {
        return;
    }

    if (inst->crossfadeActive) {
        finishCrossfade(*inst, true);
    }
    const PlaylistItem &item = inst->items[static_cast<size_t>(inst->currentIndex)];
    inst->paused = true;

    if (item.mediaType == PlaylistMediaType::Image) {
        inst->imagePausedAccumMs = std::clamp<qint64>(
            inst->imagePausedAccumMs + inst->imageElapsedTimer.elapsed(),
            0,
            inst->durationMs);
        inst->currentMs = inst->imagePausedAccumMs;
    } else {
        const OBSWeakSource &activeWeak = (inst->activeSlot == 1) ? inst->ffmpegBWeak : inst->ffmpegWeak;
        OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(activeWeak);
        if (ffmpegSrc) {
            obs_source_media_play_pause(ffmpegSrc.Get(), true);
        }
    }

    syncTickTimerState();
    emit playbackProgressChanged(inst->sceneName, inst->currentMs, inst->durationMs, false);
    emit playlistChanged(inst->sceneName);
}

void PlaylistController::stop(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst) {
        return;
    }

    const int count = static_cast<int>(inst->items.size());
    if (inst->currentIndex < 0 ||
        inst->currentIndex >= count ||
        !inst->items[static_cast<size_t>(inst->currentIndex)].enabled) {
        inst->currentIndex = firstEnabledIndex(*inst);
    }
    cueCurrentItemAtStart(*inst);
}

void PlaylistController::togglePlayPause(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst) {
        return;
    }
    if (inst->playing && !inst->paused) {
        pause(sceneWeak);
    } else {
        play(sceneWeak);
    }
}

void PlaylistController::restartCurrentItem(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->items.empty()) {
        return;
    }

    const int count = static_cast<int>(inst->items.size());
    int targetIdx = (inst->currentIndex >= 0 &&
                     inst->currentIndex < count &&
                     inst->items[static_cast<size_t>(inst->currentIndex)].enabled)
        ? inst->currentIndex
        : firstEnabledIndex(*inst);
    if (targetIdx < 0) {
        return;
    }

    if (!inst->playing || inst->paused) {
        inst->currentIndex = targetIdx;
        cueCurrentItemAtStart(*inst);
        return;
    }

    const PlaylistItem &item = inst->items[static_cast<size_t>(targetIdx)];
    if (inst->currentIndex == targetIdx &&
        obs_inputswitcher::isSafeRegularMediaFile(item.filePath)) {
        if (item.mediaType == PlaylistMediaType::Image) {
            inst->paused = false;
            inst->currentMs = 0;
            inst->imagePausedAccumMs = 0;
            inst->durationMs = static_cast<qint64>(std::clamp(item.imageDurationSec, 1, 3600)) * 1000LL;
            inst->imageElapsedTimer.restart();
            syncTickTimerState();
            emit playbackProgressChanged(inst->sceneName, 0, inst->durationMs, true);
            emit playlistChanged(inst->sceneName);
            return;
        }

        const OBSWeakSource &activeWeak = (inst->activeSlot == 1) ? inst->ffmpegBWeak : inst->ffmpegWeak;
        OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(activeWeak);
        if (ffmpegSrc) {
            OBSDataAutoRelease settings = obs_source_get_settings(ffmpegSrc.Get());
            const char *curLocal = settings ? obs_data_get_string(settings, "local_file") : nullptr;
            const QString curLocalStr = curLocal ? QString::fromUtf8(curLocal) : QString();
            if (curLocalStr == item.filePath) {
                ++inst->generation;
                if (inst->signalCtx) {
                    inst->signalCtx->generation.store(inst->generation, std::memory_order_release);
                }
                if (inst->signalCtxB) {
                    inst->signalCtxB->generation.store(inst->generation, std::memory_order_release);
                }
                inst->startedConfirm = false;
                inst->paused = false;
                inst->currentMs = 0;
                obs_source_media_restart(ffmpegSrc.Get());
                syncTickTimerState();
                emit playbackProgressChanged(inst->sceneName, 0, inst->durationMs, true);
                emit playlistChanged(inst->sceneName);
                return;
            }
        }
    }

    loadAndStartItem(*inst, targetIdx, count);
}

void PlaylistController::nextItem(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->items.empty() || isPlaylistLockedByLicense(inst->sceneName)) {
        return;
    }
    const int nextIdx = findNextEnabledIndex(*inst, inst->currentIndex, true);
    if (nextIdx >= 0) {
        if (inst->playing && !inst->paused) {
            loadAndStartItem(*inst, nextIdx, static_cast<int>(inst->items.size()));
        } else {
            inst->currentIndex = nextIdx;
            cueCurrentItemAtStart(*inst);
        }
    }
}

void PlaylistController::previousItem(const OBSWeakSource &sceneWeak)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || inst->items.empty() || isPlaylistLockedByLicense(inst->sceneName)) {
        return;
    }
    const int prevIdx = findPrevEnabledIndex(*inst, inst->currentIndex, true);
    if (prevIdx >= 0) {
        if (inst->playing && !inst->paused) {
            loadAndStartItem(*inst, prevIdx, static_cast<int>(inst->items.size()));
        } else {
            inst->currentIndex = prevIdx;
            cueCurrentItemAtStart(*inst);
        }
    }
}

void PlaylistController::playItemAt(const OBSWeakSource &sceneWeak, int index)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || index < 0 || index >= static_cast<int>(inst->items.size()) ||
        isPlaylistLockedByLicense(inst->sceneName)) {
        return;
    }
    if (!inst->items[static_cast<size_t>(index)].enabled) {
        inst->items[static_cast<size_t>(index)].enabled = true;
    }
    loadAndStartItem(*inst, index, static_cast<int>(inst->items.size()));
}

void PlaylistController::selectItemAt(const OBSWeakSource &sceneWeak, int index, bool enableIfDisabled)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || index < 0 || index >= static_cast<int>(inst->items.size())) {
        return;
    }
    if (inst->playing && !inst->paused) {
        return;
    }
    PlaylistItem &item = inst->items[static_cast<size_t>(index)];
    if (!item.enabled) {
        if (!enableIfDisabled) {
            return;
        }
        item.enabled = true;
    }
    inst->currentIndex = index;
    cueCurrentItemAtStart(*inst);
}

void PlaylistController::seekMs(const OBSWeakSource &sceneWeak, qint64 positionMs)
{
    PlaylistInstance *inst = findInstanceByWeak(sceneWeak);
    if (!inst || !inst->playing) {
        return;
    }
    if (inst->currentIndex < 0 || inst->currentIndex >= static_cast<int>(inst->items.size())) {
        return;
    }

    const qint64 clamped = std::clamp<qint64>(positionMs, 0, std::max<qint64>(0, inst->durationMs));
    const PlaylistItem &item = inst->items[static_cast<size_t>(inst->currentIndex)];
    if (item.mediaType == PlaylistMediaType::Image) {
        inst->imagePausedAccumMs = clamped;
        if (!inst->paused) {
            inst->imageElapsedTimer.restart();
        }
        inst->currentMs = clamped;
        emit playbackProgressChanged(inst->sceneName, clamped, inst->durationMs, !inst->paused);
        return;
    }

    const OBSWeakSource &activeWeak = (inst->activeSlot == 1) ? inst->ffmpegBWeak : inst->ffmpegWeak;
    OBSSourceAutoRelease ffmpegSrc = OBSGetStrongRef(activeWeak);
    if (ffmpegSrc) {
        obs_source_media_set_time(ffmpegSrc.Get(), clamped);
        inst->currentMs = clamped;
        emit playbackProgressChanged(inst->sceneName, clamped, inst->durationMs, !inst->paused);
    }
}

void PlaylistController::saveToObsData(obs_data_t *rootObj) const
{
    if (!rootObj) {
        return;
    }
    OBSDataAutoRelease playlistsObj = obs_data_create();
    for (const auto &pair : playlists_) {
        const PlaylistInstance *inst = pair.second.get();
        if (!inst) {
            continue;
        }
        OBSDataAutoRelease plObj = obs_data_create();
        writePlaylistFieldsToObsData(plObj.Get(),
                                     inst->currentIndex,
                                     inst->autoplayOnProgram,
                                     inst->autoAdvance,
                                     inst->loopPlaylist,
                                     inst->stopOnLeaveProgram,
                                     inst->restartOnLeaveProgram,
                                     inst->transitionMode,
                                     inst->transitionDurationMs,
                                     inst->items);

        const QByteArray keyUtf8 = inst->sceneName.toUtf8();
        obs_data_set_obj(playlistsObj, keyUtf8.constData(), plObj);
    }
    obs_data_set_obj(rootObj, "playlists", playlistsObj);
}

std::vector<SerializedPlaylistData> PlaylistController::parseFromObsData(obs_data_t *rootObj)
{
    std::vector<SerializedPlaylistData> result;
    if (!rootObj) {
        return result;
    }
    OBSDataAutoRelease playlistsObj = obs_data_get_obj(rootObj, "playlists");
    if (!playlistsObj) {
        return result;
    }

    size_t loadedCount = 0;
    for (obs_inputswitcher::ObsDataItemGuard entry(obs_data_first(playlistsObj));
         entry && loadedCount < static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems);
         entry.next()) {
        const char *sceneKey = obs_data_item_get_name(entry.get());
        OBSDataAutoRelease plObj = obs_data_item_get_obj(entry.get());
        if (!sceneKey || !*sceneKey || !plObj) {
            continue;
        }
        result.push_back(readPlaylistFieldsFromObsData(QString::fromUtf8(sceneKey), plObj.Get()));
        ++loadedCount;
    }
    return result;
}

void PlaylistController::applyLoadedPlaylists(const std::vector<SerializedPlaylistData> &loaded)
{
    clearAll();
    for (const SerializedPlaylistData &srcData : loaded) {
        auto inst = std::make_unique<PlaylistInstance>();
        inst->instanceId = ++nextInstanceId_;
        inst->sceneName = srcData.sceneName;
        inst->items = srcData.items;
        inst->autoplayOnProgram = srcData.autoplayOnProgram;
        inst->autoAdvance = srcData.autoAdvance;
        inst->loopPlaylist = srcData.loopPlaylist;
        inst->stopOnLeaveProgram = srcData.stopOnLeaveProgram;
        inst->restartOnLeaveProgram = srcData.restartOnLeaveProgram;
        inst->transitionMode = srcData.transitionMode;
        inst->transitionDurationMs = srcData.transitionDurationMs;
        if (!inst->items.empty()) {
            if (srcData.currentIndex >= 0 &&
                srcData.currentIndex < static_cast<int>(inst->items.size()) &&
                inst->items[static_cast<size_t>(srcData.currentIndex)].enabled) {
                inst->currentIndex = srcData.currentIndex;
            } else {
                inst->currentIndex = firstEnabledIndex(*inst);
            }
        }
        playlists_.emplace(inst->sceneName, std::move(inst));
    }
    rebindAllScenes();
}

void PlaylistController::onMediaPlaySignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("PlaylistController::onMediaPlaySignal", [&]() {
        (void)cd;
        auto *ctx = static_cast<MediaSignalContext *>(data);
        if (!ctx || !ctx->controller || ctx->controller->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        PlaylistController *ctrl = ctx->controller;
        const uint64_t instId = ctx->instanceId;
        const int slot = ctx->slot;
        const uint64_t expectedGen = ctx->generation.load(std::memory_order_acquire);
        QPointer<PlaylistController> guard(ctrl);
        QMetaObject::invokeMethod(
            ctrl,
            [guard, instId, slot, expectedGen]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                if (PlaylistInstance *inst = guard->findInstanceById(instId)) {
                    if (inst->activeSlot == slot && inst->generation == expectedGen) {
                        inst->startedConfirm = true;
                    }
                }
            },
            Qt::QueuedConnection);
    });
}

void PlaylistController::onMediaStartedSignal(void *data, calldata_t *cd)
{
    onMediaPlaySignal(data, cd);
}

void PlaylistController::onMediaPauseSignal(void *data, calldata_t *cd)
{
    (void)data;
    (void)cd;
}

void PlaylistController::onMediaStoppedSignal(void *data, calldata_t *cd)
{
    (void)data;
    (void)cd;
}

void PlaylistController::onMediaEndedSignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("PlaylistController::onMediaEndedSignal", [&]() {
        (void)cd;
        auto *ctx = static_cast<MediaSignalContext *>(data);
        if (!ctx || !ctx->controller || ctx->controller->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        PlaylistController *ctrl = ctx->controller;
        const uint64_t instId = ctx->instanceId;
        const int slot = ctx->slot;
        const uint64_t expectedGen = ctx->generation.load(std::memory_order_acquire);
        QPointer<PlaylistController> guard(ctrl);
        QMetaObject::invokeMethod(
            ctrl,
            [guard, instId, slot, expectedGen]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                PlaylistInstance *inst = guard->findInstanceById(instId);
                if (!inst || inst->activeSlot != slot || inst->generation != expectedGen ||
                    !inst->playing || inst->paused || !inst->startedConfirm) {
                    return;
                }
                if (inst->currentIndex >= 0 &&
                    inst->currentIndex < static_cast<int>(inst->items.size()) &&
                    inst->items[static_cast<size_t>(inst->currentIndex)].mediaType != PlaylistMediaType::Image) {
                    guard->handleItemFinished(*inst);
                }
            },
            Qt::QueuedConnection);
    });
}
