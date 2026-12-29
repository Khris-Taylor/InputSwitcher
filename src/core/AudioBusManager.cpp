#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/FilterClipboard.hpp"
#include "core/I18n.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/ObsCompat.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"

#include <QDateTime>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QSettings>
#include <QStringList>
#include <QThread>
#include <QTimer>

#include <util/platform.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

static_assert(MAX_AUDIO_CHANNELS <= MAX_AV_PLANES, "MAX_AUDIO_CHANNELS exceeds MAX_AV_PLANES");

namespace {

constexpr const char *kSaveRootKey = "inputswitcher_audio";
constexpr const char *kAfvKey = "afv";
constexpr const char *kMonitorKey = "monitor";
constexpr const char *kCollapsedKey = "channel_collapsed";
constexpr const char *kChannelOrderKey = "channel_order";
constexpr const char *kBusFiltersKey = "bus_filters";
constexpr const char *kMixersKey = "desired_mixers";
constexpr const char *kBusMutedKey = "bus_muted";

bool checkAudioBusEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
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
constexpr const char *kBusCollapsedKey = "bus_collapsed";
constexpr const char *kBusRouteToMKey = "bus_route_to_m";
constexpr const char *kBusFadersKey = "bus_faders";
constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kOffAirRouterSourceId = "inputswitcher_offair_audio_router";
constexpr const char *kBusFxHostSourceId = "inputswitcher_bus_fx_host";
constexpr uint32_t kOffAirAudioOutputChannelA = 31;
constexpr uint32_t kOffAirAudioOutputChannelB = 32;
constexpr uint32_t kManagedBusBitsMask = 0x3Fu; // Bits 0..5 (M, A, B, C, D, E)
constexpr float kMinDb = -60.0f;
constexpr int kSaveDebounceMs = 400;
constexpr int kReprioritizeDelayMs = 150;
constexpr size_t kMaxOffAirSampleRate = 384000;

constexpr const char *kAsioOutputId = "asio_output";
constexpr const char *kAsioOutputName = "asio_output";

struct ObsPropertiesGuard {
    obs_properties_t *props = nullptr;
    explicit ObsPropertiesGuard(obs_properties_t *p = nullptr) noexcept : props(p) {}
    ~ObsPropertiesGuard()
    {
        if (props) {
            obs_properties_destroy(props);
        }
    }
    ObsPropertiesGuard(const ObsPropertiesGuard &) = delete;
    ObsPropertiesGuard &operator=(const ObsPropertiesGuard &) = delete;
    obs_properties_t *get() const noexcept { return props; }
    explicit operator bool() const noexcept { return props != nullptr; }
};

bool hasAsioOutputType()
{
    size_t idx = 0;
    const char *id = nullptr;
    while (obs_enum_output_types(idx++, &id)) {
        if (id && std::strcmp(id, kAsioOutputId) == 0) {
            return true;
        }
    }
    return false;
}

QString asioChannelKey(int idx)
{
    return QStringLiteral("device_ch%1").arg(idx);
}

bool isAsioMonitoringTrack(int trackIdx) noexcept
{
    return trackIdx == AudioBusManager::kAsioMonitoringTrackIndex;
}

bool crossesAsioMonitoringBoundary(int oldTrack, int newTrack) noexcept
{
    return oldTrack != newTrack && (isAsioMonitoringTrack(oldTrack) || isAsioMonitoringTrack(newTrack));
}

bool isValidAsioDeviceRoute(int64_t encoded)
{
    if (encoded < 0) {
        return true;
    }
    int trackIdx = -1;
    int chIdx = -1;
    return AudioBusManager::decodeAsioRoute(encoded, trackIdx, chIdx);
}

bool s_audioEarlySaveRegistered = false;
bool s_offAirRouterRegistered = false;
bool s_busFxHostRegistered = false;
AudioBusManager *s_activeAudioBusManager = nullptr;
std::atomic<AudioBusManager *> s_offAirRouterOwner{nullptr};
QByteArray s_pendingAudioLoadedJson;

uint32_t findAvailableOffAirChannel(uint32_t preferred, uint32_t excludeChannel, obs_source_t *ownSource)
{
    auto isUsable = [&](uint32_t ch) -> bool {
        if (ch == excludeChannel || ch >= MAX_CHANNELS) {
            return false;
        }
        OBSSourceAutoRelease cur = obs_get_output_source(ch);
        return !cur || cur.Get() == ownSource;
    };

    if (isUsable(preferred)) {
        return preferred;
    }
    for (uint32_t ch = 33; ch <= 47 && ch < MAX_CHANNELS; ++ch) {
        if (isUsable(ch)) {
            return ch;
        }
    }
    for (uint32_t ch = 30; ch >= 24; --ch) {
        if (isUsable(ch)) {
            return ch;
        }
    }
    blog(LOG_WARNING, "[InputSwitcher] Preferred off-air audio channel %u occupied; reusing preferred slot", preferred);
    return preferred;
}

inline float sanitizeGain(float v) noexcept
{
    return std::isfinite(v) ? v : 0.0f;
}

inline float sanitizeSample(float v) noexcept
{
    return std::isfinite(v) ? v : 0.0f;
}

inline float sanitizeClampedSample(float v) noexcept
{
    return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
}

QString currentObsCollectionName()
{
    char *raw = obs_frontend_get_current_scene_collection();
    const QString col = (raw && *raw) ? QString::fromUtf8(raw) : QStringLiteral("default");
    if (raw) {
        bfree(raw);
    }
    return col;
}

QString currentObsCollectionKey()
{
    return obs_inputswitcher::hashCollectionKeySha256(currentObsCollectionName());
}

QString legacyObsCollectionKeyHex()
{
    return QString::fromLatin1(currentObsCollectionName().toUtf8().toHex());
}

float linearPeakToNormalized(float linear)
{
    if (!std::isfinite(linear) || linear <= 1e-6f) {
        return 0.0f;
    }
    const float db = 20.0f * std::log10(linear);
    if (!std::isfinite(db) || db <= kMinDb) {
        return 0.0f;
    }
    return std::clamp((db - kMinDb) / (-kMinDb), 0.0f, 1.0f);
}

float dbToNormalized(float db)
{
    if (!std::isfinite(db) || db <= kMinDb) {
        return 0.0f;
    }
    return std::clamp((db - kMinDb) / (-kMinDb), 0.0f, 1.0f);
}

float deflectionToLinearGain(float def)
{
    if (!std::isfinite(def)) {
        return 0.0f;
    }
    const float c = std::clamp(def, 0.0f, 1.0f);
    return c * c * c;
}

QString sourcePersistentId(obs_source_t *src)
{
    if (!src) {
        return {};
    }
    const char *uuid = obs_source_get_uuid(src);
    if (uuid && *uuid) {
        return QString::fromUtf8(uuid);
    }
    const char *name = obs_source_get_name(src);
    return name ? QString::fromUtf8(name) : QString();
}

// Percorre recursivamente uma cena/grupo verificando se a fonte de áudio (ou sua cena dona) está visível
bool isSourceOrSceneVisibleInSceneTree(obs_scene_t *scene,
                                       obs_source_t *targetAudioSrc,
                                       obs_source_t *targetOwnerScene,
                                       int depth = 0)
{
    if (!scene || depth > 4) {
        return false;
    }

    struct SearchCtx {
        obs_source_t *targetAudio = nullptr;
        obs_source_t *targetOwner = nullptr;
        int depth = 0;
        bool found = false;
    } ctx{ targetAudioSrc, targetOwnerScene, depth, false };

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("AudioBusManager::isSourceOrSceneVisibleInSceneTree", true, [&]() {
            auto *c = static_cast<SearchCtx *>(param);
            if (!item || !obs_sceneitem_visible(item)) {
                return true;
            }

            if (obs_sceneitem_is_group(item)) {
                obs_scene_t *groupScene = obs_sceneitem_group_get_scene(item);
                if (isSourceOrSceneVisibleInSceneTree(groupScene, c->targetAudio, c->targetOwner, c->depth + 1)) {
                    c->found = true;
                    return false;
                }
                return true;
            }

            obs_source_t *itemSrc = obs_sceneitem_get_source(item);
            if (!itemSrc) {
                return true;
            }

            if (itemSrc == c->targetAudio || (c->targetOwner && itemSrc == c->targetOwner)) {
                // Se encontrou uma cena aninhada igual à dona, garante que a fonte dentro dela esteja visível
                if (itemSrc == c->targetOwner && c->targetAudio && c->targetOwner != c->targetAudio) {
                    if (obs_scene_t *ownerScene = obs_scene_from_source(itemSrc)) {
                        if (isSourceOrSceneVisibleInSceneTree(ownerScene, c->targetAudio, nullptr, c->depth + 1)) {
                            c->found = true;
                            return false;
                        }
                    }
                    return true;
                }
                c->found = true;
                return false;
            }

            if (obs_scene_t *nestedScene = obs_scene_from_source(itemSrc)) {
                if (isSourceOrSceneVisibleInSceneTree(nestedScene, c->targetAudio, c->targetOwner, c->depth + 1)) {
                    c->found = true;
                    return false;
                }
            }
            return true;
        });
    };

    obs_scene_enum_items(scene, enumCb, &ctx);
    return ctx.found;
}

bool isSourceOrSceneVisibleInSceneSource(obs_source_t *rootSceneSrc,
                                         obs_source_t *targetAudioSrc,
                                         obs_source_t *targetOwnerScene)
{
    if (!rootSceneSrc) {
        return false;
    }
    obs_scene_t *scene = obs_scene_from_source(rootSceneSrc);
    if (!scene) {
        return false;
    }
    return isSourceOrSceneVisibleInSceneTree(scene, targetAudioSrc, targetOwnerScene, 0);
}

} // namespace

struct AudioBusManager::OffAirReaderGuard {
    AudioBusManager::OffAirSnapshot *snap = nullptr;

    explicit OffAirReaderGuard(AudioBusManager *mgr) noexcept
    {
        if (!mgr) {
            return;
        }
        for (;;) {
            const uint32_t idx = mgr->publishedOffAirSlot_.load(std::memory_order_acquire);
            auto &candidate = mgr->offAirSnapshots_[idx];
            // seq_cst emparelhado com publishedOffAirSlot_.store(seq_cst) + activeReaders.load(seq_cst) no escritor
            candidate.activeReaders.fetch_add(1u, std::memory_order_seq_cst);
            if (mgr->publishedOffAirSlot_.load(std::memory_order_seq_cst) == idx) {
                snap = &candidate;
                return;
            }
            candidate.activeReaders.fetch_sub(1u, std::memory_order_release);
        }
    }

    ~OffAirReaderGuard() noexcept
    {
        if (snap) {
            snap->activeReaders.fetch_sub(1u, std::memory_order_release);
        }
    }

    OffAirReaderGuard(const OffAirReaderGuard &) = delete;
    OffAirReaderGuard &operator=(const OffAirReaderGuard &) = delete;
};

AudioBusManager::AudioBusManager(QObject *parent)
    : QObject(parent)
{
    savedAsioRoutes_.fill(-1);
    for (auto &g : busLinearGains_) {
        g.store(1.0f, std::memory_order_relaxed);
    }
    for (auto &db : busGainDb_) {
        db.store(0.0f, std::memory_order_relaxed);
    }
    for (auto &f : busRouteToMasterFlags_) {
        f.store(false, std::memory_order_relaxed);
    }
    for (int i = 0; i < AudioOutputRouter::kChannelMonSlotCount; ++i) {
        channelPflBindings_[static_cast<size_t>(i)].manager = this;
        channelPflBindings_[static_cast<size_t>(i)].slotIdx = i;
    }
    for (int i = 0; i < kBusCount; ++i) {
        busFxContexts_[static_cast<size_t>(i)] = {this, i};
        busFxHostsRaw_[static_cast<size_t>(i)].store(nullptr, std::memory_order_relaxed);
        busHasActiveFilters_[static_cast<size_t>(i)].store(false, std::memory_order_relaxed);
    }

    saveDebounceTimer_ = new QTimer(this);
    saveDebounceTimer_->setSingleShot(true);
    saveDebounceTimer_->setInterval(kSaveDebounceMs);
    connect(saveDebounceTimer_, &QTimer::timeout, this, [this]() {
        flushPendingCollectionSave();
    });

    reprioritizeTimer_ = new QTimer(this);
    reprioritizeTimer_->setSingleShot(true);
    reprioritizeTimer_->setInterval(kReprioritizeDelayMs);
    connect(reprioritizeTimer_, &QTimer::timeout, this, [this]() {
        if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
            return;
        }
        refreshAudioCallbackPriority();
        updateAudioStates();
    });

    outputRouter_ = new AudioOutputRouter(this);
    connect(outputRouter_, &AudioOutputRouter::devicesChanged,
            this, &AudioBusManager::outputDevicesChanged);
    connect(outputRouter_, &AudioOutputRouter::routingStateChanged,
            this, &AudioBusManager::syncRouterStates);
}

AudioBusManager::~AudioBusManager()
{
    shutdown();
}

void AudioBusManager::setDskEngine(DskEngine *dskEngine)
{
    if (dskEngine_ == dskEngine) {
        return;
    }
    if (dskEngine_) {
        disconnect(dskEngine_, &DskEngine::slotsChanged, this, nullptr);
    }
    dskEngine_ = dskEngine;
    if (dskEngine_) {
        connect(dskEngine_, &DskEngine::slotsChanged, this, [this]() {
            scheduleUpdateAudioStates();
        });
    }
}

void AudioBusManager::registerEarlySaveCallback()
{
    if (s_audioEarlySaveRegistered) {
        return;
    }
    obs_frontend_add_save_callback(&AudioBusManager::onEarlySaveCallback, nullptr);
    s_audioEarlySaveRegistered = true;
}

void AudioBusManager::unregisterEarlySaveCallback()
{
    if (!s_audioEarlySaveRegistered) {
        return;
    }
    obs_frontend_remove_save_callback(&AudioBusManager::onEarlySaveCallback, nullptr);
    s_audioEarlySaveRegistered = false;
    s_activeAudioBusManager = nullptr;
    s_pendingAudioLoadedJson.clear();
}

void AudioBusManager::initialize()
{
    if (initialized_) {
        return;
    }

    shutDown_.store(false, std::memory_order_release);
    exiting_.store(false, std::memory_order_release);
    lastHeadphoneMonitorDev_.fill(QString());
    initialized_ = true;
    s_activeAudioBusManager = this;
    registerEarlySaveCallback();
    ensureBusFxHosts();

    loadAudioRoutingPreferences();

    if (!s_pendingAudioLoadedJson.isEmpty()) {
        QString parseErr;
        OBSDataAutoRelease root = obs_inputswitcher::parseObsJsonBounded(
            s_pendingAudioLoadedJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
        if (root) {
            applyLoadedRootData(root.Get());
            loadedFromObsDataThisCollection_ = true;
        } else if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid pending audio JSON: %s",
                 parseErr.toUtf8().constData());
        }
        s_pendingAudioLoadedJson.clear();
    }
    if (savedDesiredMaskById_.isEmpty()) {
        loadCollectionStateFromSettings();
    }

    uint32_t sr = 48000;
    if (audio_t *obsAudio = obs_get_audio()) {
        const uint32_t actual = audio_output_get_sample_rate(obsAudio);
        if (actual >= 8000u) {
            sr = actual;
        }
    }
    allowedBusMask_.store(
        checkAudioBusEntitlement(LicenseManager::currentGlobalProof())
            ? obs_inputswitcher::license_gate::kProAudioBusMask
            : obs_inputswitcher::license_gate::kFreeAudioBusMask,
        std::memory_order_release);

    if (outputRouter_) {
        outputRouter_->initialize(sr);
        const uint32_t busMask = allowedBusMask_.load(std::memory_order_acquire);
        for (int i = 0; i < kBusCount; ++i) {
            const auto &bs = busStates_[static_cast<size_t>(i)];
            const bool allowed = (busMask & (1u << i)) != 0;
            outputRouter_->setBusMuted(i, !allowed || bs.muted);
            outputRouter_->setBusDevice(i, allowed ? bs.outputDeviceId : QString());
        }
        activeOutputRouter_.store(outputRouter_, std::memory_order_release);
    }

    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this, [this]() {
            if (shutDown_.load(std::memory_order_acquire)) {
                return;
            }
            const uint32_t busMask = checkAudioBusEntitlement(LicenseManager::currentGlobalProof())
                                         ? obs_inputswitcher::license_gate::kProAudioBusMask
                                         : obs_inputswitcher::license_gate::kFreeAudioBusMask;
            allowedBusMask_.store(busMask, std::memory_order_release);
            if (outputRouter_) {
                for (int i = 0; i < kBusCount; ++i) {
                    auto &bs = busStates_[static_cast<size_t>(i)];
                    const bool allowed = (busMask & (1u << i)) != 0;
                    outputRouter_->setBusMuted(i, !allowed || bs.muted);
                    outputRouter_->setBusDevice(i, allowed ? bs.outputDeviceId : QString());
                    bs.outputActive = allowed && outputRouter_->isBusActive(i);
                }
            }
            syncBusLinearGains();
            enforceAsioLicenseGating();
            updateAudioStates();
            emit channelsChanged();
            emit busStatesChanged();
        });
    }

    if (!savedHeadphoneId_.isEmpty()) {
        const QByteArray nameUtf8 = (savedHeadphoneName_.isEmpty() ? savedHeadphoneId_ : savedHeadphoneName_).toUtf8();
        const QByteArray idUtf8 = savedHeadphoneId_.toUtf8();
        obs_set_audio_monitoring_device(nameUtf8.constData(), idUtf8.constData());
        obs_inputswitcher::compat::resetAudioMonitoring();
    }

    obs_frontend_add_event_callback(&AudioBusManager::onFrontendEvent, this);

    if (signal_handler_t *sh = obs_get_signal_handler()) {
        sourceCreateSignal_.Connect(sh, "source_create", &AudioBusManager::onGlobalSourceSignal, this);
        sourceRemoveSignal_.Connect(sh, "source_remove", &AudioBusManager::onGlobalSourceSignal, this);
        sourceRenameSignal_.Connect(sh, "source_rename", &AudioBusManager::onGlobalSourceSignal, this);
    }

    registerAudioCallbacks();
    refreshChannels();
}

void AudioBusManager::shutdown()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    if (saveDebounceTimer_) {
        saveDebounceTimer_->stop();
    }
    if (reprioritizeTimer_) {
        reprioritizeTimer_->stop();
    }
    flushPendingCollectionSave();

    shutDown_.store(true, std::memory_order_release);
    clearChannelPflBindings();
    activeOutputRouter_.store(nullptr, std::memory_order_release);
    lastHeadphoneMonitorDev_.fill(QString());

    releaseAllPflHolds();
    destroyOffAirRouterSource();
    releaseOwnedAsioOutput();
    clearChannelMeters();
    unregisterAudioCallbacks();
    destroyBusFxHosts();
    if (outputRouter_) {
        outputRouter_->shutdown();
    }

    sourceCreateSignal_.Disconnect();
    sourceRemoveSignal_.Disconnect();
    sourceRenameSignal_.Disconnect();
    sceneItemSignals_.clear();

    if (s_activeAudioBusManager == this) {
        s_activeAudioBusManager = nullptr;
    }

    if (initialized_) {
        obs_frontend_remove_event_callback(&AudioBusManager::onFrontendEvent, this);
        initialized_ = false;
    }

    channels_.clear();
}

