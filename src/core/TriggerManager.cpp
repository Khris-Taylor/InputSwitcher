#include "core/TriggerManager.hpp"

#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/InputLayerManager.hpp"
#include "core/InputManager.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/MultistreamManager.hpp"
#include "core/PlaylistController.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"
#include "core/VerticalProgramManager.hpp"
#include "core/VideoOutputManager.hpp"
#include "ui/CenterTransitionPanel.hpp"

#include <QByteArray>
#include <QCryptographicHash>
#include <QDateTime>
#include <QMetaObject>
#include <QSettings>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <queue>
#include <utility>

#include <util/base.h>
#include <obs-frontend-api.h>

namespace {

namespace i18n = obs_inputswitcher::i18n;

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kSaveRootKey = "inputswitcher_triggers_v1";
constexpr int kSaveDebounceMs = 400;

bool checkTriggerEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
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

TriggerManager *s_activeTriggerManager = nullptr;
bool s_earlySaveRegistered = false;
QByteArray s_pendingTriggersLoadedJson;

QString currentObsCollectionName()
{
    char *raw = obs_frontend_get_current_scene_collection();
    const QString name = raw ? QString::fromUtf8(raw) : QStringLiteral("default");
    if (raw) {
        bfree(raw);
    }
    return name;
}

QString currentObsCollectionKey()
{
    return obs_inputswitcher::hashCollectionKeySha256(currentObsCollectionName());
}

QString legacyObsCollectionKeySha1()
{
    const QByteArray digest =
        QCryptographicHash::hash(currentObsCollectionName().toUtf8(), QCryptographicHash::Sha1).toHex();
    return QString::fromLatin1(digest);
}

bool isValidTriggerActionKind(int64_t raw) noexcept
{
    switch (static_cast<TriggerActionKind>(raw)) {
    case TriggerActionKind::CutToTarget:
    case TriggerActionKind::FadeToTarget:
    case TriggerActionKind::MergeToTarget:
    case TriggerActionKind::ReturnToPreviousPgmCut:
    case TriggerActionKind::ReturnToPreviousPgmFade:
    case TriggerActionKind::SendToPreview:
    case TriggerActionKind::QuickPlayInput:
    case TriggerActionKind::DskOnAir:
    case TriggerActionKind::DskOffAir:
    case TriggerActionKind::DskToggle:
    case TriggerActionKind::DskClearAll:
    case TriggerActionKind::DskAssignInput:
    case TriggerActionKind::AudioMuteInput:
    case TriggerActionKind::AudioUnmuteInput:
    case TriggerActionKind::AudioToggleMuteInput:
    case TriggerActionKind::AudioVolumeFadeInput:
    case TriggerActionKind::AudioBusMute:
    case TriggerActionKind::AudioRouteInputToBus:
    case TriggerActionKind::AudioSetAfv:
    case TriggerActionKind::MediaPlay:
    case TriggerActionKind::MediaPause:
    case TriggerActionKind::MediaRestart:
    case TriggerActionKind::MediaCueFirstFrame:
    case TriggerActionKind::MediaSetLoop:
    case TriggerActionKind::PlaylistNextItem:
    case TriggerActionKind::PlaylistPrevItem:
    case TriggerActionKind::PlaylistJumpToItem:
    case TriggerActionKind::LayerSetVisible:
    case TriggerActionKind::LayerSetSource:
    case TriggerActionKind::TriggerSetInputEnabled:
    case TriggerActionKind::TriggerResetInputCounts:
    case TriggerActionKind::VideoOutputSetSource:
    case TriggerActionKind::VideoOutputSetDsk:
    case TriggerActionKind::ObsSetRecording:
    case TriggerActionKind::ObsSetStreaming:
    case TriggerActionKind::MultistreamStartAll:
    case TriggerActionKind::MultistreamStopAll:
    case TriggerActionKind::MultistreamSetTarget:
    case TriggerActionKind::VerticalSetRecording:
    case TriggerActionKind::VerticalSetOverlay:
    case TriggerActionKind::VerticalSetFraming:
    case TriggerActionKind::VerticalSetSourceMode:
        return true;
    default:
        return false;
    }
}

bool isSceneSwitchingAction(TriggerActionKind kind)
{
    switch (kind) {
    case TriggerActionKind::CutToTarget:
    case TriggerActionKind::FadeToTarget:
    case TriggerActionKind::MergeToTarget:
    case TriggerActionKind::ReturnToPreviousPgmCut:
    case TriggerActionKind::ReturnToPreviousPgmFade:
    case TriggerActionKind::SendToPreview:
        return true;
    default:
        return false;
    }
}

QString resolveSourceName(obs_source_t *src)
{
    if (!src) {
        return {};
    }
    const char *raw = obs_source_get_name(src);
    return (raw && *raw) ? QString::fromUtf8(raw) : QString();
}

void collectMediaSourcesRecursive(obs_scene_t *scene,
                                  std::vector<OBSSource> &out,
                                  int depth = 0)
{
    if (!scene || depth > 3) {
        return;
    }
    struct Ctx {
        std::vector<OBSSource> *out;
        int depth;
    } ctx{&out, depth};

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("TriggerManager::collectMediaSourcesRecursive", true, [&]() {
            auto *c = static_cast<Ctx *>(param);
            if (!item) {
                return true;
            }
            if (obs_sceneitem_is_group(item)) {
                if (obs_scene_t *grp = obs_sceneitem_group_get_scene(item)) {
                    collectMediaSourcesRecursive(grp, *c->out, c->depth + 1);
                }
                return true;
            }
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            if (obs_scene_t *nested = obs_scene_from_source(src)) {
                collectMediaSourcesRecursive(nested, *c->out, c->depth + 1);
                return true;
            }
            if ((obs_source_get_output_flags(src) & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0) {
                const bool exists = std::any_of(c->out->cbegin(), c->out->cend(),
                                                [src](const OBSSource &s) { return s.Get() == src; });
                if (!exists) {
                    c->out->emplace_back(src);
                }
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, enumCb, &ctx);
}

void collectAudioSourcesRecursive(obs_scene_t *scene,
                                  std::vector<OBSSource> &out,
                                  int depth = 0)
{
    if (!scene || depth > 3) {
        return;
    }
    struct Ctx {
        std::vector<OBSSource> *out;
        int depth;
    } ctx{&out, depth};

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("TriggerManager::collectAudioSourcesRecursive", true, [&]() {
            auto *c = static_cast<Ctx *>(param);
            if (!item || !obs_sceneitem_visible(item)) {
                return true;
            }
            if (obs_sceneitem_is_group(item)) {
                if (obs_scene_t *grp = obs_sceneitem_group_get_scene(item)) {
                    collectAudioSourcesRecursive(grp, *c->out, c->depth + 1);
                }
                return true;
            }
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            if (obs_scene_t *nested = obs_scene_from_source(src)) {
                collectAudioSourcesRecursive(nested, *c->out, c->depth + 1);
                return true;
            }
            if ((obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO) != 0) {
                const bool exists = std::any_of(c->out->cbegin(), c->out->cend(),
                                                [src](const OBSSource &s) { return s.Get() == src; });
                if (!exists) {
                    c->out->emplace_back(src);
                }
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, enumCb, &ctx);
}

std::vector<OBSSource> findMediaSourcesForScene(obs_source_t *sceneSrc)
{
    std::vector<OBSSource> out;
    if (!sceneSrc) {
        return out;
    }
    if (obs_scene_t *scene = obs_scene_from_source(sceneSrc)) {
        collectMediaSourcesRecursive(scene, out);
    } else if ((obs_source_get_output_flags(sceneSrc) & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0) {
        out.emplace_back(sceneSrc);
    }
    return out;
}

std::vector<OBSSource> findAudioSourcesForScene(obs_source_t *sceneSrc)
{
    std::vector<OBSSource> out;
    if (!sceneSrc) {
        return out;
    }
    if (obs_scene_t *scene = obs_scene_from_source(sceneSrc)) {
        collectAudioSourcesRecursive(scene, out);
    } else if ((obs_source_get_output_flags(sceneSrc) & OBS_SOURCE_AUDIO) != 0) {
        out.emplace_back(sceneSrc);
    }
    return out;
}

float dbToLinear(double db)
{
    if (!std::isfinite(db) || db <= -59.5) {
        return 0.0f;
    }
    return std::clamp(std::pow(10.0f, static_cast<float>(db) / 20.0f), 0.0f, 1.0f);
}

float linearToDb(float linear)
{
    if (!std::isfinite(linear) || linear <= 1e-4f) {
        return -60.0f;
    }
    const float db = 20.0f * std::log10(linear);
    return std::isfinite(db) ? std::clamp(db, -60.0f, 0.0f) : -60.0f;
}

bool actionTransitionsAwayFromPgm(TriggerActionKind kind)
{
    switch (kind) {
    case TriggerActionKind::CutToTarget:
    case TriggerActionKind::FadeToTarget:
    case TriggerActionKind::MergeToTarget:
    case TriggerActionKind::ReturnToPreviousPgmCut:
    case TriggerActionKind::ReturnToPreviousPgmFade:
    case TriggerActionKind::QuickPlayInput:
        return true;
    default:
        return false;
    }
}

bool isProgramScopedEvent(TriggerEventKind kind)
{
    switch (kind) {
    case TriggerEventKind::OnProgramIn:
    case TriggerEventKind::OnTransitionIn:
    case TriggerEventKind::OnProgramDuration:
        return true;
    default:
        return false;
    }
}

void writeRuleToObsData(obs_data_t *obj, const TriggerRule &r)
{
    if (!obj) {
        return;
    }
    const QByteArray idUtf8 = r.id.toUtf8();
    const QByteArray srcUtf8 = r.sourceSceneName.toUtf8();
    const QByteArray itemIdUtf8 = r.playlistItemId.toUtf8();
    const QByteArray itemNameUtf8 = r.playlistItemName.toUtf8();
    const QByteArray condSceneUtf8 = r.conditionSceneName.toUtf8();
    const QByteArray targetUtf8 = r.targetSceneName.toUtf8();
    const QByteArray secondaryUtf8 = r.actionSecondaryName.toUtf8();

    obs_data_set_string(obj, "id", idUtf8.constData());
    obs_data_set_string(obj, "source_scene", srcUtf8.constData());
    obs_data_set_bool(obj, "enabled", r.enabled);
    obs_data_set_int(obj, "event_kind", static_cast<int>(r.eventKind));
    obs_data_set_int(obj, "playlist_scope", static_cast<int>(r.playlistScope));
    obs_data_set_string(obj, "playlist_item_id", itemIdUtf8.constData());
    obs_data_set_string(obj, "playlist_item_name", itemNameUtf8.constData());
    obs_data_set_int(obj, "time_param_ms", r.timeParamMs);
    obs_data_set_double(obj, "audio_threshold_db", r.audioThresholdDb);
    obs_data_set_int(obj, "audio_hold_ms", r.audioHoldMs);
    obs_data_set_int(obj, "delay_ms", r.delayMs);
    obs_data_set_bool(obj, "cancel_delay_on_leave_pgm", r.cancelDelayOnLeavePgm);
    obs_data_set_int(obj, "max_activations", r.maxActivations);
    obs_data_set_int(obj, "activation_count", r.activationCount);

    // Mantém campos legados sincronizados com a 1ª condição para retrocompatibilidade
    const TriggerConditionKind legacyKind = !r.conditions.empty()
        ? r.conditions.front().kind
        : r.conditionKind;
    const QString legacyScene = !r.conditions.empty()
        ? r.conditions.front().sceneName
        : r.conditionSceneName;
    const int legacySlot = !r.conditions.empty()
        ? r.conditions.front().slot
        : r.conditionSlot;
    const QByteArray legacyCondSceneUtf8 = legacyScene.toUtf8();
    obs_data_set_int(obj, "condition_kind", static_cast<int>(legacyKind));
    obs_data_set_string(obj, "condition_scene", legacyCondSceneUtf8.constData());
    obs_data_set_int(obj, "condition_slot", legacySlot);

    OBSDataArrayAutoRelease condArr = obs_data_array_create();
    const size_t maxConds = static_cast<size_t>(TriggerManager::kMaxConditionsPerRule);
    for (size_t i = 0; i < r.conditions.size() && i < maxConds; ++i) {
        const TriggerConditionItem &c = r.conditions[i];
        if (c.kind == TriggerConditionKind::None) {
            continue;
        }
        OBSDataAutoRelease cObj = obs_data_create();
        const QByteArray cSceneUtf8 = c.sceneName.toUtf8();
        obs_data_set_int(cObj.Get(), "join_op", static_cast<int>(c.joinOp));
        obs_data_set_int(cObj.Get(), "kind", static_cast<int>(c.kind));
        obs_data_set_string(cObj.Get(), "scene", cSceneUtf8.constData());
        obs_data_set_int(cObj.Get(), "slot", c.slot);
        obs_data_array_push_back(condArr.Get(), cObj.Get());
    }
    obs_data_set_array(obj, "conditions", condArr.Get());
    Q_UNUSED(condSceneUtf8);
    obs_data_set_int(obj, "action_kind", static_cast<int>(r.actionKind));
    obs_data_set_string(obj, "target_scene", targetUtf8.constData());
    obs_data_set_int(obj, "action_slot", r.actionSlot);
    obs_data_set_int(obj, "action_sub_slot", r.actionSubSlot);
    obs_data_set_int(obj, "action_mode", r.actionMode);
    obs_data_set_int(obj, "action_duration_ms", r.actionDurationMs);
    obs_data_set_double(obj, "action_value_db", r.actionValueDb);
    obs_data_set_string(obj, "action_secondary", secondaryUtf8.constData());
    obs_data_set_bool(obj, "allow_loop", r.allowLoop);
}

TriggerRule readRuleFromObsData(obs_data_t *obj)
{
    TriggerRule r;
    if (!obj) {
        return r;
    }
    r.id = obs_inputswitcher::sanitizeDisplayName(QString::fromUtf8(obs_data_get_string(obj, "id")), 64);
    if (r.id.isEmpty()) {
        r.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    r.sourceSceneName = QString::fromUtf8(obs_data_get_string(obj, "source_scene"));
    r.enabled = obs_data_has_user_value(obj, "enabled") ? obs_data_get_bool(obj, "enabled") : true;
    r.eventKind = obs_inputswitcher::safeEnumFromInt(
        obs_data_get_int(obj, "event_kind"),
        TriggerEventKind::OnProgramIn,
        TriggerEventKind::OnAudioBelowDb,
        TriggerEventKind::OnMediaEnded);
    r.playlistScope = obs_inputswitcher::safeEnumFromInt(
        obs_data_get_int(obj, "playlist_scope"),
        PlaylistTriggerScope::AnyItem,
        PlaylistTriggerScope::LastItemOnly,
        PlaylistTriggerScope::AnyItem);
    r.playlistItemId = obs_inputswitcher::sanitizeDisplayName(
        QString::fromUtf8(obs_data_get_string(obj, "playlist_item_id")), 64);
    r.playlistItemName = obs_inputswitcher::sanitizeDisplayName(
        QString::fromUtf8(obs_data_get_string(obj, "playlist_item_name")));
    r.timeParamMs = obs_data_has_user_value(obj, "time_param_ms")
        ? obs_inputswitcher::safeClampInt64ToInt(
              obs_data_get_int(obj, "time_param_ms"), 0, obs_inputswitcher::kMaxTriggerTimeParamMs)
        : 5000;
    const double rawThreshDb = obs_data_has_user_value(obj, "audio_threshold_db")
        ? obs_data_get_double(obj, "audio_threshold_db")
        : -24.0;
    r.audioThresholdDb = obs_inputswitcher::safeFiniteClamp(rawThreshDb, -96.0, 0.0, -24.0);
    r.audioHoldMs = obs_data_has_user_value(obj, "audio_hold_ms")
        ? obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(obj, "audio_hold_ms"), 0, 60000)
        : 350;
    r.delayMs = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "delay_ms"), 0, obs_inputswitcher::kMaxTriggerDelayMs);
    r.cancelDelayOnLeavePgm = obs_data_has_user_value(obj, "cancel_delay_on_leave_pgm")
        ? obs_data_get_bool(obj, "cancel_delay_on_leave_pgm")
        : false;
    r.maxActivations = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "max_activations"), 0, 1000000);
    r.activationCount = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "activation_count"), 0, 1000000);
    r.conditionKind = obs_inputswitcher::safeEnumFromInt(
        obs_data_get_int(obj, "condition_kind"),
        TriggerConditionKind::None,
        TriggerConditionKind::IfVerticalOverlayInactive,
        TriggerConditionKind::None);
    r.conditionSceneName = QString::fromUtf8(obs_data_get_string(obj, "condition_scene"));
    r.conditionSlot = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "condition_slot"), 0, 3);

    r.conditions.clear();
    OBSDataArrayAutoRelease condArr = obs_data_get_array(obj, "conditions");
    if (condArr) {
        const size_t count = obs_inputswitcher::safeClampCount(
            obs_data_array_count(condArr.Get()),
            static_cast<size_t>(TriggerManager::kMaxConditionsPerRule));
        r.conditions.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            OBSDataAutoRelease cObj = obs_data_array_item(condArr.Get(), i);
            if (!cObj) {
                continue;
            }
            const TriggerConditionKind cKind = obs_inputswitcher::safeEnumFromInt(
                obs_data_get_int(cObj.Get(), "kind"),
                TriggerConditionKind::None,
                TriggerConditionKind::IfVerticalOverlayInactive,
                TriggerConditionKind::None);
            if (cKind == TriggerConditionKind::None) {
                continue;
            }
            TriggerConditionItem item;
            item.joinOp = obs_inputswitcher::safeEnumFromInt(
                obs_data_get_int(cObj.Get(), "join_op"),
                TriggerConditionJoin::And,
                TriggerConditionJoin::Or,
                TriggerConditionJoin::And);
            item.kind = cKind;
            item.sceneName = QString::fromUtf8(obs_data_get_string(cObj.Get(), "scene"));
            item.slot = obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(cObj.Get(), "slot"), 0, 3);
            r.conditions.push_back(std::move(item));
        }
    }
    if (r.conditions.empty() && r.conditionKind != TriggerConditionKind::None) {
        TriggerConditionItem migrated;
        migrated.joinOp = TriggerConditionJoin::And;
        migrated.kind = r.conditionKind;
        migrated.sceneName = r.conditionSceneName;
        migrated.slot = r.conditionSlot;
        r.conditions.push_back(std::move(migrated));
    } else if (!r.conditions.empty()) {
        r.conditionKind = r.conditions.front().kind;
        r.conditionSceneName = r.conditions.front().sceneName;
        r.conditionSlot = r.conditions.front().slot;
    }
    const int64_t rawAction = obs_data_get_int(obj, "action_kind");
    r.actionKind = isValidTriggerActionKind(rawAction)
        ? static_cast<TriggerActionKind>(rawAction)
        : TriggerActionKind::CutToTarget;
    r.targetSceneName = QString::fromUtf8(obs_data_get_string(obj, "target_scene"));
    r.actionSlot = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "action_slot"), 0, obs_inputswitcher::kMaxPlaylistItems);
    r.actionSubSlot = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "action_sub_slot"), 0, 64);
    r.actionMode = obs_data_has_user_value(obj, "action_mode")
        ? obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(obj, "action_mode"), 0, 2)
        : 1;
    r.actionDurationMs = obs_data_has_user_value(obj, "action_duration_ms")
        ? obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(obj, "action_duration_ms"), 0, 30000)
        : 500;
    const double rawActionDb = obs_data_has_user_value(obj, "action_value_db")
        ? obs_data_get_double(obj, "action_value_db")
        : -20.0;
    r.actionValueDb = obs_inputswitcher::safeFiniteClamp(rawActionDb, -60.0, 0.0, -20.0);
    r.actionSecondaryName = QString::fromUtf8(obs_data_get_string(obj, "action_secondary"));
    r.allowLoop = obs_data_has_user_value(obj, "allow_loop")
        ? obs_data_get_bool(obj, "allow_loop")
        : false;
    return r;
}

} // namespace

void TriggerManager::registerEarlySaveCallback()
{
    if (!s_earlySaveRegistered) {
        obs_frontend_add_save_callback(&TriggerManager::onEarlySaveCallback, nullptr);
        s_earlySaveRegistered = true;
    }
}

void TriggerManager::unregisterEarlySaveCallback()
{
    if (s_earlySaveRegistered) {
        obs_frontend_remove_save_callback(&TriggerManager::onEarlySaveCallback, nullptr);
        s_earlySaveRegistered = false;
    }
    s_activeTriggerManager = nullptr;
    s_pendingTriggersLoadedJson.clear();
}

TriggerManager::TriggerManager(QObject *parent)
    : QObject(parent)
{
    monitorTimer_ = new QTimer(this);
    monitorTimer_->setInterval(100);
    connect(monitorTimer_, &QTimer::timeout, this, &TriggerManager::onMonitorTick);

    audioTimer_ = new QTimer(this);
    audioTimer_->setInterval(40);
    connect(audioTimer_, &QTimer::timeout, this, &TriggerManager::onAudioTick);

    volumeFadeTimer_ = new QTimer(this);
    volumeFadeTimer_->setInterval(33);
    connect(volumeFadeTimer_, &QTimer::timeout, this, &TriggerManager::onVolumeFadeTick);

    pgmFallbackTimer_ = new QTimer(this);
    pgmFallbackTimer_->setSingleShot(true);
    pgmFallbackTimer_->setInterval(120);
    connect(pgmFallbackTimer_, &QTimer::timeout, this, &TriggerManager::finalizeProgramTransition);

    saveDebounceTimer_ = new QTimer(this);
    saveDebounceTimer_->setSingleShot(true);
    saveDebounceTimer_->setInterval(kSaveDebounceMs);
    connect(saveDebounceTimer_, &QTimer::timeout, this, [this]() {
        flushPendingCollectionSave();
    });
}

TriggerManager::~TriggerManager()
{
    shutdown();
}

void TriggerManager::setInputManager(InputManager *inputManager)
{
    if (inputManager_ == inputManager) {
        return;
    }
    if (inputManager_) {
        disconnect(inputManager_, nullptr, this, nullptr);
        if (PlaylistController *pl = inputManager_->playlistController()) {
            disconnect(pl, nullptr, this, nullptr);
        }
    }

    inputManager_ = inputManager;

    if (inputManager_) {
        connect(inputManager_, &InputManager::inputsChanged, this, &TriggerManager::onInputsRefreshed);
        if (PlaylistController *pl = inputManager_->playlistController()) {
            connect(pl,
                    &PlaylistController::playbackProgressChanged,
                    this,
                    &TriggerManager::onPlaylistProgress);
            connect(pl,
                    &PlaylistController::playlistItemEnded,
                    this,
                    &TriggerManager::onPlaylistItemEnded);
            connect(pl,
                    &PlaylistController::playlistCompleted,
                    this,
                    &TriggerManager::onPlaylistCompleted);
        }
    }

    if (!shutDown_) {
        rebuildAudioMonitors();
        rebuildMediaEndSignals();
        syncMonitorTimers();
    }
}

void TriggerManager::setDskEngine(DskEngine *dskEngine)
{
    dskEngine_ = dskEngine;
}

void TriggerManager::setAudioBusManager(AudioBusManager *audioBusManager)
{
    audioBusManager_ = audioBusManager;
}

void TriggerManager::setVideoOutputManager(VideoOutputManager *videoOutputManager)
{
    videoOutputManager_ = videoOutputManager;
}

VideoOutputManager *TriggerManager::videoOutputManager() const
{
    return videoOutputManager_.data();
}

void TriggerManager::setMultistreamManager(MultistreamManager *multistreamManager)
{
    multistreamManager_ = multistreamManager;
}

MultistreamManager *TriggerManager::multistreamManager() const
{
    return multistreamManager_.data();
}

void TriggerManager::setVerticalProgramManager(VerticalProgramManager *verticalProgramManager)
{
    verticalProgramManager_ = verticalProgramManager;
}

VerticalProgramManager *TriggerManager::verticalProgramManager() const
{
    return verticalProgramManager_.data();
}

void TriggerManager::setCenterTransitionPanel(CenterTransitionPanel *panel)
{
    centerTransitionPanel_ = panel;
}

void TriggerManager::initialize()
{
    if (initialized_) {
        return;
    }
    shutDown_.store(false, std::memory_order_release);
    initialized_ = true;
    s_activeTriggerManager = this;

    registerEarlySaveCallback();
    obs_frontend_add_event_callback(&TriggerManager::onFrontendEvent, this);

    if (signal_handler_t *sh = obs_get_signal_handler()) {
        renameSignal_.Connect(sh, "source_rename", &TriggerManager::onSourceRenamed, this);
    }
    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this,
                &TriggerManager::onLicenseStateChanged, Qt::UniqueConnection);
    }

    if (!s_pendingTriggersLoadedJson.isEmpty()) {
        QString parseErr;
        OBSDataAutoRelease parsed = obs_inputswitcher::parseObsJsonBounded(
            s_pendingTriggersLoadedJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
        s_pendingTriggersLoadedJson.clear();
        if (parsed) {
            applyLoadedRootData(parsed.Get());
            loadedFromObsDataThisCollection_ = true;
        } else if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid pending triggers JSON: %s",
                 parseErr.toUtf8().constData());
        }
    }

    if (!loadedFromObsDataThisCollection_ && rules_.empty()) {
        loadCollectionStateFromSettings();
    }

    OBSSourceAutoRelease pgmSrc = obs_frontend_get_current_scene();
    OBSSourceAutoRelease pvwSrc = obs_frontend_get_current_preview_scene();
    currentProgramSceneName_ = resolveSourceName(pgmSrc.Get());
    currentPreviewSceneName_ = resolveSourceName(pvwSrc.Get());
    programStayTimer_.restart();

    rebuildAudioMonitors();
    rebuildMediaEndSignals();
    syncMonitorTimers();
    emit triggersChanged();
}

void TriggerManager::shutdown()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (saveDebounceTimer_) {
        saveDebounceTimer_->stop();
    }
    flushPendingCollectionSave();
    saveCollectionStateToSettings();
    shutDown_.store(true, std::memory_order_release);
    recentRuleFiresMs_.clear();
    ruleLoopBlockedUntilMs_.clear();
    recentGlobalFiresMs_.clear();
    globalLoopBlockedUntilMs_ = 0;
    clearCausalChain();

    if (s_activeTriggerManager == this) {
        s_activeTriggerManager = nullptr;
    }

    if (monitorTimer_) {
        monitorTimer_->stop();
    }
    if (audioTimer_) {
        audioTimer_->stop();
    }
    if (volumeFadeTimer_) {
        volumeFadeTimer_->stop();
    }
    if (pgmFallbackTimer_) {
        pgmFallbackTimer_->stop();
    }

    cancelAllPendingDelays();
    cancelAllVolumeFades();
    audioMonitorsByScene_.clear();
    mediaEndSignals_.clear();
    renameSignal_.Disconnect();

    if (initialized_) {
        obs_frontend_remove_event_callback(&TriggerManager::onFrontendEvent, this);
        initialized_ = false;
    }
}

void TriggerManager::setGlobalEnabled(bool enabled)
{
    if (globalEnabled_ == enabled) {
        return;
    }
    globalEnabled_ = enabled;
    if (!globalEnabled_) {
        cancelAllPendingDelays();
    }
    scheduleSaveCollectionState();
    rebuildAudioMonitors();
    syncMonitorTimers();
    emit triggersChanged();
}

bool TriggerManager::isInputTriggersEnabled(const QString &sceneName) const
{
    return !disabledInputs_.contains(sceneName);
}

void TriggerManager::setInputTriggersEnabled(const QString &sceneName, bool enabled)
{
    if (sceneName.isEmpty()) {
        return;
    }
    const bool cur = !disabledInputs_.contains(sceneName);
    if (cur == enabled) {
        return;
    }
    if (enabled) {
        disabledInputs_.remove(sceneName);
    } else {
        disabledInputs_.insert(sceneName);
        cancelPendingDelaysForScene(sceneName, false);
    }
    scheduleSaveCollectionState();
    rebuildAudioMonitors();
    syncMonitorTimers();
    emit triggersChanged();
}

std::vector<TriggerRule> TriggerManager::rulesForScene(const QString &sceneName) const
{
    std::vector<TriggerRule> out;
    for (const auto &r : rules_) {
        if (r.sourceSceneName == sceneName) {
            out.push_back(r);
        }
    }
    return out;
}

TriggerRule TriggerManager::ruleById(const QString &ruleId) const
{
    for (const auto &r : rules_) {
        if (r.id == ruleId) {
            return r;
        }
    }
    return TriggerRule{};
}

void TriggerManager::countSummaryForScene(const QString &sceneName,
                                           int &activeCount,
                                           int &exhaustedCount) const
{
    activeCount = 0;
    exhaustedCount = 0;
    const bool inputOn = isInputTriggersEnabled(sceneName);
    for (const auto &r : rules_) {
        if (r.sourceSceneName != sceneName || !r.enabled) {
            continue;
        }
        if (r.isExhausted()) {
            ++exhaustedCount;
        } else if (inputOn) {
            ++activeCount;
        }
    }
}

void TriggerManager::totalSummary(int &activeCount, int &exhaustedCount) const
{
    activeCount = 0;
    exhaustedCount = 0;
    for (const auto &r : rules_) {
        if (!r.enabled) {
            continue;
        }
        if (r.isExhausted()) {
            ++exhaustedCount;
        } else if (isInputTriggersEnabled(r.sourceSceneName)) {
            ++activeCount;
        }
    }
}

void TriggerManager::clearLogs()
{
    recentLogs_.clear();
    emit logsChanged();
}

int TriggerManager::maxAllowedRules() const
{
    return checkTriggerEntitlement(LicenseManager::currentGlobalProof())
               ? obs_inputswitcher::license_gate::kProTriggerRules
               : obs_inputswitcher::license_gate::kFreeTriggerRules;
}

bool TriggerManager::areConditionalsAllowedByLicense() const
{
    return checkTriggerEntitlement(LicenseManager::currentGlobalProof());
}

bool TriggerManager::canAddNewRule() const
{
    return static_cast<int>(rules_.size()) < maxAllowedRules();
}

bool TriggerManager::isRuleBlockedByLicense(const QString &ruleId) const
{
    const bool entitled = checkTriggerEntitlement(LicenseManager::currentGlobalProof());
    const int allowedCount = entitled ? obs_inputswitcher::license_gate::kProTriggerRules
                                      : obs_inputswitcher::license_gate::kFreeTriggerRules;
    const bool allowCond = entitled;
    for (size_t i = 0; i < rules_.size(); ++i) {
        if (rules_[i].id == ruleId) {
            if (static_cast<int>(i) >= allowedCount) {
                return true;
            }
            if (!allowCond && rules_[i].hasConditions()) {
                return true;
            }
            return false;
        }
    }
    return false;
}