QString AudioBusManager::busShortLabel(int busIdx)
{
    switch (busIdx) {
    case 0:
        return QStringLiteral("M");
    case 1:
        return QStringLiteral("A");
    case 2:
        return QStringLiteral("B");
    case 3:
        return QStringLiteral("C");
    case 4:
        return QStringLiteral("D");
    case 5:
        return QStringLiteral("E");
    default:
        return {};
    }
}

QString AudioBusManager::busFullLabel(int busIdx)
{
    namespace i18n = obs_inputswitcher::i18n;
    switch (busIdx) {
    case 0:
        return i18n::tr("AudioBus.MasterFull");
    case 1:
        return i18n::tr("AudioBus.BusAFull");
    case 2:
        return i18n::tr("AudioBus.BusBFull");
    case 3:
        return i18n::tr("AudioBus.BusCFull");
    case 4:
        return i18n::tr("AudioBus.BusDFull");
    case 5:
        return i18n::tr("AudioBus.BusEFull");
    default:
        return {};
    }
}

void AudioBusManager::registerAudioCallbacks()
{
    if (callbacksRegistered_) {
        return;
    }

    uint32_t sr = 48000;
    if (audio_t *obsAudio = obs_get_audio()) {
        const uint32_t actual = audio_output_get_sample_rate(obsAudio);
        if (actual >= 8000u) {
            sr = actual;
        }
    }
    audioSampleRate_.store(sr, std::memory_order_relaxed);
    if (outputRouter_) {
        outputRouter_->setSampleRate(sr);
    }

    struct audio_convert_info conv = {};
    conv.samples_per_sec = sr;
    conv.format = AUDIO_FORMAT_FLOAT_PLANAR;
    conv.speakers = SPEAKERS_STEREO;
    conv.allow_clipping = false;

    struct audio_convert_info convUnclamped = conv;
    convUnclamped.allow_clipping = true;

    // Zera todos os caches antes de registrar qualquer callback para evitar leitura de lixo no 1º tick
    for (size_t i = 0; i < static_cast<size_t>(kBusCount); ++i) {
        subBusClampedCache_[i].frames.store(0, std::memory_order_release);
        subBusUnclampedCache_[i].frames.store(0, std::memory_order_release);
        busCallbackContexts_[i] = {this, static_cast<int>(i)};
    }
    for (size_t i = 0; i < static_cast<size_t>(kBusCount); ++i) {
        obs_add_raw_audio_callback(i, &conv, &AudioBusManager::onRawBusAudio, &busCallbackContexts_[i]);
        obs_add_raw_audio_callback(i, &convUnclamped, &AudioBusManager::onRawBusAudioUnclamped, &busCallbackContexts_[i]);
    }
    callbacksRegistered_ = true;
}

void AudioBusManager::unregisterAudioCallbacks()
{
    if (!callbacksRegistered_) {
        return;
    }
    for (size_t i = 0; i < static_cast<size_t>(kBusCount); ++i) {
        obs_remove_raw_audio_callback(i, &AudioBusManager::onRawBusAudio, &busCallbackContexts_[i]);
        obs_remove_raw_audio_callback(i, &AudioBusManager::onRawBusAudioUnclamped, &busCallbackContexts_[i]);
    }
    callbacksRegistered_ = false;
}

void AudioBusManager::refreshAudioCallbackPriority()
{
    if (!initialized_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    // Re-registrar move nossos callbacks para o fim de mix->inputs; o libobs itera ao contrário,
    // garantindo que o fader/gain de cada Bus (e M na gravação/transmissão) execute antes dos encoders.
    unregisterAudioCallbacks();
    registerAudioCallbacks();
}

void AudioBusManager::scheduleReprioritizeCallbacks()
{
    if (!initialized_ || shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return;
    }
    QPointer<AudioBusManager> guard(this);
    auto armTimer = [guard]() {
        if (!guard || guard->shutDown_.load(std::memory_order_acquire) ||
            guard->exiting_.load(std::memory_order_acquire)) {
            return;
        }
        if (guard->reprioritizeTimer_) {
            guard->reprioritizeTimer_->start(kReprioritizeDelayMs);
        }
    };
    if (QThread::currentThread() == thread()) {
        armTimer();
    } else {
        QMetaObject::invokeMethod(this, armTimer, Qt::QueuedConnection);
    }
}

void AudioBusManager::scheduleRefreshChannels()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (refreshChannelsPending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QMetaObject::invokeMethod(this, &AudioBusManager::refreshChannels, Qt::QueuedConnection);
}

void AudioBusManager::scheduleUpdateAudioStates()
{
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return;
    }
    if (updateAudioStatesPending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QMetaObject::invokeMethod(this, &AudioBusManager::updateAudioStates, Qt::QueuedConnection);
}

void AudioBusManager::scheduleSaveCollectionState()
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

void AudioBusManager::flushPendingCollectionSave()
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

void AudioBusManager::onRawBusAudioUnclamped(void *param, size_t, struct audio_data *data)
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *ctx = static_cast<BusCallbackContext *>(param);
        if (!ctx || !ctx->manager || !data || data->frames == 0 || !data->data[0]) {
            return;
        }

        AudioBusManager *mgr = ctx->manager;
        const int busIdx = ctx->busIdx;
        if (busIdx < 0 || busIdx >= kBusCount || mgr->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        const float busGain = sanitizeGain(
            mgr->busLinearGains_[static_cast<size_t>(busIdx)].load(std::memory_order_relaxed));
        const uint32_t frames = data->frames;
        const bool capturePreFader =
            mgr->busMonitorPreFader_[static_cast<size_t>(busIdx)].load(std::memory_order_relaxed);
        const bool hasFx =
            mgr->busHasActiveFilters_[static_cast<size_t>(busIdx)].load(std::memory_order_acquire);
        auto *samplesL = reinterpret_cast<float *>(data->data[0]);
        auto *samplesR = data->data[1] ? reinterpret_cast<float *>(data->data[1]) : nullptr;

        // conv.speakers == SPEAKERS_STEREO: libobs only initializes data->data[0..1];
        // indices 2..MAX_AV_PLANES-1 may hold uninitialized stack memory and must never be touched.
        auto zeroStereo = [samplesL, samplesR, frames]() {
            std::fill_n(samplesL, frames, 0.0f);
            if (samplesR && samplesR != samplesL) {
                std::fill_n(samplesR, frames, 0.0f);
            }
        };

        auto scaleStereo = [samplesL, samplesR, frames](float gain) {
            for (uint32_t i = 0; i < frames; ++i) {
                samplesL[i] = sanitizeSample(samplesL[i]) * gain;
            }
            if (samplesR && samplesR != samplesL) {
                for (uint32_t i = 0; i < frames; ++i) {
                    samplesR[i] = sanitizeSample(samplesR[i]) * gain;
                }
            }
        };

        if (busIdx == 0) {
            if (busGain > 1e-5f || capturePreFader) {
                for (int sub = 1; sub < kBusCount; ++sub) {
                    if (!mgr->busRouteToMasterFlags_[static_cast<size_t>(sub)].load(std::memory_order_relaxed)) {
                        continue;
                    }
                    const auto &cache = mgr->subBusUnclampedCache_[static_cast<size_t>(sub)];
                    const uint32_t cachedFrames = cache.frames.load(std::memory_order_acquire);
                    const uint32_t addFrames = std::min(frames, cachedFrames);
                    for (uint32_t i = 0; i < addFrames; ++i) {
                        samplesL[i] = sanitizeSample(samplesL[i]) + cache.left[i];
                    }
                    if (samplesR && samplesR != samplesL) {
                        for (uint32_t i = 0; i < addFrames; ++i) {
                            samplesR[i] = sanitizeSample(samplesR[i]) + cache.right[i];
                        }
                    }
                }
            }

            if (hasFx && (busGain > 1e-5f || capturePreFader)) {
                mgr->processBusFxInPlace(busIdx, samplesL, samplesR, frames, data->timestamp);
            } else {
                mgr->busFxCache_[static_cast<size_t>(busIdx)].timestamp.store(0, std::memory_order_release);
                auto &ring = mgr->busFxResidual_[static_cast<size_t>(busIdx)];
                ring.readPos = 0;
                ring.writePos = 0;
            }

            if (busGain <= 1e-5f) {
                zeroStereo();
                return;
            }
            if (std::fabs(busGain - 1.0f) >= 1e-4f) {
                scaleStereo(busGain);
            }
            return;
        }

        if (hasFx && (busGain > 1e-5f || capturePreFader)) {
            mgr->processBusFxInPlace(busIdx, samplesL, samplesR, frames, data->timestamp);
        } else {
            mgr->busFxCache_[static_cast<size_t>(busIdx)].timestamp.store(0, std::memory_order_release);
            auto &ring = mgr->busFxResidual_[static_cast<size_t>(busIdx)];
            ring.readPos = 0;
            ring.writePos = 0;
        }

        if (busGain <= 1e-5f) {
            zeroStereo();
        } else if (std::fabs(busGain - 1.0f) >= 1e-4f) {
            scaleStereo(busGain);
        }

        auto &cache = mgr->subBusUnclampedCache_[static_cast<size_t>(busIdx)];
        if (mgr->busRouteToMasterFlags_[static_cast<size_t>(busIdx)].load(std::memory_order_relaxed)) {
            const uint32_t copyFrames = std::min<uint32_t>(frames, AUDIO_OUTPUT_FRAMES);
            const float *srcR = samplesR ? samplesR : samplesL;
            for (uint32_t i = 0; i < copyFrames; ++i) {
                cache.left[i] = sanitizeSample(samplesL[i]);
                cache.right[i] = sanitizeSample(srcR[i]);
            }
            cache.frames.store(copyFrames, std::memory_order_release);
        } else {
            cache.frames.store(0, std::memory_order_release);
        }
    });
}

void AudioBusManager::recordBusMetricSamples(BusMetric &metric,
                                           const float *samplesL,
                                           const float *samplesR,
                                           uint32_t frames)
{
    if (!samplesL || frames == 0) {
        return;
    }
    const float *rChan = samplesR ? samplesR : samplesL;
    float maxL = 0.0f;
    float maxR = 0.0f;
    double sumSqL = 0.0;
    double sumSqR = 0.0;
    for (uint32_t i = 0; i < frames; ++i) {
        const float sL = sanitizeSample(samplesL[i]);
        const float sR = sanitizeSample(rChan[i]);
        maxL = std::max(maxL, std::fabs(sL));
        maxR = std::max(maxR, std::fabs(sR));
        sumSqL += static_cast<double>(sL) * static_cast<double>(sL);
        sumSqR += static_cast<double>(sR) * static_cast<double>(sR);
    }

    const float rmsL = static_cast<float>(std::sqrt(sumSqL / static_cast<double>(frames)));
    const float rmsR = static_cast<float>(std::sqrt(sumSqR / static_cast<double>(frames)));
    const float normL = 0.60f * linearPeakToNormalized(maxL) + 0.40f * linearPeakToNormalized(rmsL);
    const float normR = 0.60f * linearPeakToNormalized(maxR) + 0.40f * linearPeakToNormalized(rmsR);

    float prevL = metric.peakLeft.load(std::memory_order_relaxed);
    while (normL > prevL && !metric.peakLeft.compare_exchange_weak(prevL, normL, std::memory_order_relaxed)) {
    }
    float prevR = metric.peakRight.load(std::memory_order_relaxed);
    while (normR > prevR && !metric.peakRight.compare_exchange_weak(prevR, normR, std::memory_order_relaxed)) {
    }
}

void AudioBusManager::onRawBusAudio(void *param, size_t, struct audio_data *data)
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *ctx = static_cast<BusCallbackContext *>(param);
        if (!ctx || !ctx->manager || !data || data->frames == 0 || !data->data[0]) {
            return;
        }

        AudioBusManager *mgr = ctx->manager;
        const int busIdx = ctx->busIdx;
        if (busIdx < 0 || busIdx >= kBusCount || mgr->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        auto *samplesL = reinterpret_cast<float *>(data->data[0]);
        auto *samplesR = data->data[1]
            ? reinterpret_cast<float *>(data->data[1])
            : samplesL;

        const float busGain = sanitizeGain(
            mgr->busLinearGains_[static_cast<size_t>(busIdx)].load(std::memory_order_relaxed));
        const uint32_t frames = data->frames;
        const bool capturePreFader =
            mgr->busMonitorPreFader_[static_cast<size_t>(busIdx)].load(std::memory_order_relaxed);

        // conv.speakers == SPEAKERS_STEREO: libobs only initializes data->data[0..1];
        // indices 2..MAX_AV_PLANES-1 may hold uninitialized stack memory and must never be touched.
        auto zeroStereo = [samplesL, samplesR, frames]() {
            std::fill_n(samplesL, frames, 0.0f);
            if (samplesR && samplesR != samplesL) {
                std::fill_n(samplesR, frames, 0.0f);
            }
        };

        auto scaleAndClampStereo = [samplesL, samplesR, frames](float gain) {
            for (uint32_t i = 0; i < frames; ++i) {
                samplesL[i] = sanitizeClampedSample(sanitizeSample(samplesL[i]) * gain);
            }
            if (samplesR && samplesR != samplesL) {
                for (uint32_t i = 0; i < frames; ++i) {
                    samplesR[i] = sanitizeClampedSample(sanitizeSample(samplesR[i]) * gain);
                }
            }
        };

        const auto &fxCache = mgr->busFxCache_[static_cast<size_t>(busIdx)];
        const bool usedFxCache =
            (fxCache.timestamp.load(std::memory_order_acquire) == data->timestamp &&
             fxCache.frames.load(std::memory_order_relaxed) == frames &&
             frames <= AUDIO_OUTPUT_FRAMES);

        if (busIdx == 0) {
            bool addedSubBus = false;
            if (usedFxCache) {
                addedSubBus = true;
                for (uint32_t i = 0; i < frames; ++i) {
                    samplesL[i] = fxCache.left[i];
                }
                if (samplesR != samplesL) {
                    for (uint32_t i = 0; i < frames; ++i) {
                        samplesR[i] = fxCache.right[i];
                    }
                }
            } else if (busGain > 1e-5f || capturePreFader) {
                for (int sub = 1; sub < kBusCount; ++sub) {
                    if (!mgr->busRouteToMasterFlags_[static_cast<size_t>(sub)].load(std::memory_order_relaxed)) {
                        continue;
                    }
                    const auto &cache = mgr->subBusClampedCache_[static_cast<size_t>(sub)];
                    const uint32_t cachedFrames = cache.frames.load(std::memory_order_acquire);
                    const uint32_t addFrames = std::min(frames, cachedFrames);
                    if (addFrames == 0) {
                        continue;
                    }
                    addedSubBus = true;
                    for (uint32_t i = 0; i < addFrames; ++i) {
                        samplesL[i] = sanitizeSample(samplesL[i]) + cache.left[i];
                    }
                    if (samplesR != samplesL) {
                        for (uint32_t i = 0; i < addFrames; ++i) {
                            samplesR[i] = sanitizeSample(samplesR[i]) + cache.right[i];
                        }
                    }
                }
            }

            if (capturePreFader) {
                const uint32_t preFrames = std::min<uint32_t>(frames, AUDIO_OUTPUT_FRAMES);
                float preL[AUDIO_OUTPUT_FRAMES];
                float preR[AUDIO_OUTPUT_FRAMES];
                for (uint32_t i = 0; i < preFrames; ++i) {
                    preL[i] = sanitizeClampedSample(samplesL[i]);
                    preR[i] = sanitizeClampedSample(samplesR[i]);
                }
                recordBusMetricSamples(mgr->busPreFaderMetrics_[0], preL, preR, preFrames);
                if (AudioOutputRouter *router = mgr->activeOutputRouter_.load(std::memory_order_acquire)) {
                    router->pushBusMonitorAudio(0, preL, preR, preFrames);
                }
            }

            if (busGain <= 1e-5f) {
                zeroStereo();
            } else if (addedSubBus || std::fabs(busGain - 1.0f) >= 1e-4f) {
                scaleAndClampStereo(busGain);
            }
        } else {
            if (usedFxCache) {
                for (uint32_t i = 0; i < frames; ++i) {
                    samplesL[i] = fxCache.left[i];
                }
                if (samplesR != samplesL) {
                    for (uint32_t i = 0; i < frames; ++i) {
                        samplesR[i] = fxCache.right[i];
                    }
                }
            }

            if (capturePreFader) {
                recordBusMetricSamples(
                    mgr->busPreFaderMetrics_[static_cast<size_t>(busIdx)], samplesL, samplesR, frames);
                if (AudioOutputRouter *router = mgr->activeOutputRouter_.load(std::memory_order_acquire)) {
                    router->pushBusMonitorAudio(busIdx, samplesL, samplesR, frames);
                }
            }

            if (busGain <= 1e-5f) {
                zeroStereo();
            } else if (usedFxCache || std::fabs(busGain - 1.0f) >= 1e-4f) {
                scaleAndClampStereo(busGain);
            }

            auto &cache = mgr->subBusClampedCache_[static_cast<size_t>(busIdx)];
            if (mgr->busRouteToMasterFlags_[static_cast<size_t>(busIdx)].load(std::memory_order_relaxed)) {
                const uint32_t copyFrames = std::min<uint32_t>(frames, AUDIO_OUTPUT_FRAMES);
                for (uint32_t i = 0; i < copyFrames; ++i) {
                    cache.left[i] = sanitizeClampedSample(samplesL[i]);
                    cache.right[i] = sanitizeClampedSample(samplesR[i]);
                }
                cache.frames.store(copyFrames, std::memory_order_release);
            } else {
                cache.frames.store(0, std::memory_order_release);
            }
        }

        if (AudioOutputRouter *router = mgr->activeOutputRouter_.load(std::memory_order_acquire)) {
            router->pushBusAudio(busIdx, samplesL, samplesR, frames);
            if (!capturePreFader) {
                router->pushBusMonitorAudio(busIdx, samplesL, samplesR, frames);
            }
        }

        recordBusMetricSamples(mgr->busMetrics_[static_cast<size_t>(busIdx)], samplesL, samplesR, frames);
    });
}

void AudioBusManager::onChannelPflAudio(void *param,
                                        obs_source_t *source,
                                        const struct audio_data *audioData,
                                        bool muted)
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *binding = static_cast<ChannelPflBinding *>(param);
        if (!binding || !binding->manager ||
            !binding->active.load(std::memory_order_acquire) ||
            !audioData || audioData->frames == 0) {
            return;
        }
        if (muted && !binding->ignoreMute.load(std::memory_order_acquire)) {
            return;
        }
        AudioOutputRouter *router = binding->manager->activeOutputRouter_.load(std::memory_order_acquire);
        if (!router) {
            return;
        }
        const auto *left = reinterpret_cast<const float *>(audioData->data[0]);
        if (!left) {
            return;
        }
        const size_t mixChannels = audio_output_get_channels(obs_get_audio());
        const float *right = (mixChannels >= 2 && audioData->data[1])
            ? reinterpret_cast<const float *>(audioData->data[1])
            : left;

        if (!binding->postFader.load(std::memory_order_acquire)) {
            router->pushChannelMonitorAudio(binding->slotIdx, left, right, audioData->frames);
            return;
        }

        float gain = source ? obs_source_get_volume(source) : 1.0f;
        if (!std::isfinite(gain)) {
            gain = 1.0f;
        }
        gain = std::clamp(gain, 0.0f, 4.0f);
        if (gain <= 1e-6f) {
            return;
        }
        if (std::fabs(gain - 1.0f) <= 1e-4f) {
            router->pushChannelMonitorAudio(binding->slotIdx, left, right, audioData->frames);
            return;
        }

        std::array<float, AUDIO_OUTPUT_FRAMES> scaledL{};
        std::array<float, AUDIO_OUTPUT_FRAMES> scaledR{};
        uint32_t offset = 0;
        while (offset < audioData->frames) {
            const uint32_t chunk = std::min<uint32_t>(audioData->frames - offset, AUDIO_OUTPUT_FRAMES);
            for (uint32_t f = 0; f < chunk; ++f) {
                scaledL[f] = left[offset + f] * gain;
                scaledR[f] = right[offset + f] * gain;
            }
            router->pushChannelMonitorAudio(binding->slotIdx, scaledL.data(), scaledR.data(), chunk);
            offset += chunk;
        }
    });
}

void AudioBusManager::clearChannelPflBindings()
{
    for (int i = 0; i < AudioOutputRouter::kChannelMonSlotCount; ++i) {
        auto &binding = channelPflBindings_[static_cast<size_t>(i)];
        binding.active.store(false, std::memory_order_release);
        binding.postFader.store(false, std::memory_order_relaxed);
        binding.ignoreMute.store(false, std::memory_order_relaxed);
        if (binding.sourceWeak) {
            if (OBSSourceAutoRelease src = OBSGetStrongRef(binding.sourceWeak)) {
                obs_source_remove_audio_capture_callback(src.Get(), &AudioBusManager::onChannelPflAudio, &binding);
            }
            binding.sourceWeak = OBSWeakSource();
        }
        binding.deviceId.clear();
        if (outputRouter_) {
            outputRouter_->setChannelMonitorDevice(i, QString());
        }
    }
}

void AudioBusManager::onChannelVolmeterUpdated(void *param,
                                               const float magnitude[MAX_AUDIO_CHANNELS],
                                               const float peak[MAX_AUDIO_CHANNELS],
                                               const float[MAX_AUDIO_CHANNELS])
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *binding = static_cast<ChannelMeterBinding *>(param);
        if (!binding || !binding->manager || !peak || !magnitude ||
            binding->manager->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        const uint32_t mask = binding->activeBusMask.load(std::memory_order_relaxed);
        const uint32_t preFaderMask = binding->unmutedPreFaderBusMask.load(std::memory_order_relaxed);
        if (mask == 0 && preFaderMask == 0) {
            return;
        }

        const bool hasR = (std::isfinite(peak[1]) && peak[1] > -120.0f);
        const float rawPeakL = std::isfinite(peak[0]) ? peak[0] : -120.0f;
        const float rawMagL = std::isfinite(magnitude[0]) ? magnitude[0] : -120.0f;
        const float rawPeakR = hasR ? peak[1] : rawPeakL;
        const float rawMagR = (hasR && std::isfinite(magnitude[1]) && magnitude[1] > -120.0f) ? magnitude[1] : rawMagL;

        for (int bus = 0; bus < kBusCount; ++bus) {
            if ((mask & (1u << bus)) != 0) {
                const float offsetDb = binding->manager->busGainDb_[static_cast<size_t>(bus)].load(std::memory_order_relaxed);
                if (std::isfinite(offsetDb) && offsetDb > -100.0f) {
                    const float peakL = dbToNormalized(rawPeakL + offsetDb);
                    const float magL = dbToNormalized(rawMagL + offsetDb);
                    const float valL = 0.60f * peakL + 0.40f * magL;
                    const float valR = hasR
                        ? (0.60f * dbToNormalized(rawPeakR + offsetDb) + 0.40f * dbToNormalized(rawMagR + offsetDb))
                        : valL;

                    auto &metric = binding->manager->busMetrics_[static_cast<size_t>(bus)];
                    float prevL = metric.peakLeft.load(std::memory_order_relaxed);
                    while (valL > prevL && !metric.peakLeft.compare_exchange_weak(prevL, valL, std::memory_order_relaxed)) {
                    }
                    float prevR = metric.peakRight.load(std::memory_order_relaxed);
                    while (valR > prevR && !metric.peakRight.compare_exchange_weak(prevR, valR, std::memory_order_relaxed)) {
                    }
                }
            }

            // When a Bus is muted and MON (PFL) is active, mirror pre-bus-fader channel energy
            // so the Bus PFL VU remains live without unmuting the OBS output track.
            if ((preFaderMask & (1u << bus)) != 0 &&
                binding->manager->busMonitorPreFader_[static_cast<size_t>(bus)].load(std::memory_order_relaxed) &&
                binding->manager->busMutedFlags_[static_cast<size_t>(bus)].load(std::memory_order_relaxed)) {
                const float valL = 0.60f * dbToNormalized(rawPeakL) + 0.40f * dbToNormalized(rawMagL);
                const float valR = hasR
                    ? (0.60f * dbToNormalized(rawPeakR) + 0.40f * dbToNormalized(rawMagR))
                    : valL;

                auto &metric = binding->manager->busPreFaderMetrics_[static_cast<size_t>(bus)];
                float prevL = metric.peakLeft.load(std::memory_order_relaxed);
                while (valL > prevL && !metric.peakLeft.compare_exchange_weak(prevL, valL, std::memory_order_relaxed)) {
                }
                float prevR = metric.peakRight.load(std::memory_order_relaxed);
                while (valR > prevR && !metric.peakRight.compare_exchange_weak(prevR, valR, std::memory_order_relaxed)) {
                }
            }
        }
    });
}

void AudioBusManager::clearChannelMeters()
{
    for (auto &binding : channelMeters_) {
        if (binding && binding->volmeter) {
            obs_volmeter_remove_callback(binding->volmeter, &AudioBusManager::onChannelVolmeterUpdated, binding.get());
            obs_volmeter_detach_source(binding->volmeter);
            obs_volmeter_destroy(binding->volmeter);
            binding->volmeter = nullptr;
        }
    }
    channelMeters_.clear();
}

std::pair<float, float> AudioBusManager::takeBusPeakLevels(int busIdx, bool preFader)
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return {0.0f, 0.0f};
    }
    auto &m = (preFader ? busPreFaderMetrics_ : busMetrics_)[static_cast<size_t>(busIdx)];
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Compartilha o pico dentro da mesma janela (~35 ms) caso múltiplos medidores (Mixer + Painel Central) leiam o mesmo Bus
    if (m.lastReadMs != 0 && (now - m.lastReadMs) < 35) {
        const float curL = m.peakLeft.load(std::memory_order_relaxed);
        const float curR = m.peakRight.load(std::memory_order_relaxed);
        return {
            std::max(m.cachedLeft, curL),
            std::max(m.cachedRight, curR),
        };
    }

    const float freshL = m.peakLeft.exchange(0.0f, std::memory_order_relaxed);
    const float freshR = m.peakRight.exchange(0.0f, std::memory_order_relaxed);
    m.cachedLeft = freshL;
    m.cachedRight = freshR;
    m.lastReadMs = now;
    return {freshL, freshR};
}

AudioBusState AudioBusManager::busState(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return {};
    }
    return busStates_[static_cast<size_t>(busIdx)];
}

bool AudioBusManager::isBusMuted(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return false;
    }
    return busStates_[static_cast<size_t>(busIdx)].muted;
}

bool AudioBusManager::isChannelCollapsed(const QString &channelId) const
{
    return savedCollapsedById_.value(channelId, false);
}

bool AudioBusManager::isBusCollapsed(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return false;
    }
    return busStates_[static_cast<size_t>(busIdx)].collapsed;
}

bool AudioBusManager::hasAnySolo() const
{
    return soloActive_;
}

uint32_t AudioBusManager::mutedBusBitmask() const
{
    uint32_t mask = 0;
    for (int i = 0; i < kBusCount; ++i) {
        if (busStates_[static_cast<size_t>(i)].muted) {
            mask |= (1u << i);
        }
    }
    return mask;
}

bool AudioBusManager::isChannelOnProgram(const AudioChannelInfo &ch, obs_source_t *programScene) const
{
    if (ch.isGlobal) {
        return true;
    }

    OBSSourceAutoRelease audioSrc = OBSGetStrongRef(ch.audioWeak);
    OBSSourceAutoRelease auxAudioSrc = ch.auxAudioWeak ? OBSGetStrongRef(ch.auxAudioWeak) : OBSSourceAutoRelease();
    OBSSourceAutoRelease ownerSceneSrc = OBSGetStrongRef(ch.ownerSceneWeak);
    if (!audioSrc && !auxAudioSrc) {
        return false;
    }

    auto visibleInScene = [&ownerSceneSrc, &audioSrc, &auxAudioSrc](obs_source_t *sceneSrc) {
        if (!sceneSrc) {
            return false;
        }
        if (audioSrc && isSourceOrSceneVisibleInSceneSource(sceneSrc, audioSrc.Get(), ownerSceneSrc.Get())) {
            return true;
        }
        if (auxAudioSrc && isSourceOrSceneVisibleInSceneSource(sceneSrc, auxAudioSrc.Get(), ownerSceneSrc.Get())) {
            return true;
        }
        return false;
    };

    // Verifica na cena em Program (direta ou nested Layer visível)
    if (visibleInScene(programScene)) {
        return true;
    }

    // Verifica nos canais DSK 1..4 ativos (direta ou nested Layer visível)
    if (dskEngine_) {
        for (int slot = 0; slot < DskEngine::kSlotCount; ++slot) {
            if (!dskEngine_->isSlotActive(slot)) {
                continue;
            }
            const OBSWeakSource dskWeak = dskEngine_->slotScene(slot);
            OBSSourceAutoRelease dskSceneSrc = OBSGetStrongRef(dskWeak);
            if (visibleInScene(dskSceneSrc.Get())) {
                return true;
            }
        }
    }
    return false;
}

bool AudioBusManager::isBusAllowedByLicense(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return false;
    }
    const uint32_t mask = checkAudioBusEntitlement(LicenseManager::currentGlobalProof())
                              ? obs_inputswitcher::license_gate::kProAudioBusMask
                              : obs_inputswitcher::license_gate::kFreeAudioBusMask;
    return (mask & (1u << busIdx)) != 0;
}

uint32_t AudioBusManager::effectiveChannelMixers(const AudioChannelInfo &ch, bool pflOnly) const
{
    if (pflOnly) {
        // Durante pré-escuta (PFL/Solo) de um Input FORA do Program, nunca enviar às trilhas de stream/gravação
        return 0;
    }

    const uint32_t mask = ch.desiredBusMask & kManagedBusBitsMask &
                          allowedBusMask_.load(std::memory_order_acquire);
    return mask & ~mutedBusBitmask();
}

void AudioBusManager::syncBusLinearGains()
{
    const uint32_t allowedMask = allowedBusMask_.load(std::memory_order_acquire);
    for (int i = 0; i < kBusCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        const auto &bs = busStates_[idx];
        const bool busAllowed = (allowedMask & (1u << i)) != 0;
        const bool effMuted = bs.muted || !busAllowed;
        const float g = effMuted ? 0.0f : deflectionToLinearGain(bs.faderDeflection);
        busLinearGains_[idx].store(g, std::memory_order_relaxed);
        const float gainDb = (g <= 1e-5f)
            ? -120.0f
            : ((std::fabs(g - 1.0f) < 1e-4f) ? 0.0f : (20.0f * std::log10(g)));
        busGainDb_[idx].store(gainDb, std::memory_order_relaxed);
        busRouteToMasterFlags_[idx].store(
            (i > 0) && busAllowed && bs.routeToMaster && !bs.muted,
            std::memory_order_relaxed);
        busMutedFlags_[idx].store(effMuted, std::memory_order_relaxed);
    }
}

void AudioBusManager::applyChannelVolumeWithBusGain(const AudioChannelInfo &ch)
{
    OBSSourceAutoRelease src = OBSGetStrongRef(ch.audioWeak);
    OBSSourceAutoRelease auxSrc = ch.auxAudioWeak ? OBSGetStrongRef(ch.auxAudioWeak) : OBSSourceAutoRelease();
    if (!src && !auxSrc) {
        return;
    }
    obs_source_t *refSrc = src ? src.Get() : auxSrc.Get();
    // Volume do Input fica 100% independente dos faders dos Buses (preserva VU, Solo e Monitoramento)
    const float rawTarget = baseChannelVolumeById_.value(ch.id, obs_source_get_volume(refSrc));
    const float target = std::isfinite(rawTarget) ? std::clamp(rawTarget, 0.0f, 1.0f) : 1.0f;
    applyingBusVolume_.store(true, std::memory_order_release);
    if (src && std::fabs(obs_source_get_volume(src) - target) > 1e-4f) {
        obs_source_set_volume(src, target);
    }
    if (auxSrc && std::fabs(obs_source_get_volume(auxSrc) - target) > 1e-4f) {
        obs_source_set_volume(auxSrc, target);
    }
    applyingBusVolume_.store(false, std::memory_order_release);
}

float AudioBusManager::channelBaseVolume(const QString &channelId) const
{
    return baseChannelVolumeById_.value(channelId, 1.0f);
}

float AudioBusManager::channelFaderDeflection(const QString &channelId) const
{
    const float linear = std::clamp(channelBaseVolume(channelId), 0.0f, 1.0f);
    return std::clamp(std::cbrt(linear), 0.0f, 1.0f);
}

void AudioBusManager::notifyChannelUserVolumeEdited(const QString &channelId, float newLinearVolume)
{
    if (applyingBusVolume_.load(std::memory_order_acquire) || !std::isfinite(newLinearVolume)) {
        return;
    }
    AudioChannelInfo *ch = findChannel(channelId);
    if (!ch) {
        return;
    }
    const float clamped = std::clamp(newLinearVolume, 0.0f, 1.0f);
    const float prev = baseChannelVolumeById_.value(channelId, -1.0f);
    baseChannelVolumeById_.insert(channelId, clamped);
    if (std::fabs(prev - clamped) > 1e-5f) {
        emit channelVolumeChanged(channelId);
    }
}

void AudioBusManager::setChannelBaseLinearVolume(const QString &channelId, float linearVolume)
{
    if (!std::isfinite(linearVolume)) {
        return;
    }
    AudioChannelInfo *ch = findChannel(channelId);
    if (!ch) {
        return;
    }
    const float clamped = std::clamp(linearVolume, 0.0f, 1.0f);
    baseChannelVolumeById_.insert(channelId, clamped);
    applyChannelVolumeWithBusGain(*ch);
    emit channelStateChanged(channelId);
    emit channelVolumeChanged(channelId);
}

void AudioBusManager::setChannelFaderDeflection(const QString &channelId, float deflection)
{
    if (!std::isfinite(deflection)) {
        return;
    }
    AudioChannelInfo *ch = findChannel(channelId);
    if (!ch) {
        return;
    }
    const float base = deflectionToLinearGain(deflection);
    const float prev = baseChannelVolumeById_.value(channelId, -1.0f);
    baseChannelVolumeById_.insert(channelId, base);
    applyChannelVolumeWithBusGain(*ch);
    if (std::fabs(prev - base) > 1e-5f) {
        emit channelStateChanged(channelId);
        emit channelVolumeChanged(channelId);
    }
}

void AudioBusManager::setPflActiveHold(const QString &holdKey, obs_source_t *src, bool hold)
{
    if (!src || holdKey.isEmpty()) {
        return;
    }
    const bool currentlyHeld = activePflHolds_.contains(holdKey);
    if (hold && !currentlyHeld) {
        obs_source_inc_active(src);
        activePflHolds_.insert(holdKey, OBSGetWeakRef(src));
    } else if (!hold && currentlyHeld) {
        OBSWeakSource weak = activePflHolds_.take(holdKey);
        OBSSourceAutoRelease heldSrc = OBSGetStrongRef(weak);
        if (heldSrc) {
            obs_source_dec_active(heldSrc);
        }
    }
}

void AudioBusManager::releaseAllPflHolds()
{
    for (auto it = activePflHolds_.begin(); it != activePflHolds_.end(); ++it) {
        OBSSourceAutoRelease heldSrc = OBSGetStrongRef(it.value());
        if (heldSrc) {
            obs_source_dec_active(heldSrc);
        }
    }
    activePflHolds_.clear();
}

void AudioBusManager::publishOffAirSnapshot(const std::vector<OBSSource> &sources)
{
    const uint32_t curSlot = publishedOffAirSlot_.load(std::memory_order_relaxed);
    uint32_t targetSlot = curSlot;
    bool found = false;

    for (uint32_t attempt = 1; attempt < static_cast<uint32_t>(kOffAirSnapshotSlots); ++attempt) {
        const uint32_t cand = (curSlot + attempt) % static_cast<uint32_t>(kOffAirSnapshotSlots);
        if (offAirSnapshots_[cand].activeReaders.load(std::memory_order_seq_cst) == 0) {
            targetSlot = cand;
            found = true;
            break;
        }
    }
    if (!found) {
        for (int spin = 0; spin < 100 && !found; ++spin) {
            QThread::yieldCurrentThread();
            for (uint32_t cand = 0; cand < static_cast<uint32_t>(kOffAirSnapshotSlots); ++cand) {
                if (cand != curSlot &&
                    offAirSnapshots_[cand].activeReaders.load(std::memory_order_seq_cst) == 0) {
                    targetSlot = cand;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            blog(LOG_WARNING, "[InputSwitcher] Off-air audio snapshot slots busy; deferring publish");
            return;
        }
    }

    auto &dst = offAirSnapshots_[targetSlot];
    const size_t limit = std::min(sources.size(), kMaxOffAirRoutedSources);
    for (size_t i = 0; i < limit; ++i) {
        dst.sources[i] = sources[i];
    }
    for (size_t i = limit; i < dst.count; ++i) {
        dst.sources[i] = nullptr;
    }
    dst.count = limit;

    // seq_cst emparelhado com OffAirReaderGuard para garantir ordem total antes da limpeza oportunista
    publishedOffAirSlot_.store(targetSlot, std::memory_order_seq_cst);

    for (uint32_t i = 0; i < static_cast<uint32_t>(kOffAirSnapshotSlots); ++i) {
        if (i == targetSlot) {
            continue;
        }
        auto &slot = offAirSnapshots_[i];
        if (slot.count > 0 && slot.activeReaders.load(std::memory_order_seq_cst) == 0) {
            for (size_t k = 0; k < slot.count; ++k) {
                slot.sources[k] = nullptr;
            }
            slot.count = 0;
        }
    }
}

void AudioBusManager::clearOffAirRoutedSources()
{
    publishOffAirSnapshot({});
}

void AudioBusManager::registerOffAirRouterSource()
{
    if (s_offAirRouterRegistered) {
        return;
    }

    struct obs_source_info info = {};
    info.id = kOffAirRouterSourceId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_COMPOSITE | OBS_SOURCE_CAP_DISABLED | OBS_SOURCE_DO_NOT_DUPLICATE;
    info.get_name = [](void *) -> const char * {
        return "InputSwitcher Continuous Audio Router";
    };
    info.create = [](obs_data_t *, obs_source_t *source) -> void * {
        return source;
    };
    info.destroy = [](void *) {};
    info.enum_active_sources = &AudioBusManager::onOffAirEnumActiveSources;
    info.audio_render = &AudioBusManager::onOffAirAudioRender;
    obs_register_source(&info);
    s_offAirRouterRegistered = true;
}

void AudioBusManager::registerBusFxHostSource()
{
    if (s_busFxHostRegistered) {
        return;
    }

    struct obs_source_info info = {};
    info.id = kBusFxHostSourceId;
    info.type = OBS_SOURCE_TYPE_INPUT;
    info.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_CAP_DISABLED;
    info.get_name = [](void *) -> const char * {
        return "InputSwitcher Bus FX Host";
    };
    info.create = [](obs_data_t *, obs_source_t *source) -> void * {
        return source ? static_cast<void *>(source) : reinterpret_cast<void *>(1);
    };
    info.destroy = [](void *) {};
    obs_register_source(&info);
    s_busFxHostRegistered = true;
}

void AudioBusManager::onBusFxCaptured(void *param,
                                      obs_source_t *,
                                      const struct audio_data *audioData,
                                      bool)
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        auto *ctx = static_cast<BusFxContext *>(param);
        if (!ctx || !ctx->manager || !audioData || audioData->frames == 0 || !audioData->data[0]) {
            return;
        }
        const int busIdx = ctx->busIdx;
        if (busIdx < 0 || busIdx >= kBusCount) {
            return;
        }
        auto &ring = ctx->manager->busFxResidual_[static_cast<size_t>(busIdx)];
        const auto *inL = reinterpret_cast<const float *>(audioData->data[0]);
        const auto *inR = audioData->data[1] ? reinterpret_cast<const float *>(audioData->data[1]) : inL;
        uint32_t inFrames = audioData->frames;
        uint32_t srcOffset = 0;

        if (inFrames >= kBusFxRingCap) {
            srcOffset = inFrames - kBusFxRingCap;
            inFrames = kBusFxRingCap;
            ring.readPos = ring.writePos;
        } else {
            const uint32_t avail = ring.writePos - ring.readPos;
            if (avail + inFrames > kBusFxRingCap) {
                ring.readPos = ring.writePos + inFrames - kBusFxRingCap;
            }
        }

        constexpr uint32_t kMask = kBusFxRingCap - 1u;
        for (uint32_t i = 0; i < inFrames; ++i) {
            const uint32_t dst = (ring.writePos + i) & kMask;
            ring.left[dst] = sanitizeSample(inL[srcOffset + i]);
            ring.right[dst] = sanitizeSample(inR[srcOffset + i]);
        }
        ring.writePos += inFrames;
    });
}