QString TriggerManager::addRule(const TriggerRule &rule)
{
    if (!canAddNewRule()) {
        return {};
    }
    if (rule.hasConditions() && !areConditionalsAllowedByLicense()) {
        return {};
    }
    TriggerRule copy = rule;
    if (copy.id.isEmpty()) {
        copy.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    rules_.push_back(copy);
    scheduleSaveCollectionState();
    rebuildAudioMonitors();
    rebuildMediaEndSignals();
    syncMonitorTimers();
    emit triggersChanged();
    return copy.id;
}

void TriggerManager::updateRule(const TriggerRule &rule)
{
    const bool condAllowed = areConditionalsAllowedByLicense();
    for (auto &r : rules_) {
        if (r.id == rule.id) {
            const int prevCount = r.activationCount;
            const auto prevConds = r.conditions;
            const auto prevLegacyKind = r.conditionKind;
            const auto prevLegacyScene = r.conditionSceneName;
            const int prevLegacySlot = r.conditionSlot;
            r = rule;
            if (!condAllowed && r.hasConditions() && !prevConds.empty()) {
                // Keep saved conditions untouched while in Free if user edits other fields
            } else if (!condAllowed && r.hasConditions() && prevConds.empty() &&
                       prevLegacyKind == TriggerConditionKind::None) {
                r.conditions.clear();
                r.conditionKind = TriggerConditionKind::None;
                r.conditionSceneName.clear();
                r.conditionSlot = 0;
            } else if (!condAllowed && !r.hasConditions() && !prevConds.empty()) {
                // User explicitly cleared conditions in Free -> allow becoming simple rule
                Q_UNUSED(prevLegacyScene);
                Q_UNUSED(prevLegacySlot);
            }
            if (r.activationCount < 0) {
                r.activationCount = prevCount;
            }
            scheduleSaveCollectionState();
            rebuildAudioMonitors();
            rebuildMediaEndSignals();
            syncMonitorTimers();
            emit triggersChanged();
            return;
        }
    }
}

void TriggerManager::moveRule(const QString &draggedRuleId, const QString &targetRuleId, bool insertAfter)
{
    if (draggedRuleId.isEmpty() || targetRuleId.isEmpty() || draggedRuleId == targetRuleId) {
        return;
    }

    auto draggedIt = std::find_if(rules_.begin(), rules_.end(), [&](const TriggerRule &r) {
        return r.id == draggedRuleId;
    });
    const bool hasTarget = std::any_of(rules_.cbegin(), rules_.cend(), [&](const TriggerRule &r) {
        return r.id == targetRuleId;
    });
    if (draggedIt == rules_.end() || !hasTarget) {
        return;
    }

    TriggerRule moved = std::move(*draggedIt);
    rules_.erase(draggedIt);

    auto targetIt = std::find_if(rules_.begin(), rules_.end(), [&](const TriggerRule &r) {
        return r.id == targetRuleId;
    });
    if (targetIt == rules_.end()) {
        rules_.push_back(std::move(moved));
    } else {
        auto insertIt = insertAfter ? std::next(targetIt) : targetIt;
        rules_.insert(insertIt, std::move(moved));
    }

    scheduleSaveCollectionState();
    emit triggersChanged();
}

void TriggerManager::removeRule(const QString &ruleId)
{
    for (size_t i = 0; i < pendingDelays_.size();) {
        if (pendingDelays_[i].ruleId == ruleId) {
            if (pendingDelays_[i].timer) {
                pendingDelays_[i].timer->stop();
                pendingDelays_[i].timer->deleteLater();
            }
            pendingDelays_.erase(pendingDelays_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }

    const size_t before = rules_.size();
    rules_.erase(std::remove_if(rules_.begin(), rules_.end(),
                                [&ruleId](const TriggerRule &r) { return r.id == ruleId; }),
                 rules_.end());
    if (rules_.size() != before) {
        scheduleSaveCollectionState();
        rebuildAudioMonitors();
        rebuildMediaEndSignals();
        syncMonitorTimers();
        emit triggersChanged();
    }
}

void TriggerManager::removeRulesForScene(const QString &sceneName)
{
    cancelPendingDelaysForScene(sceneName, false);
    const size_t before = rules_.size();
    rules_.erase(std::remove_if(rules_.begin(), rules_.end(),
                                [&sceneName](const TriggerRule &r) { return r.sourceSceneName == sceneName; }),
                 rules_.end());
    disabledInputs_.remove(sceneName);
    if (rules_.size() != before) {
        scheduleSaveCollectionState();
        rebuildAudioMonitors();
        rebuildMediaEndSignals();
        syncMonitorTimers();
        emit triggersChanged();
    }
}

TriggerCycleInfo TriggerManager::detectCycleForRule(const QString &ruleId) const
{
    TriggerCycleInfo result;
    const TriggerRule *targetRule = nullptr;
    for (const auto &r : rules_) {
        if (r.id == ruleId) {
            targetRule = &r;
            break;
        }
    }
    if (!targetRule || !targetRule->enabled ||
        !isInputTriggersEnabled(targetRule->sourceSceneName) ||
        !isSceneSwitchingAction(targetRule->actionKind)) {
        return result;
    }

    struct Edge {
        QString toScene;
        QString ruleId;
        bool allowLoop = false;
    };
    QHash<QString, std::vector<Edge>> adj;
    QHash<QString, bool> allowById;
    std::vector<QString> forwardScenes;

    for (const auto &r : rules_) {
        if (!r.enabled || !isInputTriggersEnabled(r.sourceSceneName) ||
            !isSceneSwitchingAction(r.actionKind)) {
            continue;
        }
        allowById.insert(r.id, r.allowLoop);
        if (r.actionKind == TriggerActionKind::ReturnToPreviousPgmCut ||
            r.actionKind == TriggerActionKind::ReturnToPreviousPgmFade) {
            continue;
        }
        const QString dst = (r.targetSceneName == QLatin1String(kSelfSceneToken))
            ? r.sourceSceneName
            : r.targetSceneName;
        if (!r.sourceSceneName.isEmpty() && !dst.isEmpty()) {
            adj[r.sourceSceneName].push_back({dst, r.id, r.allowLoop});
            forwardScenes.push_back(r.sourceSceneName);
        }
    }

    // Adiciona arestas de retorno (Voltar ao Input Anterior) para cenas alcançáveis
    for (const auto &r : rules_) {
        if (!r.enabled || !isInputTriggersEnabled(r.sourceSceneName) || r.sourceSceneName.isEmpty()) {
            continue;
        }
        if (r.actionKind != TriggerActionKind::ReturnToPreviousPgmCut &&
            r.actionKind != TriggerActionKind::ReturnToPreviousPgmFade) {
            continue;
        }
        for (const QString &callerScene : forwardScenes) {
            if (callerScene == r.sourceSceneName) {
                continue;
            }
            const auto &edges = adj.value(callerScene);
            const bool leadsHere = std::any_of(edges.cbegin(), edges.cend(), [&](const Edge &e) {
                return e.toScene == r.sourceSceneName;
            });
            if (leadsHere) {
                adj[r.sourceSceneName].push_back({callerScene, r.id, r.allowLoop});
            }
        }
    }

    const QString &startScene = targetRule->sourceSceneName;
    const auto &outgoing = adj.value(startScene);
    for (const Edge &firstEdge : outgoing) {
        if (firstEdge.ruleId != ruleId) {
            continue;
        }
        if (firstEdge.toScene == startScene) {
            result.hasCycle = true;
            result.path = {startScene, startScene};
            result.ruleIds = {ruleId};
            result.allAllowed = targetRule->allowLoop;
            return result;
        }

        std::queue<QString> q;
        QHash<QString, std::pair<QString, QString>> parentMap; // node -> (prevNode, ruleId)
        QSet<QString> visited;
        visited.insert(firstEdge.toScene);
        parentMap.insert(firstEdge.toScene, {startScene, firstEdge.ruleId});
        q.push(firstEdge.toScene);

        bool found = false;
        while (!q.empty() && !found) {
            const QString cur = q.front();
            q.pop();
            for (const Edge &e : adj.value(cur)) {
                if (e.toScene == startScene) {
                    parentMap.insert(startScene, {cur, e.ruleId});
                    found = true;
                    break;
                }
                if (!visited.contains(e.toScene)) {
                    visited.insert(e.toScene);
                    parentMap.insert(e.toScene, {cur, e.ruleId});
                    q.push(e.toScene);
                }
            }
        }

        if (found) {
            QStringList revNodes{startScene};
            QStringList revRules;
            QString cursor = startScene;
            for (int guard = 0; guard < 32; ++guard) {
                const auto it = parentMap.constFind(cursor);
                if (it == parentMap.constEnd()) {
                    break;
                }
                revRules.append(it->second);
                revNodes.append(it->first);
                if (it->first == startScene) {
                    break;
                }
                cursor = it->first;
            }
            std::reverse(revNodes.begin(), revNodes.end());
            std::reverse(revRules.begin(), revRules.end());

            result.hasCycle = true;
            result.path = revNodes;
            result.ruleIds = revRules;
            result.allAllowed = !revRules.isEmpty() && std::all_of(
                revRules.cbegin(), revRules.cend(),
                [&](const QString &id) { return allowById.value(id, false); });
            return result;
        }
    }

    return result;
}

void TriggerManager::setCycleLoopAllowed(const QString &ruleId, bool allowed)
{
    const TriggerCycleInfo info = detectCycleForRule(ruleId);
    const QStringList targetIds = info.hasCycle ? info.ruleIds : QStringList{ruleId};
    QSet<QString> idSet(targetIds.cbegin(), targetIds.cend());

    bool changed = false;
    for (auto &r : rules_) {
        if (idSet.contains(r.id) && r.allowLoop != allowed) {
            r.allowLoop = allowed;
            changed = true;
        }
    }
    if (allowed) {
        for (const QString &id : targetIds) {
            ruleLoopBlockedUntilMs_.remove(id);
        }
        clearCausalChain();
    }
    if (changed || allowed) {
        scheduleSaveCollectionState();
        emit triggersChanged();
    }
}

void TriggerManager::resetRuleCount(const QString &ruleId)
{
    for (auto &r : rules_) {
        if (r.id == ruleId) {
            if (r.activationCount != 0) {
                r.activationCount = 0;
                scheduleSaveCollectionState();
                rebuildAudioMonitors();
                syncMonitorTimers();
                emit triggersChanged();
            }
            return;
        }
    }
}

void TriggerManager::resetInputCounts(const QString &sceneName)
{
    bool changed = false;
    for (auto &r : rules_) {
        if (r.sourceSceneName == sceneName && r.activationCount != 0) {
            r.activationCount = 0;
            changed = true;
        }
    }
    if (changed) {
        scheduleSaveCollectionState();
        rebuildAudioMonitors();
        syncMonitorTimers();
        emit triggersChanged();
    }
}

void TriggerManager::resetAllCounts()
{
    recentRuleFiresMs_.clear();
    ruleLoopBlockedUntilMs_.clear();
    recentGlobalFiresMs_.clear();
    globalLoopBlockedUntilMs_ = 0;
    clearCausalChain();

    bool changed = false;
    for (auto &r : rules_) {
        if (r.activationCount != 0) {
            r.activationCount = 0;
            changed = true;
        }
    }
    if (changed) {
        scheduleSaveCollectionState();
        rebuildAudioMonitors();
        syncMonitorTimers();
        emit triggersChanged();
    }
}

void TriggerManager::testRuleNow(const QString &ruleId)
{
    const TriggerRule r = ruleById(ruleId);
    if (r.id.isEmpty()) {
        return;
    }
    executeRuleAction(r, i18n::tr("Triggers.Log.ManualTest"));
}

std::vector<TriggerEventKind> TriggerManager::supportedEventsForScene(const QString &sceneName) const
{
    const bool isPlaylist = inputManager_ &&
                            inputManager_->playlistController() &&
                            inputManager_->playlistController()->isPlaylistScene(sceneName);

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(resolveSceneWeakByName(sceneName));
    const bool hasMedia = isPlaylist || (sceneSrc && !findMediaSourcesForScene(sceneSrc.Get()).empty());

    bool hasAudio = isPlaylist || (sceneSrc && !findAudioSourcesForScene(sceneSrc.Get()).empty());
    if (!hasAudio && audioBusManager_ && sceneSrc) {
        hasAudio = !audioBusManager_->findChannelIdsForScene(OBSGetWeakRef(sceneSrc.Get())).empty();
    }

    std::vector<TriggerEventKind> events;
    if (hasMedia) {
        events.push_back(TriggerEventKind::OnMediaEnded);
        events.push_back(TriggerEventKind::OnMediaTimeRemaining);
        events.push_back(TriggerEventKind::OnMediaTimestamp);
    }
    if (isPlaylist) {
        events.push_back(TriggerEventKind::OnPlaylistCompleted);
    }

    events.push_back(TriggerEventKind::OnProgramIn);
    events.push_back(TriggerEventKind::OnTransitionIn);
    events.push_back(TriggerEventKind::OnProgramOut);
    events.push_back(TriggerEventKind::OnTransitionOut);
    events.push_back(TriggerEventKind::OnProgramDuration);
    events.push_back(TriggerEventKind::OnPreviewIn);
    events.push_back(TriggerEventKind::OnPreviewOut);

    if (hasAudio) {
        events.push_back(TriggerEventKind::OnAudioAboveDb);
        events.push_back(TriggerEventKind::OnAudioBelowDb);
    }
    return events;
}

QString TriggerManager::eventDisplayName(TriggerEventKind kind)
{
    switch (kind) {
    case TriggerEventKind::OnProgramIn:
        return i18n::tr("Triggers.Event.OnPgmEnter");
    case TriggerEventKind::OnTransitionIn:
        return i18n::tr("Triggers.Event.OnPgmTransitionStart");
    case TriggerEventKind::OnProgramOut:
        return i18n::tr("Triggers.Event.OnPgmExit");
    case TriggerEventKind::OnTransitionOut:
        return i18n::tr("Triggers.Event.OnPgmTransitionOut");
    case TriggerEventKind::OnPreviewIn:
        return i18n::tr("Triggers.Event.OnPvwEnter");
    case TriggerEventKind::OnPreviewOut:
        return i18n::tr("Triggers.Event.OnPvwExit");
    case TriggerEventKind::OnMediaEnded:
        return i18n::tr("Triggers.Event.OnMediaEnd");
    case TriggerEventKind::OnMediaTimeRemaining:
        return i18n::tr("Triggers.Event.OnMediaRemaining");
    case TriggerEventKind::OnMediaTimestamp:
        return i18n::tr("Triggers.Event.OnMediaCuePoint");
    case TriggerEventKind::OnPlaylistCompleted:
        return i18n::tr("Triggers.Event.OnPlaylistComplete");
    case TriggerEventKind::OnProgramDuration:
        return i18n::tr("Triggers.Event.OnPgmDuration");
    case TriggerEventKind::OnAudioAboveDb:
        return i18n::tr("Triggers.Event.OnAudioAbove");
    case TriggerEventKind::OnAudioBelowDb:
        return i18n::tr("Triggers.Event.OnAudioBelow");
    }
    return i18n::tr("Triggers.Event.Generic");
}

QString TriggerManager::actionDisplayName(TriggerActionKind kind)
{
    switch (kind) {
    case TriggerActionKind::CutToTarget:
        return i18n::tr("Triggers.Action.CutToInput");
    case TriggerActionKind::FadeToTarget:
        return i18n::tr("Triggers.Action.FadeToInput");
    case TriggerActionKind::MergeToTarget:
        return i18n::tr("Triggers.Action.MergeToInput");
    case TriggerActionKind::ReturnToPreviousPgmCut:
        return i18n::tr("Triggers.Action.ReturnPreviousCut");
    case TriggerActionKind::ReturnToPreviousPgmFade:
        return i18n::tr("Triggers.Action.ReturnPreviousFade");
    case TriggerActionKind::SendToPreview:
        return i18n::tr("Triggers.Action.SendToPreview");
    case TriggerActionKind::QuickPlayInput:
        return i18n::tr("Triggers.Action.QuickPlay");
    case TriggerActionKind::DskOnAir:
        return i18n::tr("Triggers.Action.DskOn");
    case TriggerActionKind::DskOffAir:
        return i18n::tr("Triggers.Action.DskOff");
    case TriggerActionKind::DskToggle:
        return i18n::tr("Triggers.Action.DskToggle");
    case TriggerActionKind::DskClearAll:
        return i18n::tr("Triggers.Action.DskAllOff");
    case TriggerActionKind::DskAssignInput:
        return i18n::tr("Triggers.Action.DskAssign");
    case TriggerActionKind::AudioMuteInput:
        return i18n::tr("Triggers.Action.AudioMute");
    case TriggerActionKind::AudioUnmuteInput:
        return i18n::tr("Triggers.Action.AudioUnmute");
    case TriggerActionKind::AudioToggleMuteInput:
        return i18n::tr("Triggers.Action.AudioToggleMute");
    case TriggerActionKind::AudioVolumeFadeInput:
        return i18n::tr("Triggers.Action.AudioFadeVolume");
    case TriggerActionKind::AudioBusMute:
        return i18n::tr("Triggers.Action.AudioBusMute");
    case TriggerActionKind::AudioRouteInputToBus:
        return i18n::tr("Triggers.Action.AudioRouteBus");
    case TriggerActionKind::AudioSetAfv:
        return i18n::tr("Triggers.Action.AudioAfv");
    case TriggerActionKind::MediaPlay:
        return i18n::tr("Triggers.Action.MediaPlay");
    case TriggerActionKind::MediaPause:
        return i18n::tr("Triggers.Action.MediaPause");
    case TriggerActionKind::MediaRestart:
        return i18n::tr("Triggers.Action.MediaRestart");
    case TriggerActionKind::MediaCueFirstFrame:
        return i18n::tr("Triggers.Action.MediaCueFirstFrame");
    case TriggerActionKind::MediaSetLoop:
        return i18n::tr("Triggers.Action.MediaToggleLoop");
    case TriggerActionKind::PlaylistNextItem:
        return i18n::tr("Triggers.Action.PlaylistNext");
    case TriggerActionKind::PlaylistPrevItem:
        return i18n::tr("Triggers.Action.PlaylistPrev");
    case TriggerActionKind::PlaylistJumpToItem:
        return i18n::tr("Triggers.Action.PlaylistJump");
    case TriggerActionKind::LayerSetVisible:
        return i18n::tr("Triggers.Action.LayerVisibility");
    case TriggerActionKind::LayerSetSource:
        return i18n::tr("Triggers.Action.LayerSetSource");
    case TriggerActionKind::TriggerSetInputEnabled:
        return i18n::tr("Triggers.Action.InputTriggersState");
    case TriggerActionKind::TriggerResetInputCounts:
        return i18n::tr("Triggers.Action.ResetCounters");
    case TriggerActionKind::VideoOutputSetSource:
        return i18n::tr("Triggers.Action.VideoOutputSource");
    case TriggerActionKind::VideoOutputSetDsk:
        return i18n::tr("Triggers.Action.VideoOutputDsk");
    case TriggerActionKind::ObsSetRecording:
        return i18n::tr("Triggers.Action.ObsRecording");
    case TriggerActionKind::ObsSetStreaming:
        return i18n::tr("Triggers.Action.ObsStreaming");
    case TriggerActionKind::MultistreamStartAll:
        return i18n::tr("Triggers.Action.MultistreamStartAll");
    case TriggerActionKind::MultistreamStopAll:
        return i18n::tr("Triggers.Action.MultistreamStopAll");
    case TriggerActionKind::MultistreamSetTarget:
        return i18n::tr("Triggers.Action.MultistreamSetTarget");
    case TriggerActionKind::VerticalSetRecording:
        return i18n::tr("Triggers.Action.VerticalSetRecording");
    case TriggerActionKind::VerticalSetOverlay:
        return i18n::tr("Triggers.Action.VerticalSetOverlay");
    case TriggerActionKind::VerticalSetFraming:
        return i18n::tr("Triggers.Action.VerticalSetFraming");
    case TriggerActionKind::VerticalSetSourceMode:
        return i18n::tr("Triggers.Action.VerticalSetSourceMode");
    }
    return i18n::tr("Triggers.Action.Generic");
}

QString TriggerManager::conditionDisplayName(TriggerConditionKind kind)
{
    switch (kind) {
    case TriggerConditionKind::None:
        return i18n::tr("Triggers.Cond.Always");
    case TriggerConditionKind::IfInputInPgm:
        return i18n::tr("Triggers.Cond.InputOnPgm");
    case TriggerConditionKind::IfInputNotInPgm:
        return i18n::tr("Triggers.Cond.InputNotOnPgm");
    case TriggerConditionKind::IfInputInPvw:
        return i18n::tr("Triggers.Cond.InputOnPvw");
    case TriggerConditionKind::IfDskActive:
        return i18n::tr("Triggers.Cond.DskOnAir");
    case TriggerConditionKind::IfDskInactive:
        return i18n::tr("Triggers.Cond.DskOff");
    case TriggerConditionKind::IfPlaylistPlaying:
        return i18n::tr("Triggers.Cond.PlaylistPlaying");
    case TriggerConditionKind::IfPlaylistStopped:
        return i18n::tr("Triggers.Cond.PlaylistStopped");
    case TriggerConditionKind::IfInputMuted:
        return i18n::tr("Triggers.Cond.InputMuted");
    case TriggerConditionKind::IfInputUnmuted:
        return i18n::tr("Triggers.Cond.InputUnmuted");
    case TriggerConditionKind::IfRecordingActive:
        return i18n::tr("Triggers.Cond.RecordingActive");
    case TriggerConditionKind::IfRecordingInactive:
        return i18n::tr("Triggers.Cond.RecordingInactive");
    case TriggerConditionKind::IfStreamingActive:
        return i18n::tr("Triggers.Cond.StreamingActive");
    case TriggerConditionKind::IfStreamingInactive:
        return i18n::tr("Triggers.Cond.StreamingInactive");
    case TriggerConditionKind::IfVerticalRecordingActive:
        return i18n::tr("Triggers.Cond.VerticalRecordingActive");
    case TriggerConditionKind::IfVerticalRecordingInactive:
        return i18n::tr("Triggers.Cond.VerticalRecordingInactive");
    case TriggerConditionKind::IfVerticalOverlayActive:
        return i18n::tr("Triggers.Cond.VerticalOverlayActive");
    case TriggerConditionKind::IfVerticalOverlayInactive:
        return i18n::tr("Triggers.Cond.VerticalOverlayInactive");
    }
    return {};
}

bool TriggerManager::conditionNeedsScene(TriggerConditionKind kind)
{
    switch (kind) {
    case TriggerConditionKind::IfInputInPgm:
    case TriggerConditionKind::IfInputNotInPgm:
    case TriggerConditionKind::IfInputInPvw:
    case TriggerConditionKind::IfPlaylistPlaying:
    case TriggerConditionKind::IfPlaylistStopped:
    case TriggerConditionKind::IfInputMuted:
    case TriggerConditionKind::IfInputUnmuted:
        return true;
    default:
        return false;
    }
}

bool TriggerManager::conditionNeedsDskSlot(TriggerConditionKind kind)
{
    return kind == TriggerConditionKind::IfDskActive ||
           kind == TriggerConditionKind::IfDskInactive;
}

QString TriggerManager::formatSecondsText(int ms)
{
    const int sec = std::max(0, ms / 1000);
    const int m = sec / 60;
    const int s = sec % 60;
    return QStringLiteral("%1:%2")
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(s, 2, 10, QLatin1Char('0'));
}

bool TriggerManager::eventUsesPlaylistScope(TriggerEventKind kind)
{
    return kind == TriggerEventKind::OnMediaEnded ||
           kind == TriggerEventKind::OnMediaTimeRemaining ||
           kind == TriggerEventKind::OnMediaTimestamp;
}

bool TriggerManager::eventUsesTimeParam(TriggerEventKind kind)
{
    return kind == TriggerEventKind::OnMediaTimeRemaining ||
           kind == TriggerEventKind::OnMediaTimestamp ||
           kind == TriggerEventKind::OnProgramDuration;
}

bool TriggerManager::eventUsesAudioParams(TriggerEventKind kind)
{
    return kind == TriggerEventKind::OnAudioAboveDb ||
           kind == TriggerEventKind::OnAudioBelowDb;
}

bool TriggerManager::actionUsesTargetInput(TriggerActionKind kind, bool *allowPreviewOptionOut)
{
    bool allowPreview = false;
    bool uses = true;
    switch (kind) {
    case TriggerActionKind::CutToTarget:
    case TriggerActionKind::FadeToTarget:
    case TriggerActionKind::MergeToTarget:
        allowPreview = true;
        break;
    case TriggerActionKind::ReturnToPreviousPgmCut:
    case TriggerActionKind::ReturnToPreviousPgmFade:
    case TriggerActionKind::DskOnAir:
    case TriggerActionKind::DskOffAir:
    case TriggerActionKind::DskToggle:
    case TriggerActionKind::DskClearAll:
    case TriggerActionKind::AudioBusMute:
    case TriggerActionKind::VideoOutputSetDsk:
    case TriggerActionKind::ObsSetRecording:
    case TriggerActionKind::ObsSetStreaming:
    case TriggerActionKind::MultistreamStartAll:
    case TriggerActionKind::MultistreamStopAll:
    case TriggerActionKind::MultistreamSetTarget:
    case TriggerActionKind::VerticalSetRecording:
    case TriggerActionKind::VerticalSetOverlay:
    case TriggerActionKind::VerticalSetFraming:
        uses = false;
        break;
    default:
        break;
    }
    if (allowPreviewOptionOut) {
        *allowPreviewOptionOut = allowPreview;
    }
    return uses;
}

bool TriggerManager::actionUsesDskSlot(TriggerActionKind kind)
{
    return kind == TriggerActionKind::DskOnAir ||
           kind == TriggerActionKind::DskOffAir ||
           kind == TriggerActionKind::DskToggle ||
           kind == TriggerActionKind::DskAssignInput;
}

bool TriggerManager::actionUsesModeToggle(TriggerActionKind kind)
{
    return kind == TriggerActionKind::AudioBusMute ||
           kind == TriggerActionKind::AudioRouteInputToBus ||
           kind == TriggerActionKind::AudioSetAfv ||
           kind == TriggerActionKind::MediaSetLoop ||
           kind == TriggerActionKind::LayerSetVisible ||
           kind == TriggerActionKind::TriggerSetInputEnabled ||
           kind == TriggerActionKind::VideoOutputSetDsk ||
           kind == TriggerActionKind::ObsSetRecording ||
           kind == TriggerActionKind::ObsSetStreaming ||
           kind == TriggerActionKind::MultistreamSetTarget ||
           kind == TriggerActionKind::VerticalSetRecording ||
           kind == TriggerActionKind::VerticalSetOverlay;
}

void TriggerManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("TriggerManager::onFrontendEvent", [&]() {
        auto *self = static_cast<TriggerManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_FINISHED_LOADING:
        case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
            QMetaObject::invokeMethod(
                self,
                [guard = QPointer<TriggerManager>(self)]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->rebuildAudioMonitors();
                        guard->rebuildMediaEndSignals();
                        guard->syncMonitorTimers();
                    }
                },
                Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_SCENE_CHANGED:
            QMetaObject::invokeMethod(
                self,
                [guard = QPointer<TriggerManager>(self)]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->handleSceneChangeStart(false);
                    }
                },
                Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
            QMetaObject::invokeMethod(
                self,
                [guard = QPointer<TriggerManager>(self)]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->handleSceneChangeStart(true);
                    }
                },
                Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
            QMetaObject::invokeMethod(
                self,
                [guard = QPointer<TriggerManager>(self)]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->handleTransitionStopped();
                    }
                },
                Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
            QMetaObject::invokeMethod(
                self,
                [guard = QPointer<TriggerManager>(self)]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (!guard->loadedFromObsDataThisCollection_) {
                        guard->loadCollectionStateFromSettings();
                    }
                    OBSSourceAutoRelease pgmSrc = obs_frontend_get_current_scene();
                    OBSSourceAutoRelease pvwSrc = obs_frontend_get_current_preview_scene();
                    guard->currentProgramSceneName_ = resolveSourceName(pgmSrc.Get());
                    guard->currentPreviewSceneName_ = resolveSourceName(pvwSrc.Get());
                    guard->previousProgramSceneName_.clear();
                    guard->programStayTimer_.restart();
                    guard->programDurationFiredRuleIds_.clear();
                    guard->rebuildAudioMonitors();
                    guard->rebuildMediaEndSignals();
                    guard->syncMonitorTimers();
                    emit guard->triggersChanged();
                },
                Qt::QueuedConnection);
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP: {
            auto doCleanup = [](TriggerManager *mgr) {
                if (!mgr || mgr->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                mgr->flushPendingCollectionSave();
                mgr->cancelAllPendingDelays();
                mgr->cancelAllVolumeFades();
                mgr->recentRuleFiresMs_.clear();
                mgr->ruleLoopBlockedUntilMs_.clear();
                mgr->recentGlobalFiresMs_.clear();
                mgr->globalLoopBlockedUntilMs_ = 0;
                mgr->clearCausalChain();
                mgr->audioMonitorsByScene_.clear();
                mgr->mediaEndSignals_.clear();
                mgr->mediaProgressByScene_.clear();
                mgr->rules_.clear();
                mgr->disabledInputs_.clear();
                mgr->recentLogs_.clear();
                mgr->currentProgramSceneName_.clear();
                mgr->previousProgramSceneName_.clear();
                mgr->currentPreviewSceneName_.clear();
                mgr->pendingTransitionPrevPgm_.clear();
                mgr->pendingTransitionNewPgm_.clear();
                mgr->pendingProgramFinalize_ = false;
                mgr->loadedFromObsDataThisCollection_ = false;
                mgr->syncMonitorTimers();
                emit mgr->triggersChanged();
                emit mgr->logsChanged();
            };
            if (QThread::currentThread() == self->thread()) {
                doCleanup(self);
            } else {
                QPointer<TriggerManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard, doCleanup]() { doCleanup(guard.data()); },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_EXIT:
            if (QThread::currentThread() == self->thread()) {
                self->shutdown();
            } else {
                QPointer<TriggerManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard]() {
                        if (guard) {
                            guard->shutdown();
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;

        default:
            break;
        }
    });
}