void AudioBusManager::onBusFxFiltersChangedSignal(void *privateData, calldata_t *)
{
    obs_inputswitcher::safeInvoke("AudioBusManager::onBusFxFiltersChangedSignal", [&]() {
        auto *self = static_cast<AudioBusManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        QPointer<AudioBusManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->refreshBusFxFilterStates(true);
                    guard->scheduleSaveCollectionState();
                }
            },
            Qt::QueuedConnection);
    });
}

void AudioBusManager::ensureBusFxHosts()
{
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return;
    }

    registerBusFxHostSource();
    namespace i18n = obs_inputswitcher::i18n;

    for (int i = 0; i < kBusCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        busFxContexts_[idx] = {this, i};
        if (busFxHosts_[idx]) {
            continue;
        }
        const QString hostName = i18n::trFmt("AudioBus.FxHostName", busFullLabel(i));
        const QByteArray hostNameUtf8 = hostName.toUtf8();
        obs_source_t *host = obs_source_create_private(kBusFxHostSourceId, hostNameUtf8.constData(), nullptr);
        if (!host) {
            blog(LOG_WARNING, "[InputSwitcher] Failed to create Bus FX host for bus %d", i);
            continue;
        }
        obs_source_set_audio_mixers(host, 0);
        obs_source_set_muted(host, false);
        obs_source_set_enabled(host, true);
        obs_source_set_volume(host, 1.0f);
        obs_source_add_audio_capture_callback(host, &AudioBusManager::onBusFxCaptured, &busFxContexts_[idx]);
        if (signal_handler_t *sh = obs_source_get_signal_handler(host)) {
            busFxFilterAddSig_[idx].Connect(sh, "filter_add", &AudioBusManager::onBusFxFiltersChangedSignal, this);
            busFxFilterRemoveSig_[idx].Connect(sh, "filter_remove", &AudioBusManager::onBusFxFiltersChangedSignal, this);
            busFxFilterReorderSig_[idx].Connect(sh, "reorder_filters", &AudioBusManager::onBusFxFiltersChangedSignal, this);
        }
        busFxHosts_[idx] = host;
        busFxHostsRaw_[idx].store(host, std::memory_order_release);
    }
    refreshBusFxFilterStates(false);
}

void AudioBusManager::destroyBusFxHosts()
{
    for (int i = 0; i < kBusCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        busHasActiveFilters_[idx].store(false, std::memory_order_release);
        busFxHostsRaw_[idx].store(nullptr, std::memory_order_release);
        busFxCache_[idx].timestamp.store(0, std::memory_order_release);
    }
    busFxFilterEnableSigs_.clear();
    for (int i = 0; i < kBusCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        busFxFilterAddSig_[idx].Disconnect();
        busFxFilterRemoveSig_[idx].Disconnect();
        busFxFilterReorderSig_[idx].Disconnect();
        if (busFxHosts_[idx]) {
            obs_source_remove_audio_capture_callback(
                busFxHosts_[idx], &AudioBusManager::onBusFxCaptured, &busFxContexts_[idx]);
            obs_source_release(busFxHosts_[idx]);
            busFxHosts_[idx] = nullptr;
        }
    }
}

void AudioBusManager::refreshBusFxFilterStates(bool emitSignal)
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    busFxFilterEnableSigs_.clear();

    for (int i = 0; i < kBusCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        int total = 0;
        int active = 0;
        obs_source_t *host = busFxHosts_[idx];
        if (host) {
            struct FilterCountCtx {
                AudioBusManager *self = nullptr;
                int total = 0;
                int active = 0;
            } ctx{this, 0, 0};
            obs_source_enum_filters(
                host,
                [](obs_source_t *, obs_source_t *filter, void *param) {
                    obs_inputswitcher::safeInvoke("AudioBusManager::refreshBusFxFilterStates::enumCb", [&]() {
                        auto *c = static_cast<FilterCountCtx *>(param);
                        if (!c || !filter) {
                            return;
                        }
                        ++c->total;
                        if (obs_source_enabled(filter)) {
                            ++c->active;
                        }
                        if (signal_handler_t *fsh = obs_source_get_signal_handler(filter)) {
                            c->self->busFxFilterEnableSigs_.emplace_back(
                                fsh, "enable", &AudioBusManager::onBusFxFiltersChangedSignal, c->self);
                        }
                    });
                },
                &ctx);
            total = ctx.total;
            active = ctx.active;
        }

        busStates_[idx].filterCount = total;
        busStates_[idx].activeFilterCount = active;
        busHasActiveFilters_[idx].store(active > 0, std::memory_order_release);
        if (active == 0) {
            busFxCache_[idx].timestamp.store(0, std::memory_order_release);
            busFxCache_[idx].frames.store(0, std::memory_order_release);
        }
    }

    if (emitSignal) {
        emit busStatesChanged();
    }
}

void AudioBusManager::clearBusFxFilters(int busIdx)
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return;
    }
    obs_source_t *host = busFxHosts_[static_cast<size_t>(busIdx)];
    if (!host) {
        return;
    }
    std::vector<OBSSource> toRemove;
    obs_source_enum_filters(
        host,
        [](obs_source_t *, obs_source_t *filter, void *param) {
            if (filter && param) {
                static_cast<std::vector<OBSSource> *>(param)->emplace_back(filter);
            }
        },
        &toRemove);
    for (const OBSSource &f : toRemove) {
        if (f) {
            obs_source_filter_remove(host, f.Get());
        }
    }
}

bool AudioBusManager::processBusFxInPlace(int busIdx,
                                          float *samplesL,
                                          float *samplesR,
                                          uint32_t frames,
                                          uint64_t timestamp)
{
    if (busIdx < 0 || busIdx >= kBusCount || !samplesL || frames == 0 || frames > AUDIO_OUTPUT_FRAMES) {
        return false;
    }
    const size_t idx = static_cast<size_t>(busIdx);
    obs_source_t *host = busFxHostsRaw_[idx].load(std::memory_order_acquire);
    if (!host || !busHasActiveFilters_[idx].load(std::memory_order_acquire)) {
        return false;
    }

    struct obs_source_audio in = {};
    in.data[0] = reinterpret_cast<const uint8_t *>(samplesL);
    in.data[1] = reinterpret_cast<const uint8_t *>(samplesR ? samplesR : samplesL);
    in.frames = frames;
    in.speakers = SPEAKERS_STEREO;
    in.format = AUDIO_FORMAT_FLOAT_PLANAR;
    in.samples_per_sec = audioSampleRate_.load(std::memory_order_relaxed);
    in.timestamp = timestamp;

    obs_source_output_audio(host, &in);

    auto &ring = busFxResidual_[idx];
    const uint32_t avail = ring.writePos - ring.readPos;
    const uint32_t take = std::min(avail, frames);
    constexpr uint32_t kMask = kBusFxRingCap - 1u;
    const bool hasDistinctR = (samplesR && samplesR != samplesL);

    for (uint32_t i = 0; i < take; ++i) {
        const uint32_t src = (ring.readPos + i) & kMask;
        samplesL[i] = ring.left[src];
        if (hasDistinctR) {
            samplesR[i] = ring.right[src];
        }
    }
    ring.readPos += take;

    for (uint32_t i = take; i < frames; ++i) {
        samplesL[i] = 0.0f;
        if (hasDistinctR) {
            samplesR[i] = 0.0f;
        }
    }

    auto &cache = busFxCache_[idx];
    for (uint32_t i = 0; i < frames; ++i) {
        cache.left[i] = samplesL[i];
        cache.right[i] = hasDistinctR ? samplesR[i] : samplesL[i];
    }
    cache.frames.store(frames, std::memory_order_relaxed);
    cache.timestamp.store(timestamp, std::memory_order_release);
    return true;
}

void AudioBusManager::openBusFilters(int busIdx)
{
    if (busIdx < 0 || busIdx >= kBusCount || !isBusAllowedByLicense(busIdx)) {
        return;
    }
    ensureBusFxHosts();
    if (obs_source_t *host = busFxHosts_[static_cast<size_t>(busIdx)]) {
        obs_frontend_open_source_filters(host);
    }
}

bool AudioBusManager::copyBusFilters(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount || !isBusAllowedByLicense(busIdx)) {
        return false;
    }
    obs_source_t *host = busFxHosts_[static_cast<size_t>(busIdx)];
    return obs_inputswitcher::FilterClipboard::copyFromSource(host);
}

bool AudioBusManager::pasteBusFilters(int busIdx)
{
    if (busIdx < 0 || busIdx >= kBusCount || !isBusAllowedByLicense(busIdx)) {
        return false;
    }
    ensureBusFxHosts();
    obs_source_t *host = busFxHosts_[static_cast<size_t>(busIdx)];
    if (!obs_inputswitcher::FilterClipboard::pasteToSource(host)) {
        return false;
    }
    refreshBusFxFilterStates(true);
    scheduleSaveCollectionState();
    return true;
}

int AudioBusManager::busFilterCount(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return 0;
    }
    return busStates_[static_cast<size_t>(busIdx)].filterCount;
}

int AudioBusManager::busActiveFilterCount(int busIdx) const
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return 0;
    }
    return busStates_[static_cast<size_t>(busIdx)].activeFilterCount;
}

void AudioBusManager::moveChannel(const QString &sourceChannelId,
                                  const QString &targetChannelId,
                                  bool insertAfter)
{
    if (sourceChannelId.isEmpty() || targetChannelId.isEmpty() || sourceChannelId == targetChannelId) {
        return;
    }

    QStringList order;
    order.reserve(static_cast<qsizetype>(channels_.size()));
    for (const auto &ch : channels_) {
        if (!order.contains(ch.id)) {
            order.push_back(ch.id);
        }
    }

    const qsizetype srcIdx = order.indexOf(sourceChannelId);
    const qsizetype dstIdx = order.indexOf(targetChannelId);
    if (srcIdx < 0 || dstIdx < 0) {
        return;
    }

    order.removeAt(srcIdx);
    const qsizetype newDstIdx = order.indexOf(targetChannelId);
    if (newDstIdx < 0) {
        return;
    }
    const qsizetype insertIdx = insertAfter ? (newDstIdx + 1) : newDstIdx;
    order.insert(insertIdx, sourceChannelId);

    // Keep any temporarily missing IDs appended at the end so they preserve relative order if restored
    for (const QString &id : channelOrder_) {
        if (!order.contains(id) && order.size() < obs_inputswitcher::kMaxCollectionItems) {
            order.push_back(id);
        }
    }
    channelOrder_ = order;

    QHash<QString, int> rank;
    for (qsizetype i = 0; i < channelOrder_.size(); ++i) {
        rank.insert(channelOrder_[i], static_cast<int>(i));
    }
    std::stable_sort(channels_.begin(), channels_.end(), [&rank](const AudioChannelInfo &a, const AudioChannelInfo &b) {
        const int ra = rank.value(a.id, 1000000);
        const int rb = rank.value(b.id, 1000000);
        return ra < rb;
    });

    scheduleSaveCollectionState();
    emit channelsChanged();
}

void AudioBusManager::ensureOffAirRouterSource()
{
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return;
    }

    s_offAirRouterOwner.store(this, std::memory_order_release);
    registerOffAirRouterSource();

    auto createRouterInstance = [](obs_source_t *&slot, std::atomic<obs_source_t *> &rawAtomic, const char *name) {
        if (slot) {
            return;
        }
        slot = obs_source_create_private(kOffAirRouterSourceId, name, nullptr);
        if (slot) {
            obs_source_set_volume(slot, 1.0f);
            obs_source_set_muted(slot, false);
            rawAtomic.store(slot, std::memory_order_release);
        } else {
            blog(LOG_WARNING, "[InputSwitcher] Failed to create continuous audio router source '%s'", name);
        }
    };

    createRouterInstance(offAirRouterSourceA_, offAirRouterRawA_, "__inputswitcher_offair_audio_router_a__");
    createRouterInstance(offAirRouterSourceB_, offAirRouterRawB_, "__inputswitcher_offair_audio_router_b__");

    if (offAirRouterSourceA_ && offAirRouterSourceB_) {
        const uint32_t chA = findAvailableOffAirChannel(offAirChannelA_, UINT32_MAX, offAirRouterSourceA_);
        const uint32_t chB = findAvailableOffAirChannel(offAirChannelB_, chA, offAirRouterSourceB_);
        offAirChannelA_ = chA;
        offAirChannelB_ = chB;

        OBSSourceAutoRelease curA = obs_get_output_source(offAirChannelA_);
        OBSSourceAutoRelease curB = obs_get_output_source(offAirChannelB_);
        if (curA.Get() != offAirRouterSourceA_ || curB.Get() != offAirRouterSourceB_) {
            // Esvazia antes de acoplar aos canais de saída para não alterar activate_refs das fontes filhas
            clearOffAirRoutedSources();
            obs_set_output_source(offAirChannelA_, offAirRouterSourceA_);
            obs_set_output_source(offAirChannelB_, offAirRouterSourceB_);
            blog(LOG_INFO,
                 "[InputSwitcher] Continuous audio router attached to output channels %u & %u",
                 offAirChannelA_,
                 offAirChannelB_);
        }
    }
}

void AudioBusManager::destroyOffAirRouterSource()
{
    clearOffAirRoutedSources();
    if (s_offAirRouterOwner.load(std::memory_order_acquire) == this) {
        s_offAirRouterOwner.store(nullptr, std::memory_order_release);
    }
    offAirRouterRawA_.store(nullptr, std::memory_order_release);
    offAirRouterRawB_.store(nullptr, std::memory_order_release);

    auto releaseRouterInstance = [](uint32_t channel, obs_source_t *&slot) {
        if (!slot) {
            return;
        }
        OBSSourceAutoRelease cur = obs_get_output_source(channel);
        if (cur.Get() == slot) {
            obs_set_output_source(channel, nullptr);
        }
        obs_source_release(slot);
        slot = nullptr;
    };
    releaseRouterInstance(offAirChannelA_, offAirRouterSourceA_);
    releaseRouterInstance(offAirChannelB_, offAirRouterSourceB_);

    // Após desacoplar os canais e zerar s_offAirRouterOwner, aguarda brevemente eventuais leitores em curso
    // e libera todas as referências OBSSource mantidas nos slots de snapshot.
    for (int spin = 0; spin < 200; ++spin) {
        bool anyBusy = false;
        for (auto &slot : offAirSnapshots_) {
            if (slot.activeReaders.load(std::memory_order_seq_cst) > 0) {
                anyBusy = true;
                break;
            }
        }
        if (!anyBusy) {
            break;
        }
        QThread::msleep(1);
    }
    for (auto &slot : offAirSnapshots_) {
        if (slot.activeReaders.load(std::memory_order_seq_cst) == 0) {
            for (size_t k = 0; k < slot.count; ++k) {
                slot.sources[k] = nullptr;
            }
            slot.count = 0;
        }
    }
}