void TriggerManager::onSourceRenamed(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("TriggerManager::onSourceRenamed", [&]() {
        auto *self = static_cast<TriggerManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) || !cd) {
            return;
        }
        const char *rawOld = calldata_string(cd, "prev_name");
        const char *rawNew = calldata_string(cd, "new_name");
        if (!rawOld || !*rawOld || !rawNew || !*rawNew) {
            return;
        }
        const QString oldName = QString::fromUtf8(rawOld);
        const QString newName = QString::fromUtf8(rawNew);
        if (oldName == newName) {
            return;
        }

        QPointer<TriggerManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, oldName, newName]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->handleInputRenamed(oldName, newName);
                }
            },
            Qt::QueuedConnection);
    });
}

void TriggerManager::handleInputRenamed(const QString &oldName, const QString &newName)
{
    bool changed = false;
    for (auto &r : rules_) {
        if (r.sourceSceneName == oldName) {
            r.sourceSceneName = newName;
            changed = true;
        }
        if (r.targetSceneName == oldName) {
            r.targetSceneName = newName;
            changed = true;
        }
        if (r.conditionSceneName == oldName) {
            r.conditionSceneName = newName;
            changed = true;
        }
        for (TriggerConditionItem &cond : r.conditions) {
            if (cond.sceneName == oldName) {
                cond.sceneName = newName;
                changed = true;
            }
        }
        if (r.actionSecondaryName == oldName) {
            r.actionSecondaryName = newName;
            changed = true;
        }
    }
    if (disabledInputs_.remove(oldName)) {
        disabledInputs_.insert(newName);
        changed = true;
    }
    if (currentProgramSceneName_ == oldName) {
        currentProgramSceneName_ = newName;
    }
    if (previousProgramSceneName_ == oldName) {
        previousProgramSceneName_ = newName;
    }
    if (currentPreviewSceneName_ == oldName) {
        currentPreviewSceneName_ = newName;
    }
    if (changed) {
        scheduleSaveCollectionState();
        rebuildAudioMonitors();
        rebuildMediaEndSignals();
        emit triggersChanged();
    }
}

void TriggerManager::handleSceneChangeStart(bool isPreviewChange)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (isPreviewChange) {
        OBSSourceAutoRelease pvwSrc = obs_frontend_get_current_preview_scene();
        const QString nextPvw = resolveSourceName(pvwSrc.Get());
        if (nextPvw == currentPreviewSceneName_) {
            return;
        }
        const bool triggerInduced = awaitingTriggerPvwSwitch_ && (nowMs <= triggerSwitchExpireMs_);
        awaitingTriggerPvwSwitch_ = false;
        if (!triggerInduced && !awaitingTriggerPgmSwitch_ && !inTriggerInducedPgmTransition_) {
            clearCausalChain();
        }
        const QString prevPvw = currentPreviewSceneName_;
        currentPreviewSceneName_ = nextPvw;
        if (!prevPvw.isEmpty()) {
            fireSceneRules(prevPvw, TriggerEventKind::OnPreviewOut);
        }
        if (!nextPvw.isEmpty()) {
            fireSceneRules(nextPvw, TriggerEventKind::OnPreviewIn);
        }
        if (!awaitingTriggerPvwSwitch_ && !awaitingTriggerPgmSwitch_ && !inTriggerInducedPgmTransition_) {
            clearCausalChain();
        }
        return;
    }

    OBSSourceAutoRelease pgmSrc = obs_frontend_get_current_scene();
    const QString nextPgm = resolveSourceName(pgmSrc.Get());
    if (nextPgm == currentProgramSceneName_) {
        return;
    }

    const bool nextIsTriggerInduced = awaitingTriggerPgmSwitch_ && (nowMs <= triggerSwitchExpireMs_);
    awaitingTriggerPgmSwitch_ = false;

    // Se havia transição anterior aguardando finalizar, conclui agora
    if (pendingProgramFinalize_) {
        finalizeProgramTransition();
    }

    if (!nextIsTriggerInduced) {
        causalRuleChain_.clear();
        triggerSwitchExpireMs_ = 0;
    }
    inTriggerInducedPgmTransition_ = nextIsTriggerInduced;

    const QString prevPgm = currentProgramSceneName_;
    currentProgramSceneName_ = nextPgm;
    if (!prevPgm.isEmpty() && prevPgm != nextPgm) {
        previousProgramSceneName_ = prevPgm;
        cancelPendingDelaysForScene(prevPgm, true);
    }

    programStayTimer_.restart();
    programDurationFiredRuleIds_.clear();

    if (!prevPgm.isEmpty()) {
        fireSceneRules(prevPgm, TriggerEventKind::OnTransitionOut);
    }
    if (!nextPgm.isEmpty()) {
        fireSceneRules(nextPgm, TriggerEventKind::OnTransitionIn);
    }

    pendingTransitionPrevPgm_ = prevPgm;
    pendingTransitionNewPgm_ = nextPgm;
    pendingProgramFinalize_ = true;

    if (obs_frontend_preview_program_mode_active()) {
        if (pgmFallbackTimer_) {
            const int dur = std::clamp(obs_frontend_get_transition_duration(), 0, 10000);
            pgmFallbackTimer_->start(std::max(120, dur + 80));
        }
    } else {
        finalizeProgramTransition();
    }
}

void TriggerManager::handleTransitionStopped()
{
    if (pendingProgramFinalize_) {
        if (pgmFallbackTimer_) {
            pgmFallbackTimer_->stop();
        }
        finalizeProgramTransition();
    }
}

void TriggerManager::finalizeProgramTransition()
{
    if (!pendingProgramFinalize_) {
        return;
    }
    pendingProgramFinalize_ = false;

    const QString prevPgm = pendingTransitionPrevPgm_;
    const QString newPgm = pendingTransitionNewPgm_;
    pendingTransitionPrevPgm_.clear();
    pendingTransitionNewPgm_.clear();

    if (!prevPgm.isEmpty() && prevPgm != newPgm) {
        fireSceneRules(prevPgm, TriggerEventKind::OnProgramOut);
    }
    if (!newPgm.isEmpty()) {
        fireSceneRules(newPgm, TriggerEventKind::OnProgramIn);
    }

    inTriggerInducedPgmTransition_ = false;
    if (!awaitingTriggerPgmSwitch_ && !awaitingTriggerPvwSwitch_) {
        clearCausalChain();
    }
}

void TriggerManager::onPlaylistItemEnded(const QString &sceneName,
                                         int itemIndex,
                                         const QString &itemId,
                                         const QString &itemDisplayName)
{
    if (shutDown_ || !globalEnabled_ || !isInputTriggersEnabled(sceneName)) {
        return;
    }

    int lastEnabledIdx = -1;
    bool playlistLooping = false;
    if (inputManager_ && inputManager_->playlistController()) {
        const PlaylistSnapshot snap = inputManager_->playlistController()->snapshot(sceneName);
        playlistLooping = snap.loopPlaylist;
        for (int i = static_cast<int>(snap.items.size()) - 1; i >= 0; --i) {
            if (snap.items[static_cast<size_t>(i)].enabled) {
                lastEnabledIdx = i;
                break;
            }
        }
    }

    std::vector<QString> candidateIds;
    bool shouldPausePlaylistAdvance = false;

    for (const auto &r : rules_) {
        if (!r.enabled || r.isExhausted() || r.sourceSceneName != sceneName ||
            r.eventKind != TriggerEventKind::OnMediaEnded) {
            continue;
        }

        bool matchesScope = false;
        switch (r.playlistScope) {
        case PlaylistTriggerScope::AnyItem:
            matchesScope = true;
            break;
        case PlaylistTriggerScope::SpecificItem:
            if (!r.playlistItemId.isEmpty() && r.playlistItemId == itemId) {
                matchesScope = true;
            } else if (!r.playlistItemName.isEmpty() && r.playlistItemName == itemDisplayName) {
                matchesScope = true;
            }
            break;
        case PlaylistTriggerScope::LastItemOnly:
            matchesScope = (lastEnabledIdx >= 0 && itemIndex == lastEnabledIdx && !playlistLooping) ||
                           (lastEnabledIdx >= 0 && itemIndex == lastEnabledIdx);
            break;
        }

        if (!matchesScope) {
            continue;
        }
        if (!evaluateCondition(r)) {
            appendLog(sceneName, i18n::trFmt("Triggers.Log.BlockedByCondition", eventDisplayName(r.eventKind)), true);
            continue;
        }

        candidateIds.push_back(r.id);
        if (actionTransitionsAwayFromPgm(r.actionKind)) {
            shouldPausePlaylistAdvance = true;
        }
    }

    if (shouldPausePlaylistAdvance && inputManager_ && inputManager_->playlistController()) {
        inputManager_->playlistController()->requestPauseAutoAdvanceAfterItemEnd(sceneName);
    }

    const QString reason = i18n::trFmt("Triggers.Log.PlaylistItem", itemIndex + 1, itemDisplayName);
    for (const QString &ruleId : candidateIds) {
        for (auto &r : rules_) {
            if (r.id == ruleId) {
                scheduleOrExecuteRule(r, reason);
                break;
            }
        }
    }
}