void AudioBusManager::onOffAirEnumActiveSources(void *data, obs_source_enum_proc_t enumCallback, void *param)
{
    obs_inputswitcher::safeInvokeNoLog([&]() {
        if (!data || !enumCallback) {
            return;
        }
        AudioBusManager *mgr = s_offAirRouterOwner.load(std::memory_order_acquire);
        if (!mgr || mgr->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        auto *parent = static_cast<obs_source_t *>(data);
        if (parent != mgr->offAirRouterRawA_.load(std::memory_order_acquire) &&
            parent != mgr->offAirRouterRawB_.load(std::memory_order_acquire)) {
            return;
        }

        OffAirReaderGuard guard(mgr);
        if (!guard.snap || guard.snap->count == 0) {
            return;
        }

        for (size_t i = 0; i < guard.snap->count; ++i) {
            obs_source_t *child = guard.snap->sources[i].Get();
            if (child && !obs_source_removed(child)) {
                enumCallback(parent, child, param);
            }
        }
    });
}

bool AudioBusManager::onOffAirAudioRender(void *data,
                                          uint64_t *tsOut,
                                          struct obs_source_audio_mix *audioOutput,
                                          uint32_t mixers,
                                          size_t channels,
                                          size_t sampleRate)
{
    return obs_inputswitcher::safeInvokeRetNoLog(false, [&]() -> bool {
        if (!data || !tsOut || !audioOutput || channels == 0 ||
            sampleRate == 0 || sampleRate > kMaxOffAirSampleRate) {
            return false;
        }

        AudioBusManager *mgr = s_offAirRouterOwner.load(std::memory_order_acquire);
        if (!mgr || mgr->shutDown_.load(std::memory_order_acquire) ||
            data != mgr->offAirRouterRawA_.load(std::memory_order_acquire)) {
            return false;
        }

        OffAirReaderGuard guard(mgr);
        if (!guard.snap || guard.snap->count == 0) {
            return false;
        }

        auto isLeafAudioInput = [](obs_source_t *raw) -> bool {
            return obs_source_get_type(raw) == OBS_SOURCE_TYPE_INPUT &&
                   (obs_source_get_output_flags(raw) & OBS_SOURCE_COMPOSITE) == 0;
        };

        uint64_t minTs = 0;
        for (size_t idx = 0; idx < guard.snap->count; ++idx) {
            obs_source_t *raw = guard.snap->sources[idx].Get();
            if (!raw || obs_source_removed(raw) || obs_source_audio_pending(raw) ||
                obs_source_muted(raw) || isLeafAudioInput(raw)) {
                continue;
            }
            const uint64_t ts = obs_source_get_audio_timestamp(raw);
            if (ts != 0 && (minTs == 0 || ts < minTs)) {
                minTs = ts;
            }
        }
        if (minTs == 0) {
            return false;
        }

        const size_t safeChannels = std::min<size_t>(channels, MAX_AUDIO_CHANNELS);
        for (size_t idx = 0; idx < guard.snap->count; ++idx) {
            obs_source_t *raw = guard.snap->sources[idx].Get();
            if (!raw || obs_source_removed(raw) || obs_source_audio_pending(raw) ||
                obs_source_muted(raw) || isLeafAudioInput(raw)) {
                continue;
            }
            const uint64_t ts = obs_source_get_audio_timestamp(raw);
            if (ts == 0 || ts < minTs) {
                continue;
            }

            const uint64_t diffNs = ts - minTs;
            if (diffNs >= 1000000000ULL) {
                continue;
            }
            const size_t pos = static_cast<size_t>((diffNs * static_cast<uint64_t>(sampleRate)) / 1000000000ULL);
            if (pos >= AUDIO_OUTPUT_FRAMES) {
                continue;
            }

            const uint32_t childMixers = obs_source_get_audio_mixers(raw) & mixers & kManagedBusBitsMask;
            if (childMixers == 0) {
                continue;
            }

            struct obs_source_audio_mix childAudio = {};
            obs_source_get_audio_mix(raw, &childAudio);

            for (size_t mixIdx = 0; mixIdx < MAX_AUDIO_MIXES; ++mixIdx) {
                if ((childMixers & (1u << mixIdx)) == 0) {
                    continue;
                }
                for (size_t ch = 0; ch < safeChannels; ++ch) {
                    const float *srcBuf = childAudio.output[mixIdx].data[ch];
                    float *dstBuf = audioOutput->output[mixIdx].data[ch];
                    if (!srcBuf || !dstBuf) {
                        continue;
                    }
                    for (size_t i = pos; i < AUDIO_OUTPUT_FRAMES; ++i) {
                        dstBuf[i] += sanitizeSample(srcBuf[i - pos]);
                    }
                }
            }
        }

        *tsOut = minTs;
        return true;
    });
}

AudioChannelInfo *AudioBusManager::findChannel(const QString &channelId)
{
    for (auto &ch : channels_) {
        if (ch.id == channelId) {
            return &ch;
        }
    }
    return nullptr;
}

void AudioBusManager::refreshChannels()
{
    refreshChannelsPending_.store(false, std::memory_order_release);
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    QHash<QString, bool> previousSolo;
    for (const auto &ch : channels_) {
        if (ch.soloEnabled) {
            previousSolo.insert(ch.id, true);
        }
    }

    clearChannelMeters();

    std::vector<AudioChannelInfo> nextChannels;
    QSet<obs_source_t *> seenAudioSources;
    QSet<QString> nextIds;

    auto appendAudioSource = [this, &nextChannels, &seenAudioSources, &previousSolo, &nextIds](
                                 obs_source_t *audioSrc,
                                 obs_source_t *ownerScene,
                                 const QString &sceneName,
                                 bool isGlobal,
                                 int indexWithinScene) {
        if (!audioSrc || obs_source_removed(audioSrc)) {
            return;
        }
        if (const char *srcId = obs_source_get_id(audioSrc)) {
            if (std::strcmp(srcId, kBusFxHostSourceId) == 0 ||
                std::strcmp(srcId, kOffAirRouterSourceId) == 0) {
                return;
            }
        }
        if ((obs_source_get_output_flags(audioSrc) & OBS_SOURCE_AUDIO) == 0) {
            return;
        }
        if (seenAudioSources.contains(audioSrc)) {
            return;
        }
        seenAudioSources.insert(audioSrc);

        const QString id = sourcePersistentId(audioSrc);
        if (id.isEmpty()) {
            return;
        }
        nextIds.insert(id);

        const char *rawSrcName = obs_source_get_name(audioSrc);
        const QString srcName = rawSrcName
            ? QString::fromUtf8(rawSrcName)
            : obs_inputswitcher::i18n::tr("AudioBus.DefaultChannelName");

        AudioChannelInfo info;
        info.id = id;
        if (isGlobal || sceneName.isEmpty()) {
            info.label = srcName;
        } else if (indexWithinScene == 0) {
            info.label = sceneName;
        } else {
            info.label = QStringLiteral("%1 (%2)").arg(sceneName, srcName);
        }

        info.audioWeak = OBSGetWeakRef(audioSrc);
        info.ownerSceneWeak = ownerScene ? OBSGetWeakRef(ownerScene) : OBSWeakSource();
        info.isGlobal = isGlobal;
        info.afvEnabled = !isGlobal && savedAfvById_.value(id, false);
        info.soloEnabled = previousSolo.value(id, false);
        info.collapsed = savedCollapsedById_.value(id, false);

        if (savedMonitorById_.contains(id)) {
            info.monitorEnabled = savedMonitorById_.value(id);
        } else {
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 33
            info.monitorEnabled = obs_source_get_monitoring_enabled(audioSrc);
#else
            info.monitorEnabled = (obs_source_get_monitoring_type(audioSrc) != OBS_MONITORING_TYPE_NONE);
#endif
            savedMonitorById_.insert(id, info.monitorEnabled);
        }

        if (savedDesiredMaskById_.contains(id)) {
            info.desiredBusMask = savedDesiredMaskById_.value(id) & kManagedBusBitsMask;
        } else {
            info.desiredBusMask = 0x01u; // Por padrão endereça somente ao Bus M (Trilha 1)
            savedDesiredMaskById_.insert(id, info.desiredBusMask);
        }

        if (!baseChannelVolumeById_.contains(id)) {
            baseChannelVolumeById_.insert(id, obs_source_get_volume(audioSrc));
        }

        // Volmeter por canal alimenta os VUs dos Buses (especialmente A..D quando fora do PGM)
        if (obs_volmeter_t *vm = obs_volmeter_create(OBS_FADER_LOG)) {
            if (obs_volmeter_attach_source(vm, audioSrc)) {
                auto binding = std::make_unique<ChannelMeterBinding>();
                binding->manager = this;
                binding->channelId = id;
                binding->volmeter = vm;
                obs_volmeter_add_callback(vm, &AudioBusManager::onChannelVolmeterUpdated, binding.get());
                channelMeters_.push_back(std::move(binding));
            } else {
                obs_volmeter_destroy(vm);
            }
        }

        nextChannels.push_back(std::move(info));
    };

    // 1. Fontes de áudio dentro de cada Scene-Backed Input
    obs_frontend_source_list scenes = {};
    obs_frontend_get_scenes(&scenes);
    for (size_t i = 0; i < scenes.sources.num; ++i) {
        obs_source_t *sceneSrc = scenes.sources.array[i];
        if (!sceneSrc) {
            continue;
        }
        obs_scene_t *scene = obs_scene_from_source(sceneSrc);
        if (!scene) {
            continue;
        }

        const char *rawSceneName = obs_source_get_name(sceneSrc);
        const QString sceneName = rawSceneName ? QString::fromUtf8(rawSceneName) : QString();

        struct SceneAudioCollector {
            std::vector<OBSSource> list;
        } collector;

        auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            return obs_inputswitcher::safeInvokeRet("AudioBusManager::refreshChannels::enumCb", true, [&]() -> bool {
                obs_source_t *src = item ? obs_sceneitem_get_source(item) : nullptr;
                if (!src || obs_source_is_scene(src)) {
                    return true;
                }
                if ((obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO) != 0) {
                    auto *c = static_cast<SceneAudioCollector *>(param);
                    const bool exists = std::any_of(c->list.cbegin(), c->list.cend(),
                                                    [src](const OBSSource &s) { return s.Get() == src; });
                    if (!exists) {
                        c->list.emplace_back(src);
                    }
                }
                return true;
            });
        };
        obs_scene_enum_items(scene, enumCb, &collector);

        for (size_t k = 0; k < collector.list.size(); ++k) {
            obs_source_t *s = collector.list[k].Get();
            const char *rawN = s ? obs_source_get_name(s) : nullptr;
            const QString sName = rawN ? QString::fromUtf8(rawN) : QString();
            if (!sName.endsWith(QLatin1String(" [Fonte B]"))) {
                appendAudioSource(s, sceneSrc, sceneName, false, static_cast<int>(k));
            }
        }
        // Attach Playlist Slot B ([Fonte B]) to the scene's primary channel instead of creating a duplicate fader
        for (size_t k = 0; k < collector.list.size(); ++k) {
            obs_source_t *auxSrc = collector.list[k].Get();
            const char *rawN = auxSrc ? obs_source_get_name(auxSrc) : nullptr;
            const QString sName = rawN ? QString::fromUtf8(rawN) : QString();
            if (!sName.endsWith(QLatin1String(" [Fonte B]")) || obs_source_removed(auxSrc) ||
                seenAudioSources.contains(auxSrc)) {
                continue;
            }
            bool attached = false;
            for (auto &primaryCh : nextChannels) {
                if (primaryCh.isGlobal || !primaryCh.ownerSceneWeak || primaryCh.auxAudioWeak) {
                    continue;
                }
                OBSSourceAutoRelease ownerSrc = OBSGetStrongRef(primaryCh.ownerSceneWeak);
                if (ownerSrc && ownerSrc.Get() == sceneSrc) {
                    seenAudioSources.insert(auxSrc);
                    primaryCh.auxAudioWeak = OBSGetWeakRef(auxSrc);
                    nextIds.insert(primaryCh.id + QStringLiteral("#aux"));
                    if (obs_volmeter_t *vm = obs_volmeter_create(OBS_FADER_LOG)) {
                        if (obs_volmeter_attach_source(vm, auxSrc)) {
                            auto binding = std::make_unique<ChannelMeterBinding>();
                            binding->manager = this;
                            binding->channelId = primaryCh.id;
                            binding->volmeter = vm;
                            obs_volmeter_add_callback(vm, &AudioBusManager::onChannelVolmeterUpdated, binding.get());
                            channelMeters_.push_back(std::move(binding));
                        } else {
                            obs_volmeter_destroy(vm);
                        }
                    }
                    attached = true;
                    break;
                }
            }
            if (!attached) {
                appendAudioSource(auxSrc, sceneSrc, sceneName, false, static_cast<int>(k));
            }
        }
    }
    obs_frontend_source_list_free(&scenes);

    // 2. Canais globais padrão do OBS (Desktop Audio e Mic/Aux -> canais 1..5)
    for (uint32_t ch = 1; ch <= 5; ++ch) {
        OBSSourceAutoRelease globalSrc = obs_get_output_source(ch);
        if (globalSrc) {
            appendAudioSource(globalSrc.Get(), nullptr, QString(), true, 0);
        }
    }

    // Libera eventuais PFL holds de canais que foram removidos
    for (auto it = activePflHolds_.begin(); it != activePflHolds_.end();) {
        if (!nextIds.contains(it.key())) {
            OBSSourceAutoRelease heldSrc = OBSGetStrongRef(it.value());
            if (heldSrc) {
                obs_source_dec_active(heldSrc);
            }
            it = activePflHolds_.erase(it);
        } else {
            ++it;
        }
    }

    if (!channelOrder_.isEmpty()) {
        QHash<QString, int> rank;
        for (qsizetype i = 0; i < channelOrder_.size(); ++i) {
            rank.insert(channelOrder_[i], static_cast<int>(i));
        }
        std::stable_sort(nextChannels.begin(), nextChannels.end(),
                         [&rank](const AudioChannelInfo &a, const AudioChannelInfo &b) {
                             return rank.value(a.id, 1000000) < rank.value(b.id, 1000000);
                         });
    }

    channels_ = std::move(nextChannels);
    rebuildSceneItemSignals();
    updateAudioStates();
    emit channelsChanged();
}

void AudioBusManager::rebuildSceneItemSignals()
{
    sceneItemSignals_.clear();
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    obs_frontend_source_list scenes = {};
    obs_frontend_get_scenes(&scenes);
    for (size_t i = 0; i < scenes.sources.num; ++i) {
        obs_source_t *sceneSrc = scenes.sources.array[i];
        signal_handler_t *sh = sceneSrc ? obs_source_get_signal_handler(sceneSrc) : nullptr;
        if (!sh) {
            continue;
        }
        sceneItemSignals_.emplace_back(sh, "item_add", &AudioBusManager::onSceneItemChangedSignal, this);
        sceneItemSignals_.emplace_back(sh, "item_remove", &AudioBusManager::onSceneItemChangedSignal, this);
        sceneItemSignals_.emplace_back(sh, "item_visible", &AudioBusManager::onSceneItemChangedSignal, this);
    }
    obs_frontend_source_list_free(&scenes);

    for (const auto &ch : channels_) {
        OBSSourceAutoRelease src = OBSGetStrongRef(ch.audioWeak);
        signal_handler_t *sh = src ? obs_source_get_signal_handler(src) : nullptr;
        if (sh) {
            sceneItemSignals_.emplace_back(sh, "mute", &AudioBusManager::onSourceMuteSignal, this);
        }
    }
}

void AudioBusManager::onSceneItemChangedSignal(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("AudioBusManager::onSceneItemChangedSignal", [&]() {
        (void)cd;
        auto *self = static_cast<AudioBusManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        self->scheduleUpdateAudioStates();
    });
}

void AudioBusManager::onSourceMuteSignal(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("AudioBusManager::onSourceMuteSignal", [&]() {
        (void)cd;
        auto *self = static_cast<AudioBusManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) ||
            self->applyingAfvMute_.load(std::memory_order_acquire)) {
            return;
        }
        self->scheduleUpdateAudioStates();
    });
}

void AudioBusManager::updateAudioStates()
{
    updateAudioStatesPending_.store(false, std::memory_order_release);
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return;
    }

    syncBusLinearGains();

    bool anyBusSolo = false;
    for (int b = 0; b < kBusCount; ++b) {
        if (busStates_[static_cast<size_t>(b)].soloEnabled) {
            anyBusSolo = true;
            break;
        }
    }

    bool anyChanSolo = false;
    for (const auto &ch : channels_) {
        if (ch.soloEnabled) {
            anyChanSolo = true;
            break;
        }
    }

    const bool nextSoloActive = anyBusSolo || anyChanSolo;
    const bool soloChanged = (nextSoloActive != soloActive_);
    soloActive_ = nextSoloActive;
    for (int bus = 0; bus < kBusCount; ++bus) {
        const auto &bs = busStates_[static_cast<size_t>(bus)];
        busMonitorPreFader_[static_cast<size_t>(bus)].store(
            !soloActive_ && bs.monitorEnabled, std::memory_order_release);
    }

    ensureOffAirRouterSource();

    std::vector<OBSSource> nextOffAirRoutedSources;
    QStringList continuousLabels;

    OBSSourceAutoRelease programScene = obs_frontend_get_current_scene();

#if defined(__linux__) || defined(_WIN32)
    QString hpDev = headphoneDeviceId().trimmed();
    if (hpDev.isEmpty() || hpDev.compare(QLatin1String("default"), Qt::CaseInsensitive) == 0) {
        hpDev = QString::fromLatin1(AudioOutputRouter::kDefaultDeviceId);
    }
    struct DesiredChannelListen {
        OBSWeakSource weak;
        bool postFader = false;
        bool ignoreMute = false;
    };
    std::vector<DesiredChannelListen> desiredPflSources;
    desiredPflSources.reserve(AudioOutputRouter::kChannelMonSlotCount);