void TriggerManager::onPlaylistCompleted(const QString &sceneName)
{
    fireSceneRules(sceneName, TriggerEventKind::OnPlaylistCompleted);
}

void TriggerManager::onPlaylistProgress(const QString &sceneName,
                                        qint64 currentMs,
                                        qint64 durationMs,
                                        bool playing)
{
    if (shutDown_ || !globalEnabled_ || !playing || !isInputTriggersEnabled(sceneName)) {
        return;
    }

    MediaProgressTracker &tracker = mediaProgressByScene_[sceneName];
    if (tracker.lastPosMs >= 0 && currentMs + 800 < tracker.lastPosMs) {
        // Reiniciou / trocou de item / fez loop -> libera cue points
        tracker.firedCueRuleIds.clear();
    }
    tracker.lastPosMs = currentMs;

    int curItemIdx = -1;
    QString curItemId;
    QString curItemName;
    int lastEnabledIdx = -1;
    if (inputManager_ && inputManager_->playlistController()) {
        const PlaylistSnapshot snap = inputManager_->playlistController()->snapshot(sceneName);
        curItemIdx = snap.currentIndex;
        if (curItemIdx >= 0 && curItemIdx < static_cast<int>(snap.items.size())) {
            curItemId = snap.items[static_cast<size_t>(curItemIdx)].id;
            curItemName = snap.items[static_cast<size_t>(curItemIdx)].displayName;
        }
        for (int i = static_cast<int>(snap.items.size()) - 1; i >= 0; --i) {
            if (snap.items[static_cast<size_t>(i)].enabled) {
                lastEnabledIdx = i;
                break;
            }
        }
    }

    std::vector<QString> toFireIds;
    for (const auto &r : rules_) {
        if (!r.enabled || r.isExhausted() || r.sourceSceneName != sceneName) {
            continue;
        }
        if (r.eventKind != TriggerEventKind::OnMediaTimestamp &&
            r.eventKind != TriggerEventKind::OnMediaTimeRemaining) {
            continue;
        }
        if (tracker.firedCueRuleIds.contains(r.id)) {
            continue;
        }

        if (r.playlistScope == PlaylistTriggerScope::SpecificItem) {
            const bool match = (!r.playlistItemId.isEmpty() && r.playlistItemId == curItemId) ||
                               (!r.playlistItemName.isEmpty() && r.playlistItemName == curItemName);
            if (!match) {
                continue;
            }
        } else if (r.playlistScope == PlaylistTriggerScope::LastItemOnly) {
            if (lastEnabledIdx < 0 || curItemIdx != lastEnabledIdx) {
                continue;
            }
        }

        if (r.eventKind == TriggerEventKind::OnMediaTimestamp) {
            if (currentMs >= r.timeParamMs) {
                toFireIds.push_back(r.id);
            }
        } else {
            if (durationMs > 0 && currentMs > 150) {
                const qint64 remaining = durationMs - currentMs;
                if (remaining >= 0 && remaining <= r.timeParamMs) {
                    toFireIds.push_back(r.id);
                }
            }
        }
    }

    for (const QString &ruleId : toFireIds) {
        tracker.firedCueRuleIds.insert(ruleId);
        for (auto &r : rules_) {
            if (r.id == ruleId) {
                scheduleOrExecuteRule(r);
                break;
            }
        }
    }
}

void TriggerManager::onMonitorTick()
{
    if (shutDown_ || !globalEnabled_) {
        return;
    }

    // 1) Tempo contínuo no PGM (OnProgramDuration)
    if (!currentProgramSceneName_.isEmpty() && isInputTriggersEnabled(currentProgramSceneName_)) {
        const qint64 stayMs = programStayTimer_.isValid() ? programStayTimer_.elapsed() : 0;
        std::vector<QString> dueIds;
        for (const auto &r : rules_) {
            if (r.enabled && !r.isExhausted() &&
                r.sourceSceneName == currentProgramSceneName_ &&
                r.eventKind == TriggerEventKind::OnProgramDuration &&
                !programDurationFiredRuleIds_.contains(r.id) &&
                stayMs >= r.timeParamMs) {
                dueIds.push_back(r.id);
            }
        }
        for (const QString &ruleId : dueIds) {
            programDurationFiredRuleIds_.insert(ruleId);
            for (auto &r : rules_) {
                if (r.id == ruleId) {
                    scheduleOrExecuteRule(r);
                    break;
                }
            }
        }
    }

    // 2) Cue Points / Restante de Mídia para Inputs NÃO-Playlist
    QSet<QString> mediaScenesToPoll;
    for (const auto &r : rules_) {
        if (!r.enabled || r.isExhausted()) {
            continue;
        }
        if (r.eventKind != TriggerEventKind::OnMediaTimestamp &&
            r.eventKind != TriggerEventKind::OnMediaTimeRemaining) {
            continue;
        }
        if (!isInputTriggersEnabled(r.sourceSceneName)) {
            continue;
        }
        if (inputManager_ && inputManager_->playlistController() &&
            inputManager_->playlistController()->isPlaylistScene(r.sourceSceneName)) {
            continue;
        }
        mediaScenesToPoll.insert(r.sourceSceneName);
    }

    for (const QString &sceneName : mediaScenesToPoll) {
        MediaProgressTracker &tracker = mediaProgressByScene_[sceneName];
        OBSSourceAutoRelease mediaSrc = OBSGetStrongRef(tracker.cachedMediaWeak);
        if (!mediaSrc || obs_source_removed(mediaSrc.Get())) {
            tracker.cachedMediaWeak = nullptr;
            OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(resolveSceneWeakByName(sceneName));
            if (!sceneSrc) {
                continue;
            }
            const std::vector<OBSSource> mediaSrcs = findMediaSourcesForScene(sceneSrc.Get());
            if (mediaSrcs.empty()) {
                continue;
            }
            tracker.cachedMediaWeak = OBSGetWeakRef(mediaSrcs.front().Get());
            mediaSrc = OBSGetStrongRef(tracker.cachedMediaWeak);
            if (!mediaSrc) {
                continue;
            }
        }
        const enum obs_media_state state = obs_source_media_get_state(mediaSrc.Get());
        if (state != OBS_MEDIA_STATE_PLAYING && state != OBS_MEDIA_STATE_OPENING) {
            continue;
        }
        const qint64 dur = std::max<qint64>(0, obs_source_media_get_duration(mediaSrc.Get()));
        const qint64 pos = std::max<qint64>(0, obs_source_media_get_time(mediaSrc.Get()));

        if (tracker.lastPosMs >= 0 && pos + 800 < tracker.lastPosMs) {
            tracker.firedCueRuleIds.clear();
        }
        tracker.lastPosMs = pos;

        std::vector<QString> toFireIds;
        for (const auto &r : rules_) {
            if (!r.enabled || r.isExhausted() || r.sourceSceneName != sceneName ||
                tracker.firedCueRuleIds.contains(r.id)) {
                continue;
            }
            if (r.eventKind == TriggerEventKind::OnMediaTimestamp && pos >= r.timeParamMs) {
                toFireIds.push_back(r.id);
            } else if (r.eventKind == TriggerEventKind::OnMediaTimeRemaining && dur > 0 && pos > 150) {
                const qint64 remaining = dur - pos;
                if (remaining >= 0 && remaining <= r.timeParamMs) {
                    toFireIds.push_back(r.id);
                }
            }
        }
        for (const QString &ruleId : toFireIds) {
            tracker.firedCueRuleIds.insert(ruleId);
            for (auto &r : rules_) {
                if (r.id == ruleId) {
                    scheduleOrExecuteRule(r);
                    break;
                }
            }
        }
    }
}

void TriggerManager::onObsMediaEndedSignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("TriggerManager::onObsMediaEndedSignal", [&]() {
        (void)cd;
        auto *ctx = static_cast<MediaEndSignalCtx *>(data);
        if (!ctx || !ctx->manager || ctx->manager->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        TriggerManager *mgr = ctx->manager;
        const QString sceneName = ctx->sceneName;
        QPointer<TriggerManager> guard(mgr);
        QMetaObject::invokeMethod(
            mgr,
            [guard, sceneName]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                if (guard->inputManager_ && guard->inputManager_->playlistController() &&
                    guard->inputManager_->playlistController()->isPlaylistScene(sceneName)) {
                    return; // Playlists usam onPlaylistItemEnded
                }
                guard->mediaProgressByScene_.remove(sceneName);
                guard->fireSceneRules(sceneName, TriggerEventKind::OnMediaEnded);
            },
            Qt::QueuedConnection);
    });
}

void TriggerManager::onLicenseStateChanged()
{
    if (!shutDown_.load(std::memory_order_acquire)) {
        emit triggersChanged();
    }
}

void TriggerManager::rebuildMediaEndSignals()
{
    mediaEndSignals_.clear();
    for (auto it = mediaProgressByScene_.begin(); it != mediaProgressByScene_.end(); ++it) {
        it.value().cachedMediaWeak = nullptr;
    }
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    QSet<QString> watchedScenes;
    for (const auto &r : rules_) {
        if (r.enabled && r.eventKind == TriggerEventKind::OnMediaEnded && !r.sourceSceneName.isEmpty()) {
            watchedScenes.insert(r.sourceSceneName);
        }
    }

    for (const QString &sceneName : watchedScenes) {
        if (inputManager_ && inputManager_->playlistController() &&
            inputManager_->playlistController()->isPlaylistScene(sceneName)) {
            continue;
        }
        OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(resolveSceneWeakByName(sceneName));
        if (!sceneSrc) {
            continue;
        }
        const std::vector<OBSSource> mediaSrcs = findMediaSourcesForScene(sceneSrc.Get());
        if (mediaSrcs.empty()) {
            continue;
        }

        auto grp = std::make_unique<MediaSignalGroup>();
        grp->ctx = std::make_unique<MediaEndSignalCtx>();
        grp->ctx->manager = this;
        grp->ctx->sceneName = sceneName;

        for (const OBSSource &mediaSrc : mediaSrcs) {
            signal_handler_t *sh = obs_source_get_signal_handler(mediaSrc.Get());
            if (sh) {
                grp->sigList.emplace_back(sh, "media_ended", &TriggerManager::onObsMediaEndedSignal, grp->ctx.get());
            }
        }
        mediaEndSignals_.push_back(std::move(grp));
    }
}

TriggerManager::AudioVolmeterBinding::~AudioVolmeterBinding()
{
    muteSignal.Disconnect();
    if (volmeter) {
        obs_volmeter_remove_callback(volmeter, &TriggerManager::onVolmeterUpdated, this);
        obs_volmeter_detach_source(volmeter);
        obs_volmeter_destroy(volmeter);
        volmeter = nullptr;
    }
}

void TriggerManager::onAudioMuteSignal(void *param, calldata_t *cd)
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *binding = static_cast<AudioVolmeterBinding *>(param);
        if (!binding || !cd) {
            return;
        }
        binding->muted.store(calldata_bool(cd, "muted"), std::memory_order_relaxed);
    });
}

void TriggerManager::onVolmeterUpdated(void *param,
                                       const float[MAX_AUDIO_CHANNELS],
                                       const float peak[MAX_AUDIO_CHANNELS],
                                       const float[MAX_AUDIO_CHANNELS])
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *binding = static_cast<AudioVolmeterBinding *>(param);
        if (!binding || !peak) {
            return;
        }
        const float p0 = std::isfinite(peak[0]) ? peak[0] : -100.0f;
        const float p1 = std::isfinite(peak[1]) ? peak[1] : p0;
        const float maxDb = std::max(p0, p1);
        binding->peakDb.store(maxDb, std::memory_order_relaxed);
        binding->updated.store(true, std::memory_order_release);
    });
}

void TriggerManager::rebuildAudioMonitors()
{
    audioMonitorsByScene_.clear();
    if (shutDown_.load(std::memory_order_acquire) || !globalEnabled_) {
        return;
    }

    QSet<QString> watchedScenes;
    for (const auto &r : rules_) {
        if (r.enabled && !r.isExhausted() && eventUsesAudioParams(r.eventKind) &&
            isInputTriggersEnabled(r.sourceSceneName) && !r.sourceSceneName.isEmpty()) {
            watchedScenes.insert(r.sourceSceneName);
        }
    }

    for (const QString &sceneName : watchedScenes) {
        OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(resolveSceneWeakByName(sceneName));
        if (!sceneSrc) {
            continue;
        }
        const std::vector<OBSSource> audioSrcs = findAudioSourcesForScene(sceneSrc.Get());
        if (audioSrcs.empty()) {
            continue;
        }

        auto mon = std::make_unique<AudioSceneMonitor>();
        mon->sceneName = sceneName;

        for (const OBSSource &audioSrc : audioSrcs) {
            obs_volmeter_t *vm = obs_volmeter_create(OBS_FADER_LOG);
            if (!vm) {
                continue;
            }
            if (!obs_volmeter_attach_source(vm, audioSrc.Get())) {
                obs_volmeter_destroy(vm);
                continue;
            }
            auto binding = std::make_unique<AudioVolmeterBinding>();
            binding->sourceWeak = OBSGetWeakRef(audioSrc.Get());
            binding->muted.store(obs_source_muted(audioSrc.Get()), std::memory_order_relaxed);
            binding->volmeter = vm;
            if (signal_handler_t *sh = obs_source_get_signal_handler(audioSrc.Get())) {
                binding->muteSignal.Connect(sh, "mute", &TriggerManager::onAudioMuteSignal, binding.get());
            }
            obs_volmeter_add_callback(vm, &TriggerManager::onVolmeterUpdated, binding.get());
            mon->bindings.push_back(std::move(binding));
        }

        if (!mon->bindings.empty()) {
            audioMonitorsByScene_.emplace(sceneName, std::move(mon));
        }
    }
}

void TriggerManager::onAudioTick()
{
    if (shutDown_.load(std::memory_order_acquire) || !globalEnabled_ || audioMonitorsByScene_.empty()) {
        return;
    }

    constexpr int kTickMs = 40;
    constexpr float kHysteresisDb = 3.0f;

    std::vector<QString> toFireIds;
    QHash<QString, float> peakLogByRule;

    for (auto it = audioMonitorsByScene_.begin(); it != audioMonitorsByScene_.end(); ++it) {
        AudioSceneMonitor *mon = it->second.get();
        if (!mon || !isInputTriggersEnabled(mon->sceneName)) {
            continue;
        }

        // Usa estado de mute em cache (atualizado por OBSSignal "mute") em vez de varrer árvore de cenas a 25 Hz
        bool anyUnmuted = false;
        for (const auto &b : mon->bindings) {
            if (b && !b->muted.load(std::memory_order_relaxed)) {
                anyUnmuted = true;
                break;
            }
        }

        float currentPeakDb = -100.0f;
        if (anyUnmuted) {
            bool anySample = false;
            for (auto &b : mon->bindings) {
                if (!b) {
                    continue;
                }
                if (b->updated.exchange(false, std::memory_order_acq_rel)) {
                    anySample = true;
                    currentPeakDb = std::max(currentPeakDb, b->peakDb.load(std::memory_order_relaxed));
                }
            }
            if (!anySample) {
                ++mon->silenceHoldTicks;
                if (mon->silenceHoldTicks < 3) {
                    continue; // Aguarda próxima amostra antes de assumir -100dB
                }
            } else {
                mon->silenceHoldTicks = 0;
            }
        }

        for (const auto &r : rules_) {
            if (!r.enabled || r.isExhausted() || r.sourceSceneName != mon->sceneName) {
                continue;
            }
            if (r.eventKind == TriggerEventKind::OnAudioAboveDb) {
                const double thresh = r.audioThresholdDb;
                if (currentPeakDb >= thresh) {
                    mon->releaseAccumMsByRule[r.id] = 0;
                    const int acc = mon->holdAccumMsByRule.value(r.id, 0) + kTickMs;
                    mon->holdAccumMsByRule[r.id] = acc;
                    if (acc >= r.audioHoldMs && !mon->latchedRules.contains(r.id)) {
                        mon->latchedRules.insert(r.id);
                        toFireIds.push_back(r.id);
                        peakLogByRule.insert(r.id, currentPeakDb);
                    }
                } else if (currentPeakDb < (thresh - kHysteresisDb)) {
                    mon->holdAccumMsByRule[r.id] = 0;
                    const int rel = mon->releaseAccumMsByRule.value(r.id, 0) + kTickMs;
                    mon->releaseAccumMsByRule[r.id] = rel;
                    if (rel >= 160) {
                        mon->latchedRules.remove(r.id);
                    }
                }
            } else if (r.eventKind == TriggerEventKind::OnAudioBelowDb) {
                const double thresh = r.audioThresholdDb;
                if (currentPeakDb < thresh) {
                    mon->releaseAccumMsByRule[r.id] = 0;
                    const int acc = mon->holdAccumMsByRule.value(r.id, 0) + kTickMs;
                    mon->holdAccumMsByRule[r.id] = acc;
                    if (acc >= r.audioHoldMs && !mon->latchedRules.contains(r.id)) {
                        mon->latchedRules.insert(r.id);
                        toFireIds.push_back(r.id);
                        peakLogByRule.insert(r.id, currentPeakDb);
                    }
                } else if (currentPeakDb >= (thresh + kHysteresisDb)) {
                    mon->holdAccumMsByRule[r.id] = 0;
                    const int rel = mon->releaseAccumMsByRule.value(r.id, 0) + kTickMs;
                    mon->releaseAccumMsByRule[r.id] = rel;
                    if (rel >= 80) {
                        mon->latchedRules.remove(r.id);
                    }
                }
            }
        }
    }

    for (const QString &ruleId : toFireIds) {
        const float pk = peakLogByRule.value(ruleId, -60.0f);
        const QString reason = i18n::trFmt("Triggers.Log.AudioLevelDb", QString::number(pk, 'f', 1));
        for (auto &r : rules_) {
            if (r.id == ruleId) {
                scheduleOrExecuteRule(r, reason);
                break;
            }
        }
    }
}

void TriggerManager::onInputsRefreshed()
{
    if (shutDown_) {
        return;
    }
    rebuildAudioMonitors();
    rebuildMediaEndSignals();
    syncMonitorTimers();
}

void TriggerManager::syncMonitorTimers()
{
    if (shutDown_) {
        return;
    }

    bool needTimeMonitor = false;
    for (const auto &r : rules_) {
        if (globalEnabled_ && r.enabled && !r.isExhausted() && isInputTriggersEnabled(r.sourceSceneName)) {
            if (r.eventKind == TriggerEventKind::OnProgramDuration ||
                r.eventKind == TriggerEventKind::OnMediaTimestamp ||
                r.eventKind == TriggerEventKind::OnMediaTimeRemaining) {
                needTimeMonitor = true;
                break;
            }
        }
    }

    if (monitorTimer_) {
        if (needTimeMonitor && !monitorTimer_->isActive()) {
            monitorTimer_->start();
        } else if (!needTimeMonitor && monitorTimer_->isActive()) {
            monitorTimer_->stop();
        }
    }

    if (audioTimer_) {
        const bool needAudio = globalEnabled_ && !audioMonitorsByScene_.empty();
        if (needAudio && !audioTimer_->isActive()) {
            audioTimer_->start();
        } else if (!needAudio && audioTimer_->isActive()) {
            audioTimer_->stop();
        }
    }

    if (volumeFadeTimer_) {
        const bool needFade = !activeVolumeFades_.empty();
        if (needFade && !volumeFadeTimer_->isActive()) {
            volumeFadeTimer_->start();
        } else if (!needFade && volumeFadeTimer_->isActive()) {
            volumeFadeTimer_->stop();
        }
    }
}

void TriggerManager::fireSceneRules(const QString &sceneName, TriggerEventKind eventKind)
{
    if (shutDown_ || !globalEnabled_ || sceneName.isEmpty() || !isInputTriggersEnabled(sceneName)) {
        return;
    }

    std::vector<QString> matchedIds;
    for (const auto &r : rules_) {
        if (r.enabled && !r.isExhausted() &&
            r.sourceSceneName == sceneName &&
            r.eventKind == eventKind) {
            matchedIds.push_back(r.id);
        }
    }

    for (const QString &ruleId : matchedIds) {
        for (auto &r : rules_) {
            if (r.id == ruleId) {
                scheduleOrExecuteRule(r);
                break;
            }
        }
    }
}

void TriggerManager::scheduleOrExecuteRule(TriggerRule &rule, const QString &reasonSuffix)
{
    if (shutDown_ || !globalEnabled_ || !rule.enabled || rule.isExhausted()) {
        return;
    }
    if (!isInputTriggersEnabled(rule.sourceSceneName)) {
        return;
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs < globalLoopBlockedUntilMs_ || nowMs < ruleLoopBlockedUntilMs_.value(rule.id, 0)) {
        return;
    }
    if (!evaluateCondition(rule)) {
        appendLog(rule.sourceSceneName,
                  i18n::trFmt("Triggers.Log.SkippedByCondition", eventDisplayName(rule.eventKind)),
                  true);
        return;
    }

    if (rule.delayMs <= 0) {
        const QString ruleId = rule.id;
        executeRuleAction(rule, reasonSuffix);
        // Incrementa contador na regra viva em rules_
        for (auto &liveRule : rules_) {
            if (liveRule.id == ruleId) {
                ++liveRule.activationCount;
                scheduleSaveCollectionState();
                if (eventUsesAudioParams(liveRule.eventKind) && liveRule.isExhausted()) {
                    rebuildAudioMonitors();
                }
                syncMonitorTimers();
                emit triggersChanged();
                break;
            }
        }
        return;
    }

    // Agenda timer cancelável
    const QString ruleId = rule.id;
    const QString sourceScene = rule.sourceSceneName;
    const TriggerEventKind evKind = rule.eventKind;
    const bool cancelOnLeave = rule.cancelDelayOnLeavePgm;

    auto *timer = new QTimer(this);
    timer->setSingleShot(true);
    timer->setInterval(rule.delayMs);

    connect(timer, &QTimer::timeout, this, [this, timer, ruleId, reasonSuffix]() {
        for (size_t i = 0; i < pendingDelays_.size(); ++i) {
            if (pendingDelays_[i].timer == timer) {
                pendingDelays_.erase(pendingDelays_.begin() + static_cast<ptrdiff_t>(i));
                break;
            }
        }
        timer->deleteLater();

        if (shutDown_.load(std::memory_order_acquire) || !globalEnabled_) {
            return;
        }
        TriggerRule liveCopy;
        bool found = false;
        bool audioRuleExhausted = false;
        for (auto &r : rules_) {
            if (r.id == ruleId) {
                if (!r.enabled || r.isExhausted() || !isInputTriggersEnabled(r.sourceSceneName)) {
                    return;
                }
                if (!evaluateCondition(r)) {
                    appendLog(r.sourceSceneName,
                              i18n::trFmt("Triggers.Log.SkippedAfterDelay", eventDisplayName(r.eventKind)),
                              true);
                    return;
                }
                ++r.activationCount;
                audioRuleExhausted = eventUsesAudioParams(r.eventKind) && r.isExhausted();
                liveCopy = r;
                found = true;
                break;
            }
        }
        if (found) {
            scheduleSaveCollectionState();
            executeRuleAction(liveCopy, reasonSuffix);
            if (audioRuleExhausted) {
                rebuildAudioMonitors();
            }
            syncMonitorTimers();
            emit triggersChanged();
        }
    });

    PendingDelayEntry entry;
    entry.ruleId = ruleId;
    entry.sourceSceneName = sourceScene;
    entry.eventKind = evKind;
    entry.cancelOnLeavePgm = cancelOnLeave;
    entry.timer = timer;
    pendingDelays_.push_back(entry);
    timer->start();
}