#endif

    for (const auto &ch : channels_) {
        OBSSourceAutoRelease src = OBSGetStrongRef(ch.audioWeak);
        if (!src) {
            continue;
        }
        OBSSourceAutoRelease auxSrc = ch.auxAudioWeak ? OBSGetStrongRef(ch.auxAudioWeak) : OBSSourceAutoRelease();

        const bool onAir = isChannelOnProgram(ch, programScene.Get());
        const bool isSoloMode = soloActive_ && ch.soloEnabled;
        const bool channelWantsListen = soloActive_ ? ch.soloEnabled : ch.monitorEnabled;
        bool routedViaDirectMonitor = false;
#if defined(__linux__) || defined(_WIN32)
        routedViaDirectMonitor = channelWantsListen && outputRouter_ &&
            static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount;
#endif

        // 1. AFV: abre o som quando no ar OU em Solo (AFL) / fallback nativo (MON PFL lê sinal bruto via ignoreMute)
        if (ch.afvEnabled && !ch.isGlobal) {
            const bool shouldUnmute = onAir || (channelWantsListen && (isSoloMode || !routedViaDirectMonitor));
            const bool shouldMute = !shouldUnmute;
            if (obs_source_muted(src) != shouldMute) {
                applyingAfvMute_.store(true, std::memory_order_release);
                obs_source_set_muted(src, shouldMute);
                applyingAfvMute_.store(false, std::memory_order_release);
            }
            if (auxSrc && obs_source_muted(auxSrc) != shouldMute) {
                applyingAfvMute_.store(true, std::memory_order_release);
                obs_source_set_muted(auxSrc, shouldMute);
                applyingAfvMute_.store(false, std::memory_order_release);
            }
        } else if (!ch.isGlobal && auxSrc) {
            const bool primaryMuted = obs_source_muted(src);
            if (obs_source_muted(auxSrc) != primaryMuted) {
                applyingAfvMute_.store(true, std::memory_order_release);
                obs_source_set_muted(auxSrc, primaryMuted);
                applyingAfvMute_.store(false, std::memory_order_release);
            }
        }

        // 2. Avalia em quais Buses o canal está ativo e desmutado no momento:
        //    - Todos os Buses (M, A..D) enviam áudio quando desmutados e não barrados por AFV fora do PGM
        //    - O botão AFV restringe o envio para quando o canal estiver no PGM (ou se MUTE estiver ativo)
        //    - Roteamento pós-fader A..D -> M ocorre na thread de áudio em onRawBusAudio/Unclamped
        const bool isMutedOnBus = obs_source_muted(src) || (ch.afvEnabled && !ch.isGlobal && !onAir);
        const uint32_t unmutedPreFaderBusMask = isMutedOnBus ? 0u : (ch.desiredBusMask & kManagedBusBitsMask);
        uint32_t activeBusMask = 0;
        bool channelFedToMutedPflBus = false;
        if (!isMutedOnBus) {
            for (int bus = 0; bus < kBusCount; ++bus) {
                const auto &bs = busStates_[static_cast<size_t>(bus)];
                if ((ch.desiredBusMask & (1u << bus)) != 0) {
                    if (!bs.muted) {
                        activeBusMask |= (1u << bus);
                    } else if (!soloActive_ && bs.monitorEnabled) {
                        channelFedToMutedPflBus = true;
                    }
                }
            }
        }

        // 3. Mantém fonte ativa e roteada de forma contínua para canais não-AFV (inclusive no PGM, sem fade de transição)
        const bool needsContinuousBus = !ch.isGlobal && !ch.afvEnabled && activeBusMask != 0;
        const bool needsPflHold = !ch.isGlobal && (channelWantsListen || channelFedToMutedPflBus || needsContinuousBus);
        setPflActiveHold(ch.id, src.Get(), needsPflHold);
        if (auxSrc) {
            setPflActiveHold(ch.id + QStringLiteral("#aux"), auxSrc.Get(), needsPflHold);
        }

        if (needsContinuousBus && !obs_source_removed(src.Get())) {
            nextOffAirRoutedSources.emplace_back(src.Get());
            continuousLabels.push_back(QStringLiteral("%1[0x%2]").arg(ch.label).arg(activeBusMask, 0, 16));
        }
        if (needsContinuousBus && auxSrc && !obs_source_removed(auxSrc.Get())) {
            nextOffAirRoutedSources.emplace_back(auxSrc.Get());
        }

        // 4. Roteamento de trilhas: fora do PGM alimenta todos os Buses (M..D) com envio ativo no momento
        const uint32_t currentMixers = obs_source_get_audio_mixers(src);
        const uint32_t preservedOtherTracks = currentMixers & ~kManagedBusBitsMask;
        const uint32_t managed = onAir ? effectiveChannelMixers(ch, false) : activeBusMask;
        const uint32_t targetMixers = preservedOtherTracks | managed;
        if (targetMixers != currentMixers) {
            obs_source_set_audio_mixers(src, targetMixers);
        }
        if (auxSrc) {
            const uint32_t auxMixers = obs_source_get_audio_mixers(auxSrc);
            const uint32_t auxPreserved = auxMixers & ~kManagedBusBitsMask;
            const uint32_t auxTarget = auxPreserved | managed;
            if (auxTarget != auxMixers) {
                obs_source_set_audio_mixers(auxSrc, auxTarget);
            }
        }

        // 5. Pré-escuta por Canal: Solo = AFL (pós-fader, respeita Mute) | MON = PFL (pré-fader bruto, ignora Mute)
        //    Também inclui canais enviados para um Bus mutado com MON (PFL) ativo.
        //    No Linux/Windows, roteamos até kChannelMonSlotCount canais via AudioOutputRouter (baixa latência),
        //    contornando o monitor nativo do OBS.
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 33
        bool wantObsMonitor = false;
        if (channelWantsListen) {
#if defined(__linux__) || defined(_WIN32)
            if (routedViaDirectMonitor) {
                desiredPflSources.push_back({ch.audioWeak, /*postFader=*/isSoloMode, /*ignoreMute=*/!isSoloMode});
                if (auxSrc && static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount) {
                    desiredPflSources.push_back({ch.auxAudioWeak, /*postFader=*/isSoloMode, /*ignoreMute=*/!isSoloMode});
                }
            } else {
                wantObsMonitor = true;
            }
#else
            wantObsMonitor = true;
#endif
        } else if (channelFedToMutedPflBus) {
#if defined(__linux__) || defined(_WIN32)
            if (outputRouter_ && static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount) {
                desiredPflSources.push_back({ch.audioWeak, /*postFader=*/true, /*ignoreMute=*/false});
                if (auxSrc && static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount) {
                    desiredPflSources.push_back({ch.auxAudioWeak, /*postFader=*/true, /*ignoreMute=*/false});
                }
            }
#endif
        }
        if (obs_source_get_monitoring_enabled(src) != wantObsMonitor) {
            obs_source_set_monitoring_enabled(src, wantObsMonitor);
        }
        if (auxSrc && obs_source_get_monitoring_enabled(auxSrc) != wantObsMonitor) {
            obs_source_set_monitoring_enabled(auxSrc, wantObsMonitor);
        }
#else
        enum obs_monitoring_type targetMonitorType = OBS_MONITORING_TYPE_NONE;
        if (channelWantsListen) {
#if defined(__linux__) || defined(_WIN32)
            if (routedViaDirectMonitor) {
                desiredPflSources.push_back({ch.audioWeak, /*postFader=*/isSoloMode, /*ignoreMute=*/!isSoloMode});
                if (auxSrc && static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount) {
                    desiredPflSources.push_back({ch.auxAudioWeak, /*postFader=*/isSoloMode, /*ignoreMute=*/!isSoloMode});
                }
            } else {
                targetMonitorType = (onAir || activeBusMask != 0)
                    ? OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT
                    : OBS_MONITORING_TYPE_MONITOR_ONLY;
            }
#else
            targetMonitorType = (onAir || activeBusMask != 0)
                ? OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT
                : OBS_MONITORING_TYPE_MONITOR_ONLY;
#endif
        } else if (channelFedToMutedPflBus) {
#if defined(__linux__) || defined(_WIN32)
            if (outputRouter_ && static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount) {
                desiredPflSources.push_back({ch.audioWeak, /*postFader=*/true, /*ignoreMute=*/false});
                if (auxSrc && static_cast<int>(desiredPflSources.size()) < AudioOutputRouter::kChannelMonSlotCount) {
                    desiredPflSources.push_back({ch.auxAudioWeak, /*postFader=*/true, /*ignoreMute=*/false});
                }
            }
#endif
        }
        if (obs_source_get_monitoring_type(src) != targetMonitorType) {
            obs_source_set_monitoring_type(src, targetMonitorType);
        }
        if (auxSrc && obs_source_get_monitoring_type(auxSrc) != targetMonitorType) {
            obs_source_set_monitoring_type(auxSrc, targetMonitorType);
        }
#endif

        // 6. Aplica ganho relativo dos Buses
        applyChannelVolumeWithBusGain(ch);

        // 7. Atualiza quais Buses este canal alimenta no VU Meter (funciona fora do PGM para M..D)
        for (const auto &binding : channelMeters_) {
            if (binding && binding->channelId == ch.id) {
                binding->activeBusMask.store(activeBusMask, std::memory_order_relaxed);
                binding->unmutedPreFaderBusMask.store(unmutedPreFaderBusMask, std::memory_order_relaxed);
            }
        }
    }

    publishOffAirSnapshot(nextOffAirRoutedSources);

    const QString summary = continuousLabels.isEmpty()
        ? QStringLiteral("(none)")
        : continuousLabels.join(QStringLiteral(", "));
    if (summary != lastLoggedOffAirSummary_) {
        lastLoggedOffAirSummary_ = summary;
        const QByteArray utf8 = summary.toUtf8();
        blog(LOG_INFO, "[InputSwitcher] Continuous bus audio channels: %s", utf8.constData());
    }

    // 8. Monitoramento pós-fader de Buses (M..D) e pré-escuta de Canais nos fones via AudioOutputRouter
    if (outputRouter_) {
#if defined(__linux__) || defined(_WIN32)
        for (int i = 0; i < AudioOutputRouter::kChannelMonSlotCount; ++i) {
            auto &binding = channelPflBindings_[static_cast<size_t>(i)];
            const bool hasDesired = (i < static_cast<int>(desiredPflSources.size()));
            const OBSWeakSource targetWeak = hasDesired
                ? desiredPflSources[static_cast<size_t>(i)].weak
                : OBSWeakSource();
            const bool targetPostFader = hasDesired && desiredPflSources[static_cast<size_t>(i)].postFader;
            const bool targetIgnoreMute = hasDesired && desiredPflSources[static_cast<size_t>(i)].ignoreMute;

            binding.postFader.store(targetPostFader, std::memory_order_release);
            binding.ignoreMute.store(targetIgnoreMute, std::memory_order_release);

            if (binding.sourceWeak != targetWeak) {
                binding.active.store(false, std::memory_order_release);
                if (binding.sourceWeak) {
                    if (OBSSourceAutoRelease oldSrc = OBSGetStrongRef(binding.sourceWeak)) {
                        obs_source_remove_audio_capture_callback(
                            oldSrc.Get(), &AudioBusManager::onChannelPflAudio, &binding);
                    }
                }
                binding.sourceWeak = targetWeak;
                if (targetWeak) {
                    if (OBSSourceAutoRelease newSrc = OBSGetStrongRef(targetWeak)) {
                        obs_source_add_audio_capture_callback(
                            newSrc.Get(), &AudioBusManager::onChannelPflAudio, &binding);
                        binding.active.store(true, std::memory_order_release);
                    } else {
                        binding.sourceWeak = OBSWeakSource();
                    }
                }
            }
            const QString targetDev = binding.sourceWeak ? hpDev : QString();
            if (binding.deviceId != targetDev) {
                binding.deviceId = targetDev;
                outputRouter_->setChannelMonitorDevice(i, targetDev);
            }
        }
#else
        QString hpDev = headphoneDeviceId().trimmed();
        if (hpDev.isEmpty() || hpDev.compare(QLatin1String("default"), Qt::CaseInsensitive) == 0) {
            hpDev = QString::fromLatin1(AudioOutputRouter::kDefaultDeviceId);
        }
#endif
        for (int bus = 0; bus < kBusCount; ++bus) {
            const auto &bs = busStates_[static_cast<size_t>(bus)];
            const bool busWantsListen = soloActive_ ? bs.soloEnabled : bs.monitorEnabled;
            const QString targetDev = busWantsListen ? hpDev : QString();
            if (lastHeadphoneMonitorDev_[static_cast<size_t>(bus)] != targetDev) {
                lastHeadphoneMonitorDev_[static_cast<size_t>(bus)] = targetDev;
                outputRouter_->setBusHeadphoneMonitor(bus, targetDev);
            }
        }
    }

    if (soloChanged) {
        emit soloStateChanged(soloActive_);
    }
    emit audioStatesUpdated();
}

void AudioBusManager::setChannelBusEnabled(const QString &channelId, int busIdx, bool enabled)
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return;
    }
    if (enabled && !isBusAllowedByLicense(busIdx)) {
        return;
    }
    AudioChannelInfo *ch = findChannel(channelId);
    if (!ch) {
        return;
    }

    const uint32_t bit = (1u << busIdx);
    if (enabled) {
        ch->desiredBusMask |= bit;
    } else {
        ch->desiredBusMask &= ~bit;
    }
    savedDesiredMaskById_.insert(ch->id, ch->desiredBusMask);
    updateAudioStates();
    scheduleSaveCollectionState();
    emit channelStateChanged(channelId);
}

void AudioBusManager::setChannelAfv(const QString &channelId, bool enabled)
{
    AudioChannelInfo *ch = findChannel(channelId);
    if (!ch || ch->isGlobal || ch->afvEnabled == enabled) {
        return;
    }

    ch->afvEnabled = enabled;
    savedAfvById_.insert(ch->id, enabled);
    updateAudioStates();
    scheduleSaveCollectionState();
    emit channelStateChanged(channelId);
}

std::vector<QString> AudioBusManager::findChannelIdsForScene(const OBSWeakSource &sceneWeak) const
{
    std::vector<QString> result;
    OBSSourceAutoRelease targetSceneSrc = OBSGetStrongRef(sceneWeak);
    if (!targetSceneSrc) {
        return result;
    }

    for (const auto &ch : channels_) {
        if (ch.isGlobal || !ch.ownerSceneWeak) {
            continue;
        }
        OBSSourceAutoRelease ownerSrc = OBSGetStrongRef(ch.ownerSceneWeak);
        if (ownerSrc && ownerSrc.Get() == targetSceneSrc.Get()) {
            result.push_back(ch.id);
        }
    }

    if (!result.empty()) {
        return result;
    }

    // Fallback para Virtual Inputs ou MultiViews cujo áudio está em cenas aninhadas
    for (const auto &ch : channels_) {
        if (ch.isGlobal) {
            continue;
        }
        OBSSourceAutoRelease audioSrc = OBSGetStrongRef(ch.audioWeak);
        OBSSourceAutoRelease ownerSrc = ch.ownerSceneWeak ? OBSGetStrongRef(ch.ownerSceneWeak) : OBSSourceAutoRelease();
        if (audioSrc && isSourceOrSceneVisibleInSceneSource(targetSceneSrc.Get(), audioSrc.Get(), ownerSrc.Get())) {
            result.push_back(ch.id);
        }
    }

    return result;
}

bool AudioBusManager::isSceneAfvEnabled(const OBSWeakSource &sceneWeak) const
{
    const std::vector<QString> ids = findChannelIdsForScene(sceneWeak);
    for (const QString &id : ids) {
        for (const auto &ch : channels_) {
            if (ch.id == id && ch.afvEnabled) {
                return true;
            }
        }
    }
    return false;
}

void AudioBusManager::setSceneAfvEnabled(const OBSWeakSource &sceneWeak, bool enabled)
{
    const std::vector<QString> ids = findChannelIdsForScene(sceneWeak);
    for (const QString &id : ids) {
        setChannelAfv(id, enabled);
    }
}

void AudioBusManager::setChannelSolo(const QString &channelId, bool enabled)
{
    AudioChannelInfo *target = findChannel(channelId);
    if (!target || target->soloEnabled == enabled) {
        return;
    }

    target->soloEnabled = enabled;
    updateAudioStates();
    emit channelStateChanged(channelId);
}

void AudioBusManager::setChannelMonitor(const QString &channelId, bool enabled)
{
    AudioChannelInfo *target = findChannel(channelId);
    if (!target || target->monitorEnabled == enabled) {
        return;
    }

    target->monitorEnabled = enabled;
    savedMonitorById_.insert(target->id, enabled);
    updateAudioStates();
    scheduleSaveCollectionState();
    emit channelStateChanged(channelId);
}

void AudioBusManager::setChannelCollapsed(const QString &channelId, bool collapsed)
{
    if (channelId.isEmpty()) {
        return;
    }
    if (collapsed) {
        savedCollapsedById_.insert(channelId, true);
    } else {
        savedCollapsedById_.remove(channelId);
    }
    scheduleSaveCollectionState();
    if (AudioChannelInfo *target = findChannel(channelId)) {
        target->collapsed = collapsed;
        emit channelStateChanged(channelId);
    }
}

void AudioBusManager::clearAllSolo()
{
    bool changed = false;
    for (auto &ch : channels_) {
        if (ch.soloEnabled) {
            ch.soloEnabled = false;
            changed = true;
        }
    }
    for (auto &bs : busStates_) {
        if (bs.soloEnabled) {
            bs.soloEnabled = false;
            changed = true;
        }
    }
    if (!changed && !soloActive_) {
        return;
    }
    updateAudioStates();
    emit busStatesChanged();
}

void AudioBusManager::setBusMuted(int busIdx, bool muted)
{
    if (busIdx < 0 || busIdx >= kBusCount || !isBusAllowedByLicense(busIdx)) {
        return;
    }
    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    if (bs.muted == muted) {
        return;
    }
    bs.muted = muted;
    syncBusLinearGains();
    if (outputRouter_) {
        outputRouter_->setBusMuted(busIdx, muted);
    }
    updateAudioStates();
    scheduleSaveCollectionState();
    emit busStatesChanged();
}

void AudioBusManager::setBusRouteToMaster(int busIdx, bool routeToM)
{
    if (busIdx <= 0 || busIdx >= kBusCount || !isBusAllowedByLicense(busIdx)) {
        return;
    }
    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    if (bs.routeToMaster == routeToM) {
        return;
    }
    bs.routeToMaster = routeToM;
    syncBusLinearGains();
    updateAudioStates();
    scheduleSaveCollectionState();
    emit busStatesChanged();
}

void AudioBusManager::setBusSolo(int busIdx, bool solo)
{
    if (busIdx < 0 || busIdx >= kBusCount || (solo && !isBusAllowedByLicense(busIdx))) {
        return;
    }
    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    if (bs.soloEnabled == solo) {
        return;
    }
    bs.soloEnabled = solo;
    updateAudioStates();
    emit busStatesChanged();
}

void AudioBusManager::setBusMonitor(int busIdx, bool monitor)
{
    if (busIdx < 0 || busIdx >= kBusCount || (monitor && !isBusAllowedByLicense(busIdx))) {
        return;
    }
    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    if (bs.monitorEnabled == monitor) {
        return;
    }
    bs.monitorEnabled = monitor;
    updateAudioStates();
    emit busStatesChanged();
}

void AudioBusManager::setBusCollapsed(int busIdx, bool collapsed)
{
    if (busIdx < 0 || busIdx >= kBusCount) {
        return;
    }
    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    if (bs.collapsed == collapsed) {
        return;
    }
    bs.collapsed = collapsed;
    scheduleSaveCollectionState();
    emit busStatesChanged();
}

void AudioBusManager::setBusFaderDeflection(int busIdx, float deflection)
{
    if (busIdx < 0 || busIdx >= kBusCount || !std::isfinite(deflection) || !isBusAllowedByLicense(busIdx)) {
        return;
    }
    const float clamped = std::clamp(deflection, 0.0f, 1.0f);
    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    if (std::fabs(bs.faderDeflection - clamped) < 1e-4f) {
        return;
    }
    bs.faderDeflection = clamped;
    syncBusLinearGains();
    scheduleSaveCollectionState();
    emit busStatesChanged();
}

std::vector<AudioOutputDeviceInfo> AudioBusManager::availableOutputDevices() const
{
    return outputRouter_ ? outputRouter_->availableDevices() : std::vector<AudioOutputDeviceInfo>{};
}

QString AudioBusManager::outputDeviceDisplayName(const QString &deviceId) const
{
    return outputRouter_ ? outputRouter_->deviceDisplayName(deviceId) : deviceId;
}

std::vector<std::pair<QString, QString>> AudioBusManager::availableMonitoringDevices() const
{
    std::vector<std::pair<QString, QString>> list;
    if (!obs_audio_monitoring_available()) {
        return list;
    }
    obs_enum_audio_monitoring_devices(
        [](void *data, const char *name, const char *id) -> bool {
            return obs_inputswitcher::safeInvokeRet("AudioBusManager::enumMonDev", true, [&]() -> bool {
                auto *out = static_cast<std::vector<std::pair<QString, QString>> *>(data);
                if (out && name && id) {
                    out->emplace_back(QString::fromUtf8(name), QString::fromUtf8(id));
                }
                return true;
            });
        },
        &list);
    return list;
}

QString AudioBusManager::headphoneDeviceId() const
{
    if (!savedHeadphoneId_.isEmpty()) {
        return savedHeadphoneId_;
    }
    const char *curName = nullptr;
    const char *curId = nullptr;
    obs_get_audio_monitoring_device(&curName, &curId);
    return curId ? QString::fromUtf8(curId) : QString();
}

QString AudioBusManager::headphoneDeviceName() const
{
    if (!savedHeadphoneName_.isEmpty()) {
        return savedHeadphoneName_;
    }
    const char *curName = nullptr;
    const char *curId = nullptr;
    obs_get_audio_monitoring_device(&curName, &curId);
    return curName ? QString::fromUtf8(curName) : QString();
}

void AudioBusManager::setBusOutputDevice(int busIdx, const QString &deviceId)
{
    if (busIdx < 0 || busIdx >= kBusCount || !isBusAllowedByLicense(busIdx)) {
        return;
    }

    auto &bs = busStates_[static_cast<size_t>(busIdx)];
    bs.outputDeviceId = deviceId;
    if (outputRouter_) {
        outputRouter_->setBusMuted(busIdx, bs.muted);
        outputRouter_->setBusDevice(busIdx, deviceId);
        bs.outputActive = outputRouter_->isBusActive(busIdx);
    }
    saveAudioRoutingPreferences();
    emit busStatesChanged();
}