void TriggerManager::cancelPendingDelaysForScene(const QString &sceneName, bool onlyProgramScoped)
{
    for (size_t i = 0; i < pendingDelays_.size();) {
        const auto &e = pendingDelays_[i];
        const bool matchScene = (e.sourceSceneName == sceneName);
        const bool matchScope = !onlyProgramScoped || (e.cancelOnLeavePgm && isProgramScopedEvent(e.eventKind));
        if (matchScene && matchScope) {
            if (e.timer) {
                e.timer->stop();
                e.timer->deleteLater();
            }
            pendingDelays_.erase(pendingDelays_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

void TriggerManager::cancelAllPendingDelays()
{
    for (auto &e : pendingDelays_) {
        if (e.timer) {
            e.timer->stop();
            e.timer->deleteLater();
        }
    }
    pendingDelays_.clear();
}

void TriggerManager::cancelAllVolumeFades()
{
    activeVolumeFades_.clear();
}

bool TriggerManager::evaluateCondition(const TriggerRule &rule) const
{
    auto resolveCondScene = [&rule](const QString &rawName) -> QString {
        return (rawName == QLatin1String(kSelfSceneToken)) ? rule.sourceSceneName : rawName;
    };

    auto isSceneMuted = [this](const QString &sceneName) -> bool {
        const OBSWeakSource weak = resolveSceneWeakByName(sceneName);
        if (!weak) {
            return false;
        }
        if (audioBusManager_) {
            const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(weak);
            if (!chIds.empty()) {
                bool foundAny = false;
                bool allMuted = true;
                for (const auto &ch : audioBusManager_->channels()) {
                    if (std::find(chIds.cbegin(), chIds.cend(), ch.id) == chIds.cend()) {
                        continue;
                    }
                    OBSSourceAutoRelease audioSrc = OBSGetStrongRef(ch.audioWeak);
                    if (audioSrc) {
                        foundAny = true;
                        if (!obs_source_muted(audioSrc.Get())) {
                            allMuted = false;
                        }
                    }
                }
                if (foundAny) {
                    return allMuted;
                }
            }
        }
        OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(weak);
        if (!sceneSrc) {
            return false;
        }
        const std::vector<OBSSource> audioSources = findAudioSourcesForScene(sceneSrc.Get());
        if (audioSources.empty()) {
            return false;
        }
        return std::all_of(audioSources.cbegin(), audioSources.cend(), [](const OBSSource &s) {
            return s && obs_source_muted(s.Get());
        });
    };

    auto evalItem = [&](const TriggerConditionItem &cond) -> bool {
        switch (cond.kind) {
        case TriggerConditionKind::None:
            return true;

        case TriggerConditionKind::IfInputInPgm: {
            const QString name = resolveCondScene(cond.sceneName);
            return !name.isEmpty() && currentProgramSceneName_ == name;
        }

        case TriggerConditionKind::IfInputNotInPgm: {
            const QString name = resolveCondScene(cond.sceneName);
            return !name.isEmpty() && currentProgramSceneName_ != name;
        }

        case TriggerConditionKind::IfInputInPvw: {
            const QString name = resolveCondScene(cond.sceneName);
            return !name.isEmpty() && currentPreviewSceneName_ == name;
        }

        case TriggerConditionKind::IfDskActive:
            return dskEngine_ && dskEngine_->isSlotActive(cond.slot);

        case TriggerConditionKind::IfDskInactive:
            return !dskEngine_ || !dskEngine_->isSlotActive(cond.slot);

        case TriggerConditionKind::IfPlaylistPlaying: {
            const QString name = resolveCondScene(cond.sceneName);
            PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
            if (!pl || name.isEmpty()) {
                return false;
            }
            const PlaylistSnapshot snap = pl->snapshot(name);
            return snap.isPlaylist && snap.playing && !snap.paused;
        }

        case TriggerConditionKind::IfPlaylistStopped: {
            const QString name = resolveCondScene(cond.sceneName);
            PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
            if (!pl || name.isEmpty()) {
                return false;
            }
            const PlaylistSnapshot snap = pl->snapshot(name);
            return snap.isPlaylist && (!snap.playing || snap.paused);
        }

        case TriggerConditionKind::IfInputMuted: {
            const QString name = resolveCondScene(cond.sceneName);
            return !name.isEmpty() && isSceneMuted(name);
        }

        case TriggerConditionKind::IfInputUnmuted: {
            const QString name = resolveCondScene(cond.sceneName);
            return !name.isEmpty() && !isSceneMuted(name);
        }

        case TriggerConditionKind::IfRecordingActive:
            return obs_frontend_recording_active();

        case TriggerConditionKind::IfRecordingInactive:
            return !obs_frontend_recording_active();

        case TriggerConditionKind::IfStreamingActive:
            return obs_frontend_streaming_active();

        case TriggerConditionKind::IfStreamingInactive:
            return !obs_frontend_streaming_active();

        case TriggerConditionKind::IfVerticalRecordingActive:
            return verticalProgramManager_ && verticalProgramManager_->isRecordingActive();

        case TriggerConditionKind::IfVerticalRecordingInactive:
            return !verticalProgramManager_ || !verticalProgramManager_->isRecordingActive();

        case TriggerConditionKind::IfVerticalOverlayActive:
            return verticalProgramManager_ && verticalProgramManager_->config().independentOverlayActive;

        case TriggerConditionKind::IfVerticalOverlayInactive:
            return !verticalProgramManager_ || !verticalProgramManager_->config().independentOverlayActive;
        }
        return true;
    };

    if (rule.conditions.empty()) {
        if (rule.conditionKind == TriggerConditionKind::None) {
            return true;
        }
        TriggerConditionItem single;
        single.kind = rule.conditionKind;
        single.sceneName = rule.conditionSceneName;
        single.slot = rule.conditionSlot;
        return evalItem(single);
    }

    // Precedência booleana padrão: E agrupa termos, OU separa grupos
    bool groupResult = evalItem(rule.conditions[0]);
    for (size_t i = 1; i < rule.conditions.size(); ++i) {
        if (rule.conditions[i].joinOp == TriggerConditionJoin::Or) {
            if (groupResult) {
                return true;
            }
            groupResult = evalItem(rule.conditions[i]);
        } else {
            groupResult = groupResult && evalItem(rule.conditions[i]);
        }
    }
    return groupResult;
}

QString TriggerManager::resolveTargetSceneName(const TriggerRule &rule) const
{
    if (rule.targetSceneName == QLatin1String(kSelfSceneToken)) {
        return rule.sourceSceneName;
    }
    return rule.targetSceneName;
}

OBSWeakSource TriggerManager::resolveSceneWeakByName(const QString &sceneName) const
{
    if (sceneName.isEmpty()) {
        return {};
    }
    if (inputManager_) {
        for (const auto &entry : inputManager_->cachedEntries()) {
            if (entry.name == sceneName) {
                return entry.weakSource;
            }
        }
    }
    const QByteArray nameUtf8 = sceneName.toUtf8();
    OBSSourceAutoRelease src = obs_get_source_by_name(nameUtf8.constData());
    return src ? OBSGetWeakRef(src.Get()) : OBSWeakSource();
}

void TriggerManager::setSceneAudioMuted(const QString &sceneName, int mode)
{
    const OBSWeakSource weak = resolveSceneWeakByName(sceneName);
    if (!weak) {
        return;
    }
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(weak);
    if (!sceneSrc) {
        return;
    }

    bool appliedAny = false;
    if (audioBusManager_) {
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(weak);
        if (!chIds.empty()) {
            const auto &channels = audioBusManager_->channels();
            for (const QString &id : chIds) {
                for (const auto &ch : channels) {
                    if (ch.id != id) {
                        continue;
                    }
                    OBSSourceAutoRelease audioSrc = OBSGetStrongRef(ch.audioWeak);
                    if (audioSrc) {
                        const bool nextMuted = (mode == 2) ? !obs_source_muted(audioSrc.Get()) : (mode != 0);
                        obs_source_set_muted(audioSrc.Get(), nextMuted);
                        appliedAny = true;
                    }
                }
            }
        }
    }

    if (!appliedAny) {
        for (const OBSSource &audioSrc : findAudioSourcesForScene(sceneSrc.Get())) {
            const bool nextMuted = (mode == 2) ? !obs_source_muted(audioSrc.Get()) : (mode != 0);
            obs_source_set_muted(audioSrc.Get(), nextMuted);
        }
    }
}

void TriggerManager::startVolumeFade(const QString &sceneName, double targetDb, int durationMs)
{
    const OBSWeakSource weak = resolveSceneWeakByName(sceneName);
    if (!weak || !audioBusManager_) {
        return;
    }

    const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(weak);
    if (chIds.empty()) {
        return;
    }

    // Remove fade anterior do mesmo Input se existir
    activeVolumeFades_.erase(
        std::remove_if(activeVolumeFades_.begin(), activeVolumeFades_.end(),
                       [&sceneName](const ActiveVolumeFade &f) { return f.sceneName == sceneName; }),
        activeVolumeFades_.end());

    const float clampedTargetDb = std::isfinite(targetDb)
        ? std::clamp(static_cast<float>(targetDb), -60.0f, 0.0f)
        : -20.0f;
    if (durationMs <= 20) {
        const float targetLinear = dbToLinear(clampedTargetDb);
        for (const QString &id : chIds) {
            audioBusManager_->setChannelBaseLinearVolume(id, targetLinear);
        }
        return;
    }

    const float startLin = audioBusManager_->channelBaseVolume(chIds.front());
    ActiveVolumeFade fade;
    fade.sceneName = sceneName;
    fade.channelIds = chIds;
    fade.startDb = linearToDb(startLin);
    fade.targetDb = clampedTargetDb;
    fade.durationMs = durationMs;
    fade.elapsed.start();

    activeVolumeFades_.push_back(std::move(fade));
    syncMonitorTimers();
}

void TriggerManager::onVolumeFadeTick()
{
    if (shutDown_ || !audioBusManager_ || activeVolumeFades_.empty()) {
        syncMonitorTimers();
        return;
    }

    for (size_t i = 0; i < activeVolumeFades_.size();) {
        auto &fade = activeVolumeFades_[i];
        const qint64 elapsed = fade.elapsed.elapsed();
        const float t = (fade.durationMs > 0)
            ? std::clamp(static_cast<float>(elapsed) / static_cast<float>(fade.durationMs), 0.0f, 1.0f)
            : 1.0f;

        const float curDb = fade.startDb + (fade.targetDb - fade.startDb) * t;
        const float curLin = dbToLinear(curDb);
        for (const QString &chId : fade.channelIds) {
            audioBusManager_->setChannelBaseLinearVolume(chId, curLin);
        }

        if (t >= 1.0f) {
            activeVolumeFades_.erase(activeVolumeFades_.begin() + static_cast<ptrdiff_t>(i));
        } else {
            ++i;
        }
    }

    if (activeVolumeFades_.empty()) {
        syncMonitorTimers();
    }
}

void TriggerManager::clearCausalChain()
{
    causalRuleChain_.clear();
    awaitingTriggerPgmSwitch_ = false;
    awaitingTriggerPvwSwitch_ = false;
    inTriggerInducedPgmTransition_ = false;
    triggerSwitchExpireMs_ = 0;
}

bool TriggerManager::checkAndRecordAntiLoop(const TriggerRule &rule)
{
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const qint64 cutoffMs = nowMs - kAntiLoopWindowMs;

    while (!recentGlobalFiresMs_.empty() && recentGlobalFiresMs_.front() < cutoffMs) {
        recentGlobalFiresMs_.pop_front();
    }
    auto &ruleQueue = recentRuleFiresMs_[rule.id];
    while (!ruleQueue.empty() && ruleQueue.front() < cutoffMs) {
        ruleQueue.pop_front();
    }

    if (nowMs < globalLoopBlockedUntilMs_ || nowMs < ruleLoopBlockedUntilMs_.value(rule.id, 0)) {
        return false;
    }

    if (rule.allowLoop) {
        const qint64 runawayCutoff = nowMs - kAuthorizedRunawayWindowMs;
        int recent1s = 0;
        for (auto it = ruleQueue.crbegin(); it != ruleQueue.crend(); ++it) {
            if (*it >= runawayCutoff) {
                ++recent1s;
            } else {
                break;
            }
        }
        if (recent1s >= kMaxAuthorizedFiresPerSec) {
            ruleLoopBlockedUntilMs_.insert(rule.id, nowMs + kAntiLoopCooldownMs);
            clearCausalChain();
            appendLog(rule.sourceSceneName, i18n::tr("Triggers.Log.AntiLoopBlocked"), true);
            blog(LOG_WARNING,
                 "[InputSwitcher] Authorized loop exceeded %d fires/sec safety limit on '%s' (rule %s)",
                 kMaxAuthorizedFiresPerSec,
                 rule.sourceSceneName.toUtf8().constData(),
                 rule.id.toUtf8().constData());
            return false;
        }
        ruleQueue.push_back(nowMs);
        return true;
    }

    const bool causalCycle =
        causalRuleChain_.contains(rule.id) || causalRuleChain_.size() >= kMaxCausalChainSteps;
    const bool isNonSceneAudioRule = eventUsesAudioParams(rule.eventKind) &&
                                     !isSceneSwitchingAction(rule.actionKind);
    const bool ruleExceeded =
        !isNonSceneAudioRule && static_cast<int>(ruleQueue.size()) >= kMaxRuleFiresPerWindow;
    const bool globalExceeded =
        static_cast<int>(recentGlobalFiresMs_.size()) >= kMaxGlobalFiresPerWindow;

    if (causalCycle || ruleExceeded || globalExceeded) {
        ruleLoopBlockedUntilMs_.insert(rule.id, nowMs + kAntiLoopCooldownMs);
        if (globalExceeded) {
            globalLoopBlockedUntilMs_ = nowMs + kAntiLoopCooldownMs;
        }
        for (auto it = pendingDelays_.begin(); it != pendingDelays_.end();) {
            if (it->ruleId == rule.id) {
                if (it->timer) {
                    it->timer->stop();
                    it->timer->deleteLater();
                }
                it = pendingDelays_.erase(it);
            } else {
                ++it;
            }
        }
        clearCausalChain();
        appendLog(rule.sourceSceneName, i18n::tr("Triggers.Log.AntiLoopBlocked"), true);
        blog(LOG_WARNING,
             "[InputSwitcher] Trigger anti-loop blocked cyclic execution on '%s' (rule %s)",
             rule.sourceSceneName.toUtf8().constData(),
             rule.id.toUtf8().constData());
        return false;
    }

    if (!isNonSceneAudioRule) {
        ruleQueue.push_back(nowMs);
    }
    recentGlobalFiresMs_.push_back(nowMs);
    return true;
}

void TriggerManager::executeRuleAction(const TriggerRule &rule, const QString &reasonSuffix)
{
    if (shutDown_ || executionDepth_ >= kMaxExecutionDepth) {
        if (executionDepth_ >= kMaxExecutionDepth) {
            appendLog(rule.sourceSceneName, i18n::tr("Triggers.Log.AntiLoopBlocked"), true);
        }
        return;
    }
    if (isRuleBlockedByLicense(rule.id)) {
        return;
    }
    if (!checkAndRecordAntiLoop(rule)) {
        return;
    }

    if (isSceneSwitchingAction(rule.actionKind)) {
        causalRuleChain_.append(rule.id);
        triggerSwitchExpireMs_ = QDateTime::currentMSecsSinceEpoch() + 12000;
        if (rule.actionKind == TriggerActionKind::SendToPreview) {
            awaitingTriggerPvwSwitch_ = true;
        } else {
            awaitingTriggerPgmSwitch_ = true;
        }
    }

    struct DepthGuard {
        int &d;
        explicit DepthGuard(int &depth) : d(depth) { ++d; }
        ~DepthGuard() { --d; }
    } depthGuard(executionDepth_);

    const QString targetName = resolveTargetSceneName(rule);
    QString detailText;

    switch (rule.actionKind) {
    case TriggerActionKind::CutToTarget:
        if (targetName.isEmpty()) {
            if (centerTransitionPanel_) {
                centerTransitionPanel_->executeTransitionCut();
            }
            detailText = i18n::tr("Triggers.Log.CutToPreview");
        } else if (inputManager_) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                inputManager_->cutToProgram(targetWeak);
                detailText = i18n::trFmt("Triggers.Log.CutToInput", targetName);
            }
        }
        break;

    case TriggerActionKind::FadeToTarget: {
        const int dur = (rule.actionDurationMs > 0) ? rule.actionDurationMs : -1;
        if (!targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                OBSSourceAutoRelease targetSrc = OBSGetStrongRef(targetWeak);
                if (targetSrc) {
                    if (obs_frontend_preview_program_mode_active()) {
                        obs_frontend_set_current_preview_scene(targetSrc.Get());
                    }
                }
            }
        }
        if (centerTransitionPanel_) {
            centerTransitionPanel_->executeTransitionFade(dur);
        }
        detailText = targetName.isEmpty()
            ? i18n::trFmt("Triggers.Log.FadeToPreview", rule.actionDurationMs)
            : i18n::trFmt("Triggers.Log.FadeToInput", targetName, rule.actionDurationMs);
        break;
    }

    case TriggerActionKind::MergeToTarget:
        if (!targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                OBSSourceAutoRelease targetSrc = OBSGetStrongRef(targetWeak);
                if (targetSrc && obs_frontend_preview_program_mode_active()) {
                    obs_frontend_set_current_preview_scene(targetSrc.Get());
                }
            }
        }
        if (centerTransitionPanel_) {
            centerTransitionPanel_->executeTransitionMerge();
        }
        detailText = targetName.isEmpty()
            ? i18n::tr("Triggers.Log.MergeToPreview")
            : i18n::trFmt("Triggers.Log.MergeToInput", targetName);
        break;

    case TriggerActionKind::ReturnToPreviousPgmCut:
        if (!previousProgramSceneName_.isEmpty() && inputManager_) {
            if (const OBSWeakSource prevWeak = resolveSceneWeakByName(previousProgramSceneName_)) {
                inputManager_->cutToProgram(prevWeak);
                detailText = i18n::trFmt("Triggers.Log.ReturnCutTo", previousProgramSceneName_);
            }
        }
        break;

    case TriggerActionKind::ReturnToPreviousPgmFade:
        if (!previousProgramSceneName_.isEmpty()) {
            if (const OBSWeakSource prevWeak = resolveSceneWeakByName(previousProgramSceneName_)) {
                OBSSourceAutoRelease prevSrc = OBSGetStrongRef(prevWeak);
                if (prevSrc && obs_frontend_preview_program_mode_active()) {
                    obs_frontend_set_current_preview_scene(prevSrc.Get());
                }
                if (centerTransitionPanel_) {
                    centerTransitionPanel_->executeTransitionFade(
                        rule.actionDurationMs > 0 ? rule.actionDurationMs : -1);
                }
                detailText = i18n::trFmt("Triggers.Log.ReturnFadeTo", previousProgramSceneName_);
            }
        }
        break;

    case TriggerActionKind::SendToPreview:
        if (inputManager_ && !targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                inputManager_->sendToPreview(targetWeak);
                detailText = i18n::trFmt("Triggers.Log.SendToPreview", targetName);
            }
        }
        break;

    case TriggerActionKind::QuickPlayInput:
        if (!targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                if (inputManager_ && inputManager_->playlistController() &&
                    inputManager_->playlistController()->isPlaylistScene(targetWeak)) {
                    const PlaylistSnapshot snap = inputManager_->playlistController()->snapshot(targetWeak);
                    if (!snap.items.empty()) {
                        inputManager_->playlistController()->playItemAt(targetWeak, std::max(0, snap.currentIndex));
                    }
                } else {
                    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
                    for (const OBSSource &ms : findMediaSourcesForScene(sceneSrc.Get())) {
                        obs_source_media_restart(ms.Get());
                    }
                }
                if (inputManager_) {
                    inputManager_->cutToProgram(targetWeak);
                }
                detailText = i18n::trFmt("Triggers.Log.QuickPlay", targetName);
            }
        }
        break;

    case TriggerActionKind::DskOnAir:
        if (dskEngine_) {
            dskEngine_->setSlotOnAir(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1), true);
            detailText = i18n::trFmt("Triggers.Log.DskOn", rule.actionSlot + 1);
        }
        break;

    case TriggerActionKind::DskOffAir:
        if (dskEngine_) {
            dskEngine_->setSlotOnAir(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1), false);
            detailText = i18n::trFmt("Triggers.Log.DskOff", rule.actionSlot + 1);
        }
        break;

    case TriggerActionKind::DskToggle:
        if (dskEngine_) {
            dskEngine_->toggleSlotOnAir(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1));
            detailText = i18n::trFmt("Triggers.Log.DskToggle", rule.actionSlot + 1);
        }
        break;

    case TriggerActionKind::DskClearAll:
        if (dskEngine_) {
            dskEngine_->clearAll(false);
            detailText = i18n::tr("Triggers.Log.DskAllOff");
        }
        break;

    case TriggerActionKind::DskAssignInput:
        if (dskEngine_ && !targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                dskEngine_->assignSlot(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1), targetWeak);
                detailText = i18n::trFmt("Triggers.Log.DskAssign", targetName, rule.actionSlot + 1);
            }
        }
        break;

    case TriggerActionKind::AudioMuteInput:
        if (!targetName.isEmpty()) {
            setSceneAudioMuted(targetName, 1);
            detailText = i18n::trFmt("Triggers.Log.MuteInput", targetName);
        }
        break;

    case TriggerActionKind::AudioUnmuteInput:
        if (!targetName.isEmpty()) {
            setSceneAudioMuted(targetName, 0);
            detailText = i18n::trFmt("Triggers.Log.UnmuteInput", targetName);
        }
        break;

    case TriggerActionKind::AudioToggleMuteInput:
        if (!targetName.isEmpty()) {
            setSceneAudioMuted(targetName, 2);
            detailText = i18n::trFmt("Triggers.Log.ToggleMuteInput", targetName);
        }
        break;

    case TriggerActionKind::AudioVolumeFadeInput:
        if (!targetName.isEmpty()) {
            startVolumeFade(targetName, rule.actionValueDb, rule.actionDurationMs);
            detailText = i18n::trFmt(
                "Triggers.Log.AudioFade",
                targetName,
                QString::number(rule.actionValueDb, 'f', 1),
                rule.actionDurationMs);
        }
        break;

    case TriggerActionKind::AudioBusMute:
        if (audioBusManager_) {
            const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
            const bool nextMuted = (rule.actionMode == 2)
                ? !audioBusManager_->isBusMuted(busIdx)
                : (rule.actionMode != 0);
            audioBusManager_->setBusMuted(busIdx, nextMuted);
            detailText = nextMuted
                ? i18n::trFmt("Triggers.Log.MuteBus", AudioBusManager::busShortLabel(busIdx))
                : i18n::trFmt("Triggers.Log.UnmuteBus", AudioBusManager::busShortLabel(busIdx));
        }
        break;

    case TriggerActionKind::AudioRouteInputToBus:
        if (audioBusManager_ && !targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
                const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
                const auto &channels = audioBusManager_->channels();
                for (const QString &id : chIds) {
                    bool currentlyRouted = false;
                    for (const auto &ch : channels) {
                        if (ch.id == id) {
                            currentlyRouted = (ch.desiredBusMask & (1u << busIdx)) != 0;
                            break;
                        }
                    }
                    const bool enable = (rule.actionMode == 2) ? !currentlyRouted : (rule.actionMode != 0);
                    audioBusManager_->setChannelBusEnabled(id, busIdx, enable);
                }
                detailText = i18n::trFmt("Triggers.Log.RouteBus", targetName, AudioBusManager::busShortLabel(busIdx));
            }
        }
        break;

    case TriggerActionKind::AudioSetAfv:
        if (audioBusManager_ && !targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                const bool nextAfv = (rule.actionMode == 2)
                    ? !audioBusManager_->isSceneAfvEnabled(targetWeak)
                    : (rule.actionMode != 0);
                audioBusManager_->setSceneAfvEnabled(targetWeak, nextAfv);
                detailText = i18n::trFmt(
                    "Triggers.Log.AfvState",
                    targetName,
                    nextAfv ? i18n::tr("Common.On") : i18n::tr("Common.Off"));
            }
        }
        break;

    case TriggerActionKind::MediaPlay:
    case TriggerActionKind::MediaPause:
    case TriggerActionKind::MediaRestart:
    case TriggerActionKind::MediaCueFirstFrame:
    case TriggerActionKind::MediaSetLoop:
        if (!targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
                if (pl && pl->isPlaylistScene(targetWeak)) {
                    const PlaylistSnapshot snap = pl->snapshot(targetWeak);
                    if (rule.actionKind == TriggerActionKind::MediaPlay) {
                        pl->play(targetWeak);
                    } else if (rule.actionKind == TriggerActionKind::MediaPause) {
                        pl->pause(targetWeak);
                    } else if (rule.actionKind == TriggerActionKind::MediaRestart) {
                        if (snap.playing && !snap.paused) {
                            pl->restartCurrentItem(targetWeak);
                        } else {
                            pl->playItemAt(targetWeak, std::max(0, snap.currentIndex));
                        }
                    } else if (rule.actionKind == TriggerActionKind::MediaCueFirstFrame) {
                        pl->stop(targetWeak);
                    } else if (rule.actionKind == TriggerActionKind::MediaSetLoop) {
                        const bool nextLoop = (rule.actionMode == 2) ? !snap.loopPlaylist : (rule.actionMode != 0);
                        pl->setLoopPlaylist(targetWeak, nextLoop);
                    }
                } else {
                    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
                    for (const OBSSource &ms : findMediaSourcesForScene(sceneSrc.Get())) {
                        if (rule.actionKind == TriggerActionKind::MediaPlay) {
                            obs_source_media_play_pause(ms.Get(), false);
                        } else if (rule.actionKind == TriggerActionKind::MediaPause) {
                            obs_source_media_play_pause(ms.Get(), true);
                        } else if (rule.actionKind == TriggerActionKind::MediaRestart) {
                            obs_source_media_restart(ms.Get());
                        } else if (rule.actionKind == TriggerActionKind::MediaCueFirstFrame) {
                            const enum obs_media_state st = obs_source_media_get_state(ms.Get());
                            if (st == OBS_MEDIA_STATE_NONE || st == OBS_MEDIA_STATE_STOPPED || st == OBS_MEDIA_STATE_ENDED) {
                                obs_source_media_restart(ms.Get());
                                OBSWeakSource msWeak = OBSGetWeakRef(ms.Get());
                                QPointer<TriggerManager> guard(this);
                                QTimer::singleShot(60, this, [guard, msWeak]() {
                                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                                        return;
                                    }
                                    OBSSourceAutoRelease s = OBSGetStrongRef(msWeak);
                                    if (s) {
                                        obs_source_media_set_time(s.Get(), 0);
                                        obs_source_media_play_pause(s.Get(), true);
                                    }
                                });
                            } else {
                                obs_source_media_set_time(ms.Get(), 0);
                                obs_source_media_play_pause(ms.Get(), true);
                            }
                        } else if (rule.actionKind == TriggerActionKind::MediaSetLoop) {
                            OBSDataAutoRelease settings = obs_source_get_settings(ms.Get());
                            if (settings) {
                                const bool cur = obs_data_get_bool(settings.Get(), "looping");
                                const bool next = (rule.actionMode == 2) ? !cur : (rule.actionMode != 0);
                                obs_data_set_bool(settings.Get(), "looping", next);
                                obs_source_update(ms.Get(), settings.Get());
                            }
                        }
                    }
                }
                detailText = QStringLiteral("%1 (%2)").arg(actionDisplayName(rule.actionKind), targetName);
            }
        }
        break;

    case TriggerActionKind::PlaylistNextItem:
    case TriggerActionKind::PlaylistPrevItem:
    case TriggerActionKind::PlaylistJumpToItem:
        if (inputManager_ && inputManager_->playlistController() && !targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                PlaylistController *pl = inputManager_->playlistController();
                if (rule.actionKind == TriggerActionKind::PlaylistNextItem) {
                    pl->nextItem(targetWeak);
                } else if (rule.actionKind == TriggerActionKind::PlaylistPrevItem) {
                    pl->previousItem(targetWeak);
                } else {
                    pl->playItemAt(targetWeak, std::max(0, rule.actionSlot));
                }
                detailText = QStringLiteral("%1 (%2)").arg(actionDisplayName(rule.actionKind), targetName);
            }
        }
        break;

    case TriggerActionKind::LayerSetVisible:
    case TriggerActionKind::LayerSetSource:
        if (!targetName.isEmpty()) {
            if (const OBSWeakSource targetWeak = resolveSceneWeakByName(targetName)) {
                InputLayerManager layerMgr(targetWeak, nullptr, false);
                const int slotIdx = std::clamp(rule.actionSlot, 0, InputLayerManager::kLayerSlotCount - 1);
                if (rule.actionKind == TriggerActionKind::LayerSetVisible) {
                    const auto &infos = layerMgr.slotsInfo();
                    const bool curVis = infos[static_cast<size_t>(slotIdx)].visible;
                    const bool nextVis = (rule.actionMode == 2) ? !curVis : (rule.actionMode != 0);
                    layerMgr.setSlotVisible(slotIdx, nextVis);
                    detailText = i18n::trFmt(
                        "Triggers.Log.LayerVisibility",
                        slotIdx + 1,
                        targetName,
                        nextVis ? i18n::tr("Triggers.Log.LayerVisible")
                                : i18n::tr("Triggers.Log.LayerHidden"));
                } else {
                    layerMgr.setSlotSource(slotIdx, rule.actionSecondaryName);
                    detailText = i18n::trFmt(
                        "Triggers.Log.LayerSetSource",
                        slotIdx + 1,
                        targetName,
                        rule.actionSecondaryName);
                }
            }
        }
        break;

    case TriggerActionKind::TriggerSetInputEnabled:
        if (!targetName.isEmpty()) {
            const bool nextEnabled = (rule.actionMode == 2)
                ? !isInputTriggersEnabled(targetName)
                : (rule.actionMode != 0);
            setInputTriggersEnabled(targetName, nextEnabled);
            detailText = i18n::trFmt(
                "Triggers.Log.InputTriggersState",
                targetName,
                nextEnabled ? i18n::tr("Common.StatusActive") : i18n::tr("Common.StatusPaused"));
        }
        break;

    case TriggerActionKind::TriggerResetInputCounts:
        if (!targetName.isEmpty()) {
            resetInputCounts(targetName);
            detailText = i18n::trFmt("Triggers.Log.ResetCounters", targetName);
        }
        break;

    case TriggerActionKind::VideoOutputSetSource:
        if (videoOutputManager_) {
            const int outSlot = videoOutputManager_->resolveSlotIndex(rule.actionSlot);
            VideoOutputSlotConfig cfg = videoOutputManager_->slotConfig(outSlot);
            const int kindInt = std::clamp(rule.actionSubSlot, 0, 4);
            cfg.sourceKind = static_cast<VideoOutputSourceKind>(kindInt);
            if (cfg.sourceKind == VideoOutputSourceKind::Input) {
                cfg.sourceName = targetName;
            }
            videoOutputManager_->updateSlotConfig(outSlot, cfg);
            detailText = i18n::trFmt("Triggers.Log.VideoOutputConfigured",
                                     videoOutputManager_->slotDisplayLabel(outSlot));
        }
        break;

    case TriggerActionKind::VideoOutputSetDsk:
        if (videoOutputManager_) {
            const int outSlot = videoOutputManager_->resolveSlotIndex(rule.actionSlot);
            const int dskSlot = std::clamp(rule.actionSubSlot, 0, DskEngine::kSlotCount - 1);
            VideoOutputSlotConfig cfg = videoOutputManager_->slotConfig(outSlot);
            const uint8_t bit = static_cast<uint8_t>(1u << dskSlot);
            const bool cur = (cfg.dskMask & bit) != 0;
            const bool next = (rule.actionMode == 2) ? !cur : (rule.actionMode != 0);
            if (next) {
                cfg.dskMask |= bit;
            } else {
                cfg.dskMask &= static_cast<uint8_t>(~bit);
            }
            videoOutputManager_->updateSlotConfig(outSlot, cfg);
            const QString slotText = VideoOutputManager::isVirtualCamSlot(outSlot)
                ? i18n::tr("VideoOutputs.VirtualCamera")
                : QString::number(outSlot + 1);
            detailText = i18n::trFmt(
                "Triggers.Log.VideoOutputDsk",
                slotText,
                dskSlot + 1,
                next ? i18n::tr("Common.On") : i18n::tr("Common.Off"));
        }
        break;

    case TriggerActionKind::ObsSetRecording: {
        const bool active = obs_frontend_recording_active();
        const bool want = (rule.actionMode == 2) ? !active : (rule.actionMode != 0);
        if (want && !active) {
            obs_frontend_recording_start();
        } else if (!want && active) {
            obs_frontend_recording_stop();
        }
        detailText = want ? i18n::tr("Triggers.Log.StartRecording") : i18n::tr("Triggers.Log.StopRecording");
        break;
    }

    case TriggerActionKind::ObsSetStreaming: {
        const bool active = obs_frontend_streaming_active();
        const bool want = (rule.actionMode == 2) ? !active : (rule.actionMode != 0);
        if (want && !active) {
            obs_frontend_streaming_start();
        } else if (!want && active) {
            obs_frontend_streaming_stop();
        }
        detailText = want ? i18n::tr("Triggers.Log.StartStreaming") : i18n::tr("Triggers.Log.StopStreaming");
        break;
    }

    case TriggerActionKind::MultistreamStartAll:
        if (multistreamManager_) {
            multistreamManager_->startAllTargets();
        }
        detailText = i18n::tr("Triggers.Log.MultistreamStartAll");
        break;

    case TriggerActionKind::MultistreamStopAll:
        if (multistreamManager_) {
            multistreamManager_->stopAllTargets();
        }
        detailText = i18n::tr("Triggers.Log.MultistreamStopAll");
        break;

    case TriggerActionKind::MultistreamSetTarget: {
        if (multistreamManager_) {
            const int idx = std::clamp(rule.actionSlot, 0, MultistreamManager::kMaxTargets - 1);
            const bool active = multistreamManager_->isTargetActive(idx);
            const bool want = (rule.actionMode == 2) ? !active : (rule.actionMode != 0);
            if (multistreamManager_->isValidTargetIndex(idx)) {
                multistreamManager_->setTargetActive(idx, want);
            }
            const QString label = multistreamManager_->isValidTargetIndex(idx)
                ? multistreamManager_->targetDisplayLabel(idx)
                : i18n::trFmt("Common.MultistreamTargetN", idx + 1);
            detailText = i18n::trFmt("Triggers.Log.MultistreamSetTarget",
                                     label,
                                     want ? i18n::tr("Common.Start") : i18n::tr("Common.Stop"));
        }
        break;
    }

    case TriggerActionKind::VerticalSetRecording: {
        if (verticalProgramManager_) {
            const bool active = verticalProgramManager_->isRecordingActive();
            const bool want = (rule.actionMode == 2) ? !active : (rule.actionMode != 0);
            if (want && !active) {
                verticalProgramManager_->startRecording();
            } else if (!want && active) {
                verticalProgramManager_->stopRecording(false);
            }
            detailText = want
                ? i18n::tr("Triggers.Log.VerticalStartRecording")
                : i18n::tr("Triggers.Log.VerticalStopRecording");
        }
        break;
    }

    case TriggerActionKind::VerticalSetOverlay: {
        if (verticalProgramManager_) {
            const bool active = verticalProgramManager_->config().independentOverlayActive;
            const bool want = (rule.actionMode == 2) ? !active : (rule.actionMode != 0);
            verticalProgramManager_->setIndependentOverlayActive(want);
            detailText = i18n::trFmt("Triggers.Log.VerticalSetOverlay",
                                     want ? i18n::tr("Common.On") : i18n::tr("Common.Off"));
        }
        break;
    }

    case TriggerActionKind::VerticalSetFraming: {
        if (verticalProgramManager_) {
            const auto mode = obs_inputswitcher::safeEnumFromInt(
                rule.actionSubSlot,
                VerticalFramingMode::CropFill,
                VerticalFramingMode::FitSolid,
                VerticalFramingMode::CropFill);
            bool usingOv = false;
            VerticalFramingConfig next = verticalProgramManager_->effectiveFramingForActiveSource(&usingOv);
            next.mode = mode;
            verticalProgramManager_->setActiveFramingQuick(next, usingOv);
            const char *modeKey = (mode == VerticalFramingMode::FitBlur)
                ? "Vertical.Framing.FitBlur"
                : (mode == VerticalFramingMode::FitSolid ? "Vertical.Framing.FitSolid" : "Vertical.Framing.CropFill");
            detailText = i18n::trFmt("Triggers.Log.VerticalSetFraming", i18n::tr(modeKey));
        }
        break;
    }

    case TriggerActionKind::VerticalSetSourceMode: {
        if (verticalProgramManager_) {
            const auto mode = obs_inputswitcher::safeEnumFromInt(
                rule.actionSubSlot,
                VerticalSourceMode::FollowProgram,
                VerticalSourceMode::FixedInput,
                VerticalSourceMode::FollowProgram);
            if (mode == VerticalSourceMode::FixedInput && !targetName.isEmpty()) {
                verticalProgramManager_->setFixedInputName(targetName);
            }
            verticalProgramManager_->setSourceMode(mode);
            detailText = (mode == VerticalSourceMode::FixedInput)
                ? i18n::trFmt("Triggers.Log.VerticalSourceFixed", targetName)
                : i18n::tr("Triggers.Log.VerticalSourceFollowPgm");
        }
        break;
    }
    }

    if (detailText.isEmpty()) {
        detailText = actionDisplayName(rule.actionKind);
    }
    const QString fullDesc = reasonSuffix.isEmpty()
        ? QStringLiteral("%1 -> %2").arg(eventDisplayName(rule.eventKind), detailText)
        : QStringLiteral("%1 (%2) -> %3").arg(eventDisplayName(rule.eventKind), reasonSuffix, detailText);
    appendLog(rule.sourceSceneName, fullDesc, false);
}