void AudioBusManager::setHeadphoneDevice(const QString &deviceId, const QString &deviceName)
{
    if (!obs_audio_monitoring_available()) {
        return;
    }

    QString resolvedName = deviceName.trimmed();
    if (resolvedName.isEmpty() && !deviceId.isEmpty()) {
        for (const auto &pair : availableMonitoringDevices()) {
            if (pair.second == deviceId) {
                resolvedName = pair.first;
                break;
            }
        }
        if (resolvedName.isEmpty() && outputRouter_) {
            resolvedName = outputRouter_->deviceDisplayName(deviceId);
        }
    }

    savedHeadphoneId_ = deviceId;
    savedHeadphoneName_ = resolvedName;
    lastHeadphoneMonitorDev_.fill(QString());

    const QByteArray nameUtf8 = (resolvedName.isEmpty() ? deviceId : resolvedName).toUtf8();
    const QByteArray idUtf8 = deviceId.toUtf8();
    obs_set_audio_monitoring_device(nameUtf8.constData(), idUtf8.constData());
    obs_inputswitcher::compat::resetAudioMonitoring();

    updateAudioStates();
    saveAudioRoutingPreferences();
    emit busStatesChanged();
}

void AudioBusManager::refreshOutputDevices()
{
    if (outputRouter_) {
        outputRouter_->refreshDevices();
    }
    emit outputDevicesChanged();
    emit asioOutputChanged();
}

int64_t AudioBusManager::encodeAsioRoute(int trackIdx, int channelIdx)
{
    if (trackIdx < 0 || trackIdx > kAsioMonitoringTrackIndex ||
        channelIdx < 0 || channelIdx >= MAX_AUDIO_CHANNELS) {
        return -1;
    }
    return static_cast<int64_t>(channelIdx) + (1LL << (trackIdx + 4));
}

bool AudioBusManager::decodeAsioRoute(int64_t encoded, int &trackIdxOut, int &channelIdxOut)
{
    trackIdxOut = -1;
    channelIdxOut = -1;
    if (encoded < 0) {
        return false;
    }
    for (int j = 0; j <= kAsioMonitoringTrackIndex; ++j) {
        for (int k = 0; k < MAX_AUDIO_CHANNELS; ++k) {
            const int64_t candidate = static_cast<int64_t>(k) + (1LL << (j + 4));
            if (encoded == candidate) {
                trackIdxOut = j;
                channelIdxOut = k;
                return true;
            }
        }
    }
    return false;
}

bool AudioBusManager::isAsioOutputAvailable() const
{
    return hasAsioOutputType();
}

OBSOutputAutoRelease AudioBusManager::findExistingAsioOutput() const
{
    if (!hasAsioOutputType()) {
        return {};
    }
    if (ownedAsioOutput_) {
        return OBSOutputAutoRelease(obs_output_get_ref(ownedAsioOutput_));
    }
    if (obs_output_t *byName = obs_get_output_by_name(kAsioOutputName)) {
        const char *id = obs_output_get_id(byName);
        if (id && std::strcmp(id, kAsioOutputId) == 0) {
            return OBSOutputAutoRelease(byName);
        }
        obs_output_release(byName);
    }

    obs_output_t *found = nullptr;
    obs_enum_outputs(
        [](void *param, obs_output_t *output) -> bool {
            return obs_inputswitcher::safeInvokeRet("AudioBusManager::findExistingAsioOutput::enumCb", true, [&]() {
                if (!output) {
                    return true;
                }
                const char *id = obs_output_get_id(output);
                if (id && std::strcmp(id, kAsioOutputId) == 0) {
                    auto *outPtr = static_cast<obs_output_t **>(param);
                    *outPtr = obs_output_get_ref(output);
                    return false;
                }
                return true;
            });
        },
        &found);
    return OBSOutputAutoRelease(found);
}

OBSOutputAutoRelease AudioBusManager::acquireAsioOutput(bool createIfMissing)
{
    if (OBSOutputAutoRelease existing = findExistingAsioOutput()) {
        return existing;
    }
    if (!createIfMissing || !hasAsioOutputType() ||
        shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return {};
    }

    OBSDataAutoRelease defaults = obs_data_create();
    obs_data_set_string(defaults, "device_name", "");
    for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
        const QByteArray key = asioChannelKey(i).toUtf8();
        obs_data_set_int(defaults, key.constData(), -1);
    }

    ownedAsioOutput_ = obs_output_create(kAsioOutputId, kAsioOutputName, defaults, nullptr);
    if (!ownedAsioOutput_) {
        blog(LOG_WARNING, "[InputSwitcher] Failed to create native asio_output instance");
        return {};
    }
    return OBSOutputAutoRelease(obs_output_get_ref(ownedAsioOutput_));
}

bool AudioBusManager::stopAsioOutputAndWait(obs_output_t *out) const
{
    if (!out) {
        return true;
    }
    if (!obs_output_active(out)) {
        return true;
    }
    obs_output_stop(out);
    for (int i = 0; i < 300; ++i) {
        if (!obs_output_active(out)) {
            return true;
        }
        os_sleep_ms(10);
    }
    return !obs_output_active(out);
}

void AudioBusManager::releaseOwnedAsioOutput()
{
    if (!ownedAsioOutput_) {
        return;
    }
    if (!stopAsioOutputAndWait(ownedAsioOutput_)) {
        blog(LOG_WARNING, "[InputSwitcher] Timed out stopping owned asio_output during shutdown");
    }
    obs_output_release(ownedAsioOutput_);
    ownedAsioOutput_ = nullptr;
}

AudioBusManager::AsioOutputState AudioBusManager::asioOutputState() const
{
    AsioOutputState st;
    st.moduleAvailable = hasAsioOutputType();
    if (audio_t *obsAudio = obs_get_audio()) {
        st.obsTrackChannels = std::clamp<int>(
            static_cast<int>(audio_output_get_channels(obsAudio)), 1, MAX_AUDIO_CHANNELS);
    }
    if (!st.moduleAvailable) {
        return st;
    }

    OBSOutputAutoRelease out = findExistingAsioOutput();
    ObsPropertiesGuard props(out ? obs_output_properties(out) : obs_get_output_properties(kAsioOutputId));
    if (props) {
        if (obs_property_t *devProp = obs_properties_get(props.get(), "device_name")) {
            const size_t count = obs_property_list_item_count(devProp);
            for (size_t i = 0; i < count; ++i) {
                const char *val = obs_property_list_item_string(devProp, i);
                if (!val || !*val) {
                    continue;
                }
                AsioOutputDriverInfo drv;
                const char *display = obs_property_list_item_name(devProp, i);
                drv.name = QString::fromUtf8((display && *display) ? display : val);
                drv.loadable = !obs_property_list_item_disabled(devProp, i);
                st.drivers.push_back(std::move(drv));
            }
        }
    }

    if (out) {
        st.active = obs_output_active(out);
        OBSDataAutoRelease settings = obs_output_get_settings(out);
        if (settings) {
            const char *dev = obs_data_get_string(settings, "device_name");
            st.deviceName = dev ? QString::fromUtf8(dev) : QString();
        }
        if (props) {
            if (obs_property_t *errProp = obs_properties_get(props.get(), "error")) {
                st.driverError = obs_property_visible(errProp);
            }
            for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
                const QByteArray key = asioChannelKey(i).toUtf8();
                obs_property_t *chProp = obs_properties_get(props.get(), key.constData());
                if (!chProp) {
                    continue;
                }
                AsioOutputChannelInfo ch;
                ch.index = i;
                const char *desc = obs_property_description(chProp);
                ch.name = (desc && *desc) ? QString::fromUtf8(desc) : QStringLiteral("Out %1").arg(i + 1);
                ch.encodedRoute = settings ? obs_data_get_int(settings, key.constData()) : -1;
                st.channels.push_back(std::move(ch));
            }
        }
        if (!st.deviceName.isEmpty() && st.channels.empty()) {
            st.driverError = true;
        }
    }

    return st;
}

bool AudioBusManager::setAsioOutputDevice(const QString &deviceName)
{
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return false;
    }
    const QString trimmed = deviceName.trimmed();
    OBSOutputAutoRelease out = acquireAsioOutput(!trimmed.isEmpty());
    if (!out) {
        if (!trimmed.isEmpty()) {
            emit asioOutputChanged();
        }
        return false;
    }

    OBSDataAutoRelease settings = obs_output_get_settings(out);
    if (!settings) {
        settings = obs_data_create();
    }

    const char *rawOld = obs_data_get_string(settings, "device_name");
    const QString oldDevice = rawOld ? QString::fromUtf8(rawOld) : QString();
    const bool deviceChanged = (trimmed != oldDevice);

    if (obs_output_active(out) && (deviceChanged || trimmed.isEmpty())) {
        if (!stopAsioOutputAndWait(out)) {
            blog(LOG_WARNING, "[InputSwitcher] Timed out stopping asio_output to switch device");
            return false;
        }
    }

    const QByteArray devUtf8 = trimmed.toUtf8();
    obs_data_set_string(settings, "device_name", devUtf8.constData());

    std::array<int64_t, kAsioMaxDeviceChannels> routes{};
    routes.fill(-1);
    if (deviceChanged || trimmed.isEmpty()) {
        for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
            const QByteArray key = asioChannelKey(i).toUtf8();
            obs_data_set_int(settings, key.constData(), -1);
        }
    } else {
        for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
            const QByteArray key = asioChannelKey(i).toUtf8();
            routes[static_cast<size_t>(i)] = obs_data_get_int(settings, key.constData());
        }
    }

    obs_output_update(out, settings);

    if (!trimmed.isEmpty()) {
        if (!obs_output_active(out)) {
            if (!obs_output_start(out)) {
                blog(LOG_WARNING, "[InputSwitcher] Failed to start asio_output for driver '%s'",
                     devUtf8.constData());
            }
        }
        refreshAudioCallbackPriority();
        scheduleReprioritizeCallbacks();
    }

    savedAsioManaged_ = true;
    savedAsioDeviceName_ = trimmed;
    savedAsioRoutes_ = routes;
    saveAsioRoutingPreferences(savedAsioDeviceName_, savedAsioRoutes_);

    emit asioOutputChanged();
    emit busStatesChanged();
    return true;
}

bool AudioBusManager::setAsioOutputChannelRoute(int deviceChannelIdx, int64_t encodedRoute)
{
    return setAsioOutputChannelRoutes({{deviceChannelIdx, encodedRoute}});
}

bool AudioBusManager::setAsioOutputChannelRoutes(const std::vector<std::pair<int, int64_t>> &routes)
{
    if (routes.empty() || shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return false;
    }

    OBSOutputAutoRelease out = acquireAsioOutput(false);
    if (!out) {
        return false;
    }

    OBSDataAutoRelease settings = obs_output_get_settings(out);
    if (!settings) {
        return false;
    }

    bool anyApplied = false;
    bool boundaryChanged = false;

    for (const auto &[rawChIdx, requestedRoute] : routes) {
        if (rawChIdx < 0 || rawChIdx >= kAsioMaxDeviceChannels) {
            continue;
        }
        if (!isValidAsioDeviceRoute(requestedRoute)) {
            continue;
        }
        int newTrack = -1;
        int newObsCh = -1;
        if (decodeAsioRoute(requestedRoute, newTrack, newObsCh)) {
            if (newTrack >= 0 && newTrack < kBusCount && !isBusAllowedByLicense(newTrack)) {
                continue;
            }
        }

        const QByteArray key = asioChannelKey(rawChIdx).toUtf8();
        const int64_t oldRoute = obs_data_get_int(settings, key.constData());
        int oldTrack = -1;
        int oldObsCh = -1;
        decodeAsioRoute(oldRoute, oldTrack, oldObsCh);

        if (crossesAsioMonitoringBoundary(oldTrack, newTrack)) {
            boundaryChanged = true;
        }
        anyApplied = true;
    }

    if (!anyApplied) {
        return false;
    }

    const bool wasActive = obs_output_active(out);
    if (wasActive && boundaryChanged) {
        if (!stopAsioOutputAndWait(out)) {
            blog(LOG_WARNING, "[InputSwitcher] Timed out stopping asio_output for monitoring route change");
            return false;
        }
    }

    for (const auto &[rawChIdx, requestedRoute] : routes) {
        if (rawChIdx < 0 || rawChIdx >= kAsioMaxDeviceChannels || !isValidAsioDeviceRoute(requestedRoute)) {
            continue;
        }
        int newTrack = -1;
        int newObsCh = -1;
        if (decodeAsioRoute(requestedRoute, newTrack, newObsCh)) {
            if (newTrack >= 0 && newTrack < kBusCount && !isBusAllowedByLicense(newTrack)) {
                continue;
            }
        }
        const QByteArray key = asioChannelKey(rawChIdx).toUtf8();
        obs_data_set_int(settings, key.constData(), requestedRoute);
    }

    obs_output_update(out, settings);

    const char *rawDev = obs_data_get_string(settings, "device_name");
    const QString curDev = rawDev ? QString::fromUtf8(rawDev) : QString();
    std::array<int64_t, kAsioMaxDeviceChannels> snapshot{};
    snapshot.fill(-1);
    for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
        const QByteArray key = asioChannelKey(i).toUtf8();
        snapshot[static_cast<size_t>(i)] = obs_data_get_int(settings, key.constData());
    }

    if (boundaryChanged && !curDev.isEmpty() && !obs_output_active(out)) {
        obs_output_start(out);
        refreshAudioCallbackPriority();
        scheduleReprioritizeCallbacks();
    }

    savedAsioManaged_ = true;
    savedAsioDeviceName_ = curDev;
    savedAsioRoutes_ = snapshot;
    saveAsioRoutingPreferences(savedAsioDeviceName_, savedAsioRoutes_);

    emit asioOutputChanged();
    return true;
}

bool AudioBusManager::openAsioControlPanel()
{
    OBSOutputAutoRelease out = findExistingAsioOutput();
    if (!out) {
        return false;
    }
    ObsPropertiesGuard props(obs_output_properties(out));
    if (!props) {
        return false;
    }
    obs_property_t *ctrlProp = obs_properties_get(props.get(), "ctrl");
    if (!ctrlProp) {
        return false;
    }
    return obs_property_button_clicked(ctrlProp, out.Get());
}

bool AudioBusManager::resetAsioOutputDevice()
{
    OBSOutputAutoRelease out = findExistingAsioOutput();
    if (!out) {
        return false;
    }
    ObsPropertiesGuard props(obs_output_properties(out));
    if (!props) {
        return false;
    }
    obs_property_t *resetProp = obs_properties_get(props.get(), "reset_button");
    if (!resetProp) {
        return false;
    }
    const bool ok = obs_property_button_clicked(resetProp, out.Get());
    if (obs_output_active(out)) {
        refreshAudioCallbackPriority();
        scheduleReprioritizeCallbacks();
    }
    emit asioOutputChanged();
    emit busStatesChanged();
    return ok;
}

void AudioBusManager::loadAsioRoutingPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    savedAsioManaged_ = settings.value(QStringLiteral("audioRouting/asio/managed"), false).toBool();
    savedAsioDeviceName_ = settings.value(QStringLiteral("audioRouting/asio/deviceName")).toString();
    savedAsioRoutes_.fill(-1);
    const QStringList rawList = settings.value(QStringLiteral("audioRouting/asio/channels")).toStringList();
    for (int i = 0; i < kAsioMaxDeviceChannels && i < rawList.size(); ++i) {
        bool ok = false;
        const int64_t val = rawList[i].toLongLong(&ok);
        if (ok && isValidAsioDeviceRoute(val)) {
            savedAsioRoutes_[static_cast<size_t>(i)] = val;
        }
    }
}

void AudioBusManager::saveAsioRoutingPreferences(
    const QString &deviceName,
    const std::array<int64_t, kAsioMaxDeviceChannels> &routes) const
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QStringLiteral("audioRouting/asio/managed"), true);
    if (deviceName.isEmpty()) {
        settings.remove(QStringLiteral("audioRouting/asio/deviceName"));
        settings.remove(QStringLiteral("audioRouting/asio/channels"));
    } else {
        settings.setValue(QStringLiteral("audioRouting/asio/deviceName"), deviceName);
        QStringList encodedList;
        encodedList.reserve(kAsioMaxDeviceChannels);
        for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
            encodedList.push_back(QString::number(routes[static_cast<size_t>(i)]));
        }
        settings.setValue(QStringLiteral("audioRouting/asio/channels"), encodedList);
    }
    settings.sync();
}

void AudioBusManager::restoreSavedAsioOutput()
{
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire) ||
        !hasAsioOutputType()) {
        return;
    }

    if (savedAsioManaged_) {
        OBSOutputAutoRelease out = acquireAsioOutput(!savedAsioDeviceName_.isEmpty());
        if (out) {
            OBSDataAutoRelease settings = obs_output_get_settings(out);
            if (!settings) {
                settings = obs_data_create();
            }
            const char *rawCur = obs_data_get_string(settings, "device_name");
            const QString curDevice = rawCur ? QString::fromUtf8(rawCur) : QString();
            if (curDevice != savedAsioDeviceName_ && obs_output_active(out)) {
                if (!stopAsioOutputAndWait(out)) {
                    blog(LOG_WARNING, "[InputSwitcher] Timed out stopping asio_output during restore");
                    return;
                }
            }
            const QByteArray devUtf8 = savedAsioDeviceName_.toUtf8();
            obs_data_set_string(settings, "device_name", devUtf8.constData());
            for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
                int64_t route = savedAsioRoutes_[static_cast<size_t>(i)];
                int trackIdx = -1;
                int chIdx = -1;
                if (decodeAsioRoute(route, trackIdx, chIdx) &&
                    trackIdx >= 0 && trackIdx < kBusCount && !isBusAllowedByLicense(trackIdx)) {
                    route = -1;
                }
                const QByteArray key = asioChannelKey(i).toUtf8();
                obs_data_set_int(settings, key.constData(), route);
            }
            obs_output_update(out, settings);
            if (!savedAsioDeviceName_.isEmpty() && !obs_output_active(out)) {
                obs_output_start(out);
            }
            if (obs_output_active(out)) {
                refreshAudioCallbackPriority();
            }
        }
    } else {
        enforceAsioLicenseGating();
        if (OBSOutputAutoRelease existing = findExistingAsioOutput()) {
            if (obs_output_active(existing)) {
                refreshAudioCallbackPriority();
            }
        }
    }

    emit asioOutputChanged();
    emit busStatesChanged();
}

void AudioBusManager::enforceAsioLicenseGating()
{
    if (shutDown_.load(std::memory_order_acquire) || exiting_.load(std::memory_order_acquire)) {
        return;
    }
    OBSOutputAutoRelease out = findExistingAsioOutput();
    if (!out) {
        return;
    }
    OBSDataAutoRelease settings = obs_output_get_settings(out);
    if (!settings) {
        return;
    }
    bool changed = false;
    for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
        const QByteArray key = asioChannelKey(i).toUtf8();
        const int64_t route = obs_data_get_int(settings, key.constData());
        int trackIdx = -1;
        int chIdx = -1;
        if (decodeAsioRoute(route, trackIdx, chIdx) &&
            trackIdx >= 0 && trackIdx < kBusCount && !isBusAllowedByLicense(trackIdx)) {
            obs_data_set_int(settings, key.constData(), -1);
            changed = true;
        }
    }
    if (changed) {
        obs_output_update(out, settings);
        if (savedAsioManaged_) {
            for (int i = 0; i < kAsioMaxDeviceChannels; ++i) {
                const QByteArray key = asioChannelKey(i).toUtf8();
                savedAsioRoutes_[static_cast<size_t>(i)] = obs_data_get_int(settings, key.constData());
            }
            saveAsioRoutingPreferences(savedAsioDeviceName_, savedAsioRoutes_);
        }
        emit asioOutputChanged();
    }
}