void TriggerManager::appendLog(const QString &sourceScene, const QString &desc, bool skippedByCondition)
{
    TriggerLogEntry entry;
    entry.timestampText = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    entry.sourceSceneName = sourceScene;
    entry.description = desc;
    entry.skippedByCondition = skippedByCondition;

    recentLogs_.insert(recentLogs_.begin(), entry);
    if (static_cast<int>(recentLogs_.size()) > kMaxLogEntries) {
        recentLogs_.resize(kMaxLogEntries);
    }

    emit ruleFired(entry);
    emit logsChanged();
}

obs_data_t *TriggerManager::buildSaveRootObsData() const
{
    obs_data_t *root = obs_data_create();
    obs_data_set_bool(root, "global_enabled", globalEnabled_);

    OBSDataArrayAutoRelease disabledArr = obs_data_array_create();
    for (const QString &name : disabledInputs_) {
        OBSDataAutoRelease item = obs_data_create();
        const QByteArray utf8 = name.toUtf8();
        obs_data_set_string(item.Get(), "name", utf8.constData());
        obs_data_array_push_back(disabledArr.Get(), item.Get());
    }
    obs_data_set_array(root, "disabled_inputs", disabledArr.Get());

    OBSDataArrayAutoRelease rulesArr = obs_data_array_create();
    for (const auto &r : rules_) {
        OBSDataAutoRelease obj = obs_data_create();
        writeRuleToObsData(obj.Get(), r);
        obs_data_array_push_back(rulesArr.Get(), obj.Get());
    }
    obs_data_set_array(root, "rules", rulesArr.Get());
    return root;
}

void TriggerManager::applyLoadedRootData(obs_data_t *root)
{
    globalEnabled_ = true;
    disabledInputs_.clear();
    rules_.clear();

    if (!root) {
        return;
    }

    if (obs_data_has_user_value(root, "global_enabled")) {
        globalEnabled_ = obs_data_get_bool(root, "global_enabled");
    }

    OBSDataArrayAutoRelease disabledArr = obs_data_get_array(root, "disabled_inputs");
    if (disabledArr) {
        const size_t count = obs_inputswitcher::safeClampCount(
            obs_data_array_count(disabledArr.Get()),
            static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems));
        for (size_t i = 0; i < count; ++i) {
            OBSDataAutoRelease item = obs_data_array_item(disabledArr.Get(), i);
            const QString name = item ? QString::fromUtf8(obs_data_get_string(item.Get(), "name")) : QString();
            if (!name.isEmpty()) {
                disabledInputs_.insert(name);
            }
        }
    }

    OBSDataArrayAutoRelease rulesArr = obs_data_get_array(root, "rules");
    if (rulesArr) {
        const size_t count = obs_inputswitcher::safeClampCount(
            obs_data_array_count(rulesArr.Get()),
            static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems));
        rules_.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            OBSDataAutoRelease item = obs_data_array_item(rulesArr.Get(), i);
            if (item) {
                TriggerRule r = readRuleFromObsData(item.Get());
                if (!r.sourceSceneName.isEmpty()) {
                    rules_.push_back(std::move(r));
                }
            }
        }
    }
}

void TriggerManager::scheduleSaveCollectionState()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    savePending_ = true;
    if (saveDebounceTimer_) {
        saveDebounceTimer_->start(kSaveDebounceMs);
    } else {
        flushPendingCollectionSave();
    }
}

void TriggerManager::flushPendingCollectionSave()
{
    if (!savePending_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    savePending_ = false;
    if (saveDebounceTimer_ && saveDebounceTimer_->isActive()) {
        saveDebounceTimer_->stop();
    }
    saveCollectionStateToSettings();
}

void TriggerManager::saveCollectionStateToSettings() const
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    OBSDataAutoRelease root = buildSaveRootObsData();
    const char *rawJson = root ? obs_data_get_json(root.Get()) : nullptr;
    if (!rawJson) {
        return;
    }

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString key = QStringLiteral("triggerCollectionStateV2/%1").arg(currentObsCollectionKey());
    settings.setValue(key, QByteArray(rawJson));
}

bool TriggerManager::loadCollectionStateFromSettings()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString keyV2 = QStringLiteral("triggerCollectionStateV2/%1").arg(currentObsCollectionKey());
    QByteArray rawJson = settings.value(keyV2).toByteArray();
    if (rawJson.isEmpty()) {
        const QString legacyKey = QStringLiteral("triggerCollectionState/%1").arg(legacyObsCollectionKeySha1());
        rawJson = settings.value(legacyKey).toByteArray();
    }
    if (rawJson.isEmpty()) {
        return false;
    }

    QString parseErr;
    OBSDataAutoRelease root = obs_inputswitcher::parseObsJsonBounded(
        rawJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
    if (!root) {
        if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid saved triggers JSON: %s",
                 parseErr.toUtf8().constData());
        }
        return false;
    }

    applyLoadedRootData(root.Get());
    loadedFromObsDataThisCollection_ = false;
    return true;
}

void TriggerManager::onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("TriggerManager::onEarlySaveCallback", [&]() {
        (void)privateData;
        if (!saveData) {
            return;
        }

        if (saving) {
            if (s_activeTriggerManager && !s_activeTriggerManager->shutDown_.load(std::memory_order_acquire)) {
                s_activeTriggerManager->savePending_ = false;
                if (s_activeTriggerManager->saveDebounceTimer_ &&
                    QThread::currentThread() == s_activeTriggerManager->thread()) {
                    s_activeTriggerManager->saveDebounceTimer_->stop();
                }
                OBSDataAutoRelease root = s_activeTriggerManager->buildSaveRootObsData();
                if (root) {
                    obs_data_set_obj(saveData, kSaveRootKey, root.Get());
                }
                s_activeTriggerManager->saveCollectionStateToSettings();
            }
            return;
        }

        OBSDataAutoRelease root = obs_data_get_obj(saveData, kSaveRootKey);
        const char *rawJson = root ? obs_data_get_json(root.Get()) : nullptr;
        const QByteArray jsonCopy = rawJson ? QByteArray(rawJson) : QByteArray();

        if (!s_activeTriggerManager || s_activeTriggerManager->shutDown_.load(std::memory_order_acquire)) {
            s_pendingTriggersLoadedJson = jsonCopy;
            return;
        }

        auto applyNow = [](TriggerManager *mgr, const QByteArray &json) {
            if (!mgr || mgr->shutDown_.load(std::memory_order_acquire)) {
                return;
            }
            if (!json.isEmpty()) {
                QString parseErr;
                OBSDataAutoRelease parsed = obs_inputswitcher::parseObsJsonBounded(
                    json, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
                if (parsed) {
                    mgr->applyLoadedRootData(parsed.Get());
                    mgr->loadedFromObsDataThisCollection_ = true;
                } else if (!parseErr.isEmpty()) {
                    blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid collection triggers JSON: %s",
                         parseErr.toUtf8().constData());
                }
            }
            if (mgr->rules_.empty()) {
                mgr->loadCollectionStateFromSettings();
            }
            mgr->rebuildAudioMonitors();
            mgr->rebuildMediaEndSignals();
            mgr->syncMonitorTimers();
            emit mgr->triggersChanged();
        };

        if (QThread::currentThread() == s_activeTriggerManager->thread()) {
            applyNow(s_activeTriggerManager, jsonCopy);
        } else {
            QPointer<TriggerManager> guard(s_activeTriggerManager);
            QMetaObject::invokeMethod(
                s_activeTriggerManager,
                [guard, jsonCopy, applyNow]() { applyNow(guard.data(), jsonCopy); },
                Qt::QueuedConnection);
        }
    });
}