void AudioBusManager::setVideoOutputAudioMirror(int auxSlotIdx, int busIdx, const QString &deviceId)
{
    if (outputRouter_) {
        outputRouter_->setAuxVideoAudioTarget(auxSlotIdx, busIdx, deviceId);
    }
}

void AudioBusManager::clearVideoOutputAudioMirror(int auxSlotIdx)
{
    if (outputRouter_) {
        outputRouter_->clearAuxVideoAudioTarget(auxSlotIdx);
    }
}

void AudioBusManager::syncRouterStates()
{
    if (!outputRouter_) {
        return;
    }
    bool changed = false;
    for (int i = 0; i < kBusCount; ++i) {
        auto &bs = busStates_[static_cast<size_t>(i)];
        const bool active = outputRouter_->isBusActive(i);
        if (bs.outputActive != active) {
            bs.outputActive = active;
            changed = true;
        }
    }
    if (changed) {
        emit busStatesChanged();
    }
}

void AudioBusManager::loadAudioRoutingPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));

    for (int i = 0; i < kBusCount; ++i) {
        busStates_[static_cast<size_t>(i)].outputDeviceId =
            settings.value(QStringLiteral("audioRouting/bus%1Device").arg(i)).toString();
    }

    savedHeadphoneId_ = settings.value(QStringLiteral("audioRouting/headphoneId")).toString();
    savedHeadphoneName_ = settings.value(QStringLiteral("audioRouting/headphoneName")).toString();
    loadAsioRoutingPreferences();
}

void AudioBusManager::saveAudioRoutingPreferences() const
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    for (int i = 0; i < kBusCount; ++i) {
        const QString key = QStringLiteral("audioRouting/bus%1Device").arg(i);
        const QString dev = busStates_[static_cast<size_t>(i)].outputDeviceId;
        if (dev.isEmpty()) {
            settings.remove(key);
        } else {
            settings.setValue(key, dev);
        }
    }

    if (savedHeadphoneId_.isEmpty()) {
        settings.remove(QStringLiteral("audioRouting/headphoneId"));
        settings.remove(QStringLiteral("audioRouting/headphoneName"));
    } else {
        settings.setValue(QStringLiteral("audioRouting/headphoneId"), savedHeadphoneId_);
        settings.setValue(QStringLiteral("audioRouting/headphoneName"), savedHeadphoneName_);
    }

    settings.remove(QStringLiteral("audioRouting/virtualSinks"));
    settings.sync();
}

void AudioBusManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("AudioBusManager::onFrontendEvent", [&]() {
        auto *self = static_cast<AudioBusManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_FINISHED_LOADING: {
            self->scheduleRefreshChannels();
            QPointer<AudioBusManager> guard(self);
            QTimer::singleShot(250, self, [guard]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire) &&
                    !guard->exiting_.load(std::memory_order_acquire)) {
                    guard->restoreSavedAsioOutput();
                }
            });
            break;
        }
        case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED:
            self->scheduleRefreshChannels();
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED: {
            QPointer<AudioBusManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    guard->lastHeadphoneMonitorDev_.fill(QString());
                    if (!guard->loadedFromObsDataThisCollection_) {
                        guard->loadCollectionStateFromSettings();
                    }
                    guard->refreshChannels();
                    emit guard->busStatesChanged();
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_TRANSITION_STOPPED:
        case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
            self->scheduleUpdateAudioStates();
            break;

        case OBS_FRONTEND_EVENT_STREAMING_STARTING:
        case OBS_FRONTEND_EVENT_RECORDING_STARTING:
        case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING:
        case OBS_FRONTEND_EVENT_STREAMING_STARTED:
        case OBS_FRONTEND_EVENT_RECORDING_STARTED:
        case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED:
        case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED:
            self->scheduleReprioritizeCallbacks();
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP: {
            auto doCleanup = [](AudioBusManager *mgr) {
                if (!mgr || mgr->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                mgr->flushPendingCollectionSave();
                mgr->clearChannelPflBindings();
                mgr->releaseAllPflHolds();
                mgr->destroyOffAirRouterSource();
                mgr->clearChannelMeters();
                mgr->sceneItemSignals_.clear();
                mgr->channels_.clear();
                mgr->savedAfvById_.clear();
                mgr->savedMonitorById_.clear();
                mgr->savedCollapsedById_.clear();
                mgr->savedDesiredMaskById_.clear();
                mgr->baseChannelVolumeById_.clear();
                mgr->loadedFromObsDataThisCollection_ = false;
                mgr->soloActive_ = false;
                emit mgr->soloStateChanged(false);
                emit mgr->channelsChanged();
            };
            if (QThread::currentThread() == self->thread()) {
                doCleanup(self);
            } else {
                QPointer<AudioBusManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard, doCleanup]() { doCleanup(guard.data()); },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_EXIT: {
            auto doExit = [](AudioBusManager *mgr) {
                if (!mgr) {
                    return;
                }
                mgr->flushPendingCollectionSave();
                mgr->exiting_.store(true, std::memory_order_release);
                mgr->clearChannelPflBindings();
                mgr->destroyOffAirRouterSource();
                mgr->releaseOwnedAsioOutput();
            };
            if (QThread::currentThread() == self->thread()) {
                doExit(self);
            } else {
                QPointer<AudioBusManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard, doExit]() { doExit(guard.data()); },
                    Qt::QueuedConnection);
            }
            break;
        }

        default:
            break;
        }
    });
}

void AudioBusManager::onGlobalSourceSignal(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("AudioBusManager::onGlobalSourceSignal", [&]() {
        auto *self = static_cast<AudioBusManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) || !cd) {
            return;
        }

        auto *src = static_cast<obs_source_t *>(calldata_ptr(cd, "source"));
        if (!src) {
            return;
        }
        if (const char *srcId = obs_source_get_id(src)) {
            if (std::strcmp(srcId, kBusFxHostSourceId) == 0 ||
                std::strcmp(srcId, kOffAirRouterSourceId) == 0) {
                return;
            }
        }

        const uint32_t flags = obs_source_get_output_flags(src);
        if ((flags & OBS_SOURCE_AUDIO) != 0 || obs_source_is_scene(src)) {
            self->scheduleRefreshChannels();
        }
    });
}

void AudioBusManager::buildSaveRootObsData(obs_data_t *root) const
{
    if (!root) {
        return;
    }

    OBSDataAutoRelease afvObj = obs_data_create();
    for (auto it = savedAfvById_.cbegin(); it != savedAfvById_.cend(); ++it) {
        if (it.value()) {
            obs_data_set_bool(afvObj, it.key().toUtf8().constData(), true);
        }
    }
    obs_data_set_obj(root, kAfvKey, afvObj);

    OBSDataAutoRelease monObj = obs_data_create();
    for (auto it = savedMonitorById_.cbegin(); it != savedMonitorById_.cend(); ++it) {
        if (it.value()) {
            obs_data_set_bool(monObj, it.key().toUtf8().constData(), true);
        }
    }
    obs_data_set_obj(root, kMonitorKey, monObj);

    OBSDataAutoRelease collapsedObj = obs_data_create();
    for (auto it = savedCollapsedById_.cbegin(); it != savedCollapsedById_.cend(); ++it) {
        if (it.value()) {
            obs_data_set_bool(collapsedObj, it.key().toUtf8().constData(), true);
        }
    }
    obs_data_set_obj(root, kCollapsedKey, collapsedObj);

    OBSDataAutoRelease mixersObj = obs_data_create();
    for (auto it = savedDesiredMaskById_.cbegin(); it != savedDesiredMaskById_.cend(); ++it) {
        obs_data_set_int(mixersObj, it.key().toUtf8().constData(), it.value());
    }
    obs_data_set_obj(root, kMixersKey, mixersObj);

    uint32_t routeMask = 0;
    uint32_t busCollapsedMask = 0;
    for (int i = 0; i < kBusCount; ++i) {
        if (i > 0 && busStates_[static_cast<size_t>(i)].routeToMaster) {
            routeMask |= (1u << i);
        }
        if (busStates_[static_cast<size_t>(i)].collapsed) {
            busCollapsedMask |= (1u << i);
        }
    }
    obs_data_set_int(root, kBusMutedKey, mutedBusBitmask());
    obs_data_set_int(root, kBusCollapsedKey, busCollapsedMask);
    obs_data_set_int(root, kBusRouteToMKey, routeMask);

    OBSDataAutoRelease fadersObj = obs_data_create();
    for (int i = 0; i < kBusCount; ++i) {
        const QByteArray key = QStringLiteral("bus_%1").arg(i).toUtf8();
        obs_data_set_double(fadersObj, key.constData(),
                            busStates_[static_cast<size_t>(i)].faderDeflection);
    }
    obs_data_set_obj(root, kBusFadersKey, fadersObj);

    if (!channelOrder_.isEmpty()) {
        OBSDataArrayAutoRelease orderArr = obs_data_array_create();
        const qsizetype limit = std::min<qsizetype>(channelOrder_.size(), obs_inputswitcher::kMaxCollectionItems);
        for (qsizetype i = 0; i < limit; ++i) {
            OBSDataAutoRelease item = obs_data_create();
            obs_data_set_string(item, "id", channelOrder_[i].toUtf8().constData());
            obs_data_array_push_back(orderArr, item);
        }
        obs_data_set_array(root, kChannelOrderKey, orderArr);
    }

    OBSDataAutoRelease busFiltersObj = obs_data_create();
    bool hasAnyBusFilters = false;
    for (int i = 0; i < kBusCount; ++i) {
        obs_source_t *host = busFxHosts_[static_cast<size_t>(i)];
        if (!host) {
            continue;
        }
        OBSDataArrayAutoRelease filterArr = obs_source_backup_filters(host);
        if (filterArr && obs_data_array_count(filterArr) > 0) {
            const QByteArray key = QStringLiteral("bus_%1").arg(i).toUtf8();
            obs_data_set_array(busFiltersObj, key.constData(), filterArr);
            hasAnyBusFilters = true;
        }
    }
    if (hasAnyBusFilters) {
        obs_data_set_obj(root, kBusFiltersKey, busFiltersObj);
    }
}

void AudioBusManager::applyLoadedRootData(obs_data_t *root)
{
    QHash<QString, bool> loadedAfv;
    QHash<QString, bool> loadedMonitor;
    QHash<QString, bool> loadedCollapsed;
    QHash<QString, uint32_t> loadedMixers;
    QStringList loadedChannelOrder;
    std::array<AudioBusState, kBusCount> loadedBusStates{};

    if (root) {
        const size_t maxEntries = static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems);

        OBSDataAutoRelease afvObj = obs_data_get_obj(root, kAfvKey);
        if (afvObj) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(afvObj)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                if (key) {
                    loadedAfv.insert(QString::fromUtf8(key), obs_data_item_get_bool(item.get()));
                    ++n;
                }
            }
        }

        OBSDataAutoRelease monObj = obs_data_get_obj(root, kMonitorKey);
        if (monObj) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(monObj)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                if (key) {
                    loadedMonitor.insert(QString::fromUtf8(key), obs_data_item_get_bool(item.get()));
                    ++n;
                }
            }
        }

        OBSDataAutoRelease collapsedObj = obs_data_get_obj(root, kCollapsedKey);
        if (collapsedObj) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(collapsedObj)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                if (key) {
                    loadedCollapsed.insert(QString::fromUtf8(key), obs_data_item_get_bool(item.get()));
                    ++n;
                }
            }
        }

        OBSDataAutoRelease mixersObj = obs_data_get_obj(root, kMixersKey);
        if (mixersObj) {
            size_t n = 0;
            for (obs_inputswitcher::ObsDataItemGuard item(obs_data_first(mixersObj)); item && n < maxEntries; item.next()) {
                const char *key = obs_data_item_get_name(item.get());
                if (key) {
                    loadedMixers.insert(
                        QString::fromUtf8(key),
                        static_cast<uint32_t>(obs_data_item_get_int(item.get())) & kManagedBusBitsMask);
                    ++n;
                }
            }
        }

        const uint32_t mutedMask = static_cast<uint32_t>(obs_data_get_int(root, kBusMutedKey));
        const uint32_t busCollapsedMask = static_cast<uint32_t>(obs_data_get_int(root, kBusCollapsedKey));
        const uint32_t routeMask = static_cast<uint32_t>(obs_data_get_int(root, kBusRouteToMKey));
        OBSDataAutoRelease fadersObj = obs_data_get_obj(root, kBusFadersKey);

        OBSDataArrayAutoRelease orderArr = obs_data_get_array(root, kChannelOrderKey);
        if (orderArr) {
            const size_t count = std::min(obs_data_array_count(orderArr), maxEntries);
            for (size_t i = 0; i < count; ++i) {
                OBSDataAutoRelease item = obs_data_array_item(orderArr, i);
                if (!item) {
                    continue;
                }
                const char *id = obs_data_get_string(item, "id");
                if (id && *id) {
                    const QString qid = QString::fromUtf8(id);
                    if (!loadedChannelOrder.contains(qid)) {
                        loadedChannelOrder.push_back(qid);
                    }
                }
            }
        }

        OBSDataAutoRelease busFiltersObj = obs_data_get_obj(root, kBusFiltersKey);
        for (int i = 0; i < kBusCount; ++i) {
            clearBusFxFilters(i);
            obs_source_t *host = busFxHosts_[static_cast<size_t>(i)];
            if (host && busFiltersObj) {
                const QByteArray key = QStringLiteral("bus_%1").arg(i).toUtf8();
                OBSDataArrayAutoRelease filterArr = obs_data_get_array(busFiltersObj, key.constData());
                if (filterArr && obs_data_array_count(filterArr) > 0) {
                    obs_source_restore_filters(host, filterArr);
                }
            }
        }
        refreshBusFxFilterStates(false);

        for (int i = 0; i < kBusCount; ++i) {
            loadedBusStates[static_cast<size_t>(i)].muted = (mutedMask & (1u << i)) != 0;
            loadedBusStates[static_cast<size_t>(i)].collapsed = (busCollapsedMask & (1u << i)) != 0;
            loadedBusStates[static_cast<size_t>(i)].routeToMaster = (i > 0) && ((routeMask & (1u << i)) != 0);
            float def = 1.0f;
            if (fadersObj) {
                const QByteArray key = QStringLiteral("bus_%1").arg(i).toUtf8();
                if (obs_data_has_user_value(fadersObj, key.constData())) {
                    const float rawDef = static_cast<float>(obs_data_get_double(fadersObj, key.constData()));
                    def = obs_inputswitcher::safeFiniteClamp(rawDef, 0.0f, 1.0f, 1.0f);
                }
            }
            loadedBusStates[static_cast<size_t>(i)].faderDeflection = def;
        }
    }

    savedAfvById_ = loadedAfv;
    savedMonitorById_ = loadedMonitor;
    savedCollapsedById_ = loadedCollapsed;
    savedDesiredMaskById_ = loadedMixers;
    channelOrder_ = loadedChannelOrder;
    for (int i = 0; i < kBusCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        const QString preservedDevice = busStates_[idx].outputDeviceId;
        const bool preservedActive = busStates_[idx].outputActive;
        const int preservedFilterCount = busStates_[idx].filterCount;
        const int preservedActiveFilterCount = busStates_[idx].activeFilterCount;
        busStates_[idx] = loadedBusStates[idx];
        busStates_[idx].outputDeviceId = preservedDevice;
        busStates_[idx].outputActive = preservedActive;
        busStates_[idx].filterCount = preservedFilterCount;
        busStates_[idx].activeFilterCount = preservedActiveFilterCount;
        if (outputRouter_) {
            outputRouter_->setBusMuted(i, busStates_[idx].muted);
        }
    }
    syncBusLinearGains();
}

void AudioBusManager::saveCollectionStateToSettings() const
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    OBSDataAutoRelease root = obs_data_create();
    buildSaveRootObsData(root.Get());
    const char *rawJson = obs_data_get_json(root.Get());
    if (!rawJson) {
        return;
    }

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString key = QStringLiteral("audioCollectionStateV2/%1").arg(currentObsCollectionKey());
    settings.setValue(key, QByteArray(rawJson));
}

bool AudioBusManager::loadCollectionStateFromSettings()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString keyV2 = QStringLiteral("audioCollectionStateV2/%1").arg(currentObsCollectionKey());
    QByteArray rawJson = settings.value(keyV2).toByteArray();
    if (rawJson.isEmpty()) {
        const QString legacyKey = QStringLiteral("audioCollectionState/%1").arg(legacyObsCollectionKeyHex());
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
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid saved audio collection JSON: %s",
                 parseErr.toUtf8().constData());
        }
        return false;
    }

    applyLoadedRootData(root.Get());
    loadedFromObsDataThisCollection_ = false;
    return true;
}

void AudioBusManager::onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("AudioBusManager::onEarlySaveCallback", [&]() {
        (void)privateData;
        if (!saveData) {
            return;
        }

        if (saving) {
            if (s_activeAudioBusManager && !s_activeAudioBusManager->shutDown_.load(std::memory_order_acquire)) {
                s_activeAudioBusManager->savePending_ = false;
                if (s_activeAudioBusManager->saveDebounceTimer_ &&
                    QThread::currentThread() == s_activeAudioBusManager->thread()) {
                    s_activeAudioBusManager->saveDebounceTimer_->stop();
                }
                OBSDataAutoRelease root = obs_data_create();
                s_activeAudioBusManager->buildSaveRootObsData(root.Get());
                obs_data_set_obj(saveData, kSaveRootKey, root.Get());
                s_activeAudioBusManager->saveCollectionStateToSettings();
            }
            return;
        }

        OBSDataAutoRelease root = obs_data_get_obj(saveData, kSaveRootKey);
        const char *rawJson = root ? obs_data_get_json(root.Get()) : nullptr;
        const QByteArray jsonCopy = rawJson ? QByteArray(rawJson) : QByteArray();

        if (!s_activeAudioBusManager || s_activeAudioBusManager->shutDown_.load(std::memory_order_acquire)) {
            s_pendingAudioLoadedJson = jsonCopy;
            return;
        }

        auto applyNow = [](AudioBusManager *mgr, const QByteArray &json) {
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
                    blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid collection audio JSON: %s",
                         parseErr.toUtf8().constData());
                }
            }
            if (mgr->savedDesiredMaskById_.isEmpty()) {
                mgr->loadCollectionStateFromSettings();
            }
            mgr->refreshChannels();
            emit mgr->busStatesChanged();
        };

        if (QThread::currentThread() == s_activeAudioBusManager->thread()) {
            applyNow(s_activeAudioBusManager, jsonCopy);
        } else {
            QPointer<AudioBusManager> guard(s_activeAudioBusManager);
            QMetaObject::invokeMethod(
                s_activeAudioBusManager,
                [guard, jsonCopy, applyNow]() { applyNow(guard.data(), jsonCopy); },
                Qt::QueuedConnection);
        }
    });
}
