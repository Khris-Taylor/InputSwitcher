#include "core/MultistreamManager.hpp"
#include "core/AudioBusManager.hpp"
#include "core/I18n.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"
#include "core/VerticalProgramManager.hpp"

#include <obs-service.h>
#include <util/base.h>
#include <util/platform.h>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QSettings>
#include <QThread>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <cmath>

namespace i18n = obs_inputswitcher::i18n;

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";

bool checkMultistreamEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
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
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kSettingsKey = "multistream/configJsonV1";
constexpr size_t kMaxConfigJsonBytes = 262144; // 256 KiB
constexpr int kMaxEncoderSettingsBytes = 32768; // 32 KiB

QString busLetter(int idx)
{
    switch (idx) {
    case 0: return QStringLiteral("M");
    case 1: return QStringLiteral("A");
    case 2: return QStringLiteral("B");
    case 3: return QStringLiteral("C");
    case 4: return QStringLiteral("D");
    case 5: return QStringLiteral("E");
    default: return QStringLiteral("M");
    }
}

QString resolveAacEncoderId()
{
    if (obs_get_encoder_type("ffmpeg_aac") == OBS_ENCODER_AUDIO) {
        return QStringLiteral("ffmpeg_aac");
    }
    size_t idx = 0;
    const char *rawId = nullptr;
    while (obs_enum_encoder_types(idx++, &rawId)) {
        if (!rawId || obs_get_encoder_type(rawId) != OBS_ENCODER_AUDIO) {
            continue;
        }
        const char *codec = obs_get_encoder_codec(rawId);
        if (codec && QString::fromUtf8(codec).toLower() == QLatin1String("aac")) {
            return QString::fromUtf8(rawId);
        }
    }
    return {};
}

obs_encoder_t *createConfiguredVideoEncoder(const QString &vEncId,
                                             const QString &encoderName,
                                             video_t *videoOutput,
                                             int videoBitrateKbps,
                                             int keyintSec,
                                             int scaleWidth,
                                             int scaleHeight,
                                             const QString &customSettingsJson)
{
    if (!videoOutput) {
        return nullptr;
    }
    const QByteArray idUtf8 = vEncId.toUtf8();
    OBSDataAutoRelease vSettings = obs_encoder_defaults(idUtf8.constData());
    if (!vSettings) {
        vSettings = obs_data_create();
    }
    obs_data_set_string(vSettings, "rate_control", "CBR");
    obs_data_set_int(vSettings, "bitrate", std::clamp(videoBitrateKbps, 500, 50000));
    obs_data_set_int(vSettings, "keyint_sec", std::clamp(keyintSec, 1, 10));
    if (vEncId == QLatin1String("obs_x264")) {
        obs_data_set_string(vSettings, "preset", "veryfast");
        obs_data_set_string(vSettings, "tune", "zerolatency");
    }
    const QByteArray customUtf8 = customSettingsJson.trimmed().toUtf8();
    if (!customUtf8.isEmpty() && customUtf8.size() <= kMaxEncoderSettingsBytes) {
        OBSDataAutoRelease overlay = obs_data_create_from_json(customUtf8.constData());
        if (overlay) {
            obs_data_apply(vSettings, overlay);
        }
    }

    const QByteArray nameUtf8 = encoderName.toUtf8();
    obs_encoder_t *vEnc = obs_video_encoder_create(idUtf8.constData(), nameUtf8.constData(), vSettings, nullptr);
    if (!vEnc) {
        return nullptr;
    }
    obs_encoder_set_video(vEnc, videoOutput);
    if (scaleWidth > 0 && scaleHeight > 0) {
        obs_encoder_set_scaled_size(
            vEnc,
            static_cast<uint32_t>(std::clamp(scaleWidth, 160, 7680)),
            static_cast<uint32_t>(std::clamp(scaleHeight, 90, 4320)));
    }
    return vEnc;
}

obs_encoder_t *createConfiguredAudioEncoder(const QString &aEncId,
                                            const QString &encoderName,
                                            int audioBitrateKbps,
                                            size_t busIdx)
{
    if (aEncId.isEmpty()) {
        return nullptr;
    }
    const QByteArray idUtf8 = aEncId.toUtf8();
    OBSDataAutoRelease aSettings = obs_encoder_defaults(idUtf8.constData());
    if (!aSettings) {
        aSettings = obs_data_create();
    }
    obs_data_set_int(aSettings, "bitrate", std::clamp(audioBitrateKbps, 64, 320));
    const QByteArray nameUtf8 = encoderName.toUtf8();
    obs_encoder_t *aEnc = obs_audio_encoder_create(
        idUtf8.constData(), nameUtf8.constData(), aSettings, busIdx, nullptr);
    if (!aEnc) {
        return nullptr;
    }
    obs_encoder_set_audio(aEnc, obs_get_audio());
    return aEnc;
}

QStringList candidateVideoEncoderList(const QString &preferredId)
{
    QStringList candidates;
    const auto opts = MultistreamManager::availableRtmpVideoEncoders();
    if (!preferredId.isEmpty() && preferredId != QLatin1String("auto")) {
        for (const auto &opt : opts) {
            if (opt.id == preferredId) {
                candidates << opt.id;
                break;
            }
        }
    }
    for (const auto &opt : opts) {
        if (!candidates.contains(opt.id)) {
            candidates << opt.id;
        }
    }
    if (candidates.isEmpty()) {
        candidates << QStringLiteral("obs_x264");
    }
    return candidates;
}

} // namespace

struct MultistreamManager::PendingStreamTeardown {
    QPointer<MultistreamManager> owner;
    obs_output_t *output = nullptr;
    obs_encoder_t *videoEncoder = nullptr;
    obs_encoder_t *audioEncoder = nullptr;
    obs_service_t *service = nullptr;
    OBSSignal stopSignal;
    bool usesHorizontalPool = false;
    bool usesVerticalPool = false;
    bool holdsVerticalConsumer = false;
    MultistreamVideoOrientation activeOrientation = MultistreamVideoOrientation::Horizontal;
    std::atomic<bool> stopFired{false};
    std::atomic<bool> finalized{false};

    void destroyHandles()
    {
        stopSignal.Disconnect();
        if (output) {
            obs_output_release(output);
            output = nullptr;
        }
        if (videoEncoder) {
            obs_encoder_release(videoEncoder);
            videoEncoder = nullptr;
        }
        if (audioEncoder) {
            obs_encoder_release(audioEncoder);
            audioEncoder = nullptr;
        }
        if (service) {
            obs_service_release(service);
            service = nullptr;
        }
    }
};

MultistreamManager::MultistreamManager(QObject *parent)
    : QObject(parent)
{
    verticalPoolConfig_.videoBitrateKbps = 4500;
    verticalPoolConfig_.keyintSec = 2;
    verticalPoolConfig_.audioBus = 0;
    verticalPoolConfig_.audioBitrateKbps = 192;
    statsTimer_ = new QTimer(this);
    statsTimer_->setInterval(1000);
    connect(statsTimer_, &QTimer::timeout, this, &MultistreamManager::pollLiveStats);
    loadPreferences();
}

MultistreamManager::~MultistreamManager()
{
    shutdown();
}

void MultistreamManager::setVerticalProgramManager(VerticalProgramManager *manager)
{
    verticalProgramManager_ = manager;
}

void MultistreamManager::setAudioBusManager(AudioBusManager *manager)
{
    audioBusManager_ = manager;
}

void MultistreamManager::initialize()
{
    if (initialized_) {
        return;
    }
    shutDown_.store(false, std::memory_order_release);
    initialized_ = true;
    obs_frontend_add_event_callback(&MultistreamManager::onFrontendEvent, this);
    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this,
                &MultistreamManager::onLicenseStateChanged, Qt::UniqueConnection);
    }
    if (obs_frontend_streaming_active()) {
        mainElapsed_.start();
        syncStatsTimer();
    }
}

void MultistreamManager::shutdown()
{
    if (shutDown_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (statsTimer_) {
        statsTimer_->stop();
    }
    if (initialized_) {
        obs_frontend_remove_event_callback(&MultistreamManager::onFrontendEvent, this);
        initialized_ = false;
    }
    for (int i = 0; i < static_cast<int>(runtimes_.size()); ++i) {
        stopTargetInternal(i, false, false, true);
    }
    flushAllPendingTeardowns();
    maybeReleaseSharedPoolEncoders();
    maybeReleaseVerticalPoolEncoders();
}

std::vector<MultistreamPreset> MultistreamManager::availablePresets()
{
    return {
        {QStringLiteral("youtube"), i18n::tr("Multistream.PresetYouTube"), QStringLiteral("rtmp://a.rtmp.youtube.com/live2")},
        {QStringLiteral("twitch"), i18n::tr("Multistream.PresetTwitch"), QStringLiteral("rtmp://live.twitch.tv/app")},
        {QStringLiteral("facebook"), i18n::tr("Multistream.PresetFacebook"), QStringLiteral("rtmps://live-api-s.facebook.com:443/rtmp/")},
        {QStringLiteral("instagram"), i18n::tr("Multistream.PresetInstagram"), QStringLiteral("rtmps://live-upload.instagram.com:443/rtmp/")},
        {QStringLiteral("kick"), i18n::tr("Multistream.PresetKick"), QStringLiteral("rtmps://fa723fc1b171.global-contribute.live-video.net/app/")},
        {QStringLiteral("custom_rtmp"), i18n::tr("Multistream.PresetCustomRtmp"), QString()},
    };
}

std::vector<MultistreamEncoderOption> MultistreamManager::availableRtmpVideoEncoders()
{
    QStringList allowedCodecs;
    if (const char *rawSupported = obs_get_output_supported_video_codecs("rtmp_output")) {
        const QStringList parsed = QString::fromUtf8(rawSupported)
                                       .toLower()
                                       .split(QLatin1Char(';'), Qt::SkipEmptyParts);
        for (const QString &c : parsed) {
            const QString trimmed = c.trimmed();
            if (!trimmed.isEmpty() && !allowedCodecs.contains(trimmed)) {
                allowedCodecs << trimmed;
            }
        }
    }
    if (allowedCodecs.isEmpty()) {
        allowedCodecs << QStringLiteral("h264") << QStringLiteral("hevc");
    }

    struct RankedEncoder {
        MultistreamEncoderOption opt;
        QString codec;
    };
    std::vector<RankedEncoder> collected;

    size_t idx = 0;
    const char *rawId = nullptr;
    while (obs_enum_encoder_types(idx++, &rawId)) {
        if (!rawId || !*rawId || obs_get_encoder_type(rawId) != OBS_ENCODER_VIDEO) {
            continue;
        }
        const uint32_t caps = obs_get_encoder_caps(rawId);
        if ((caps & (OBS_ENCODER_CAP_DEPRECATED | OBS_ENCODER_CAP_INTERNAL)) != 0) {
            continue;
        }
        const char *rawCodec = obs_get_encoder_codec(rawId);
        const QString codec = rawCodec ? QString::fromUtf8(rawCodec).toLower().trimmed() : QString();
        if (!allowedCodecs.contains(codec)) {
            continue;
        }
        const QString id = QString::fromUtf8(rawId);
        const char *disp = obs_encoder_get_display_name(rawId);
        MultistreamEncoderOption opt;
        opt.id = id;
        opt.displayName = (disp && *disp) ? QString::fromUtf8(disp) : id;
        opt.isHardware = id.contains(QStringLiteral("nvenc"), Qt::CaseInsensitive) ||
                         id.contains(QStringLiteral("qsv"), Qt::CaseInsensitive) ||
                         id.contains(QStringLiteral("amf"), Qt::CaseInsensitive) ||
                         id.contains(QStringLiteral("vaapi"), Qt::CaseInsensitive) ||
                         id.contains(QStringLiteral("videotoolbox"), Qt::CaseInsensitive);
        collected.push_back(RankedEncoder{std::move(opt), codec});
    }

    auto rankOf = [](const RankedEncoder &e) -> int {
        const QString id = e.opt.id.toLower();
        if (e.codec == QLatin1String("h264")) {
            if (id.contains(QStringLiteral("nvenc"))) return 0;
            if (id.contains(QStringLiteral("qsv"))) return 1;
            if (id.contains(QStringLiteral("amf"))) return 2;
            if (id.contains(QStringLiteral("vaapi"))) return 3;
            if (e.opt.isHardware) return 4;
            if (id == QLatin1String("obs_x264")) return 5;
            return 6;
        }
        if (e.codec == QLatin1String("hevc")) {
            if (id.contains(QStringLiteral("nvenc"))) return 7;
            if (id.contains(QStringLiteral("qsv"))) return 8;
            if (id.contains(QStringLiteral("amf"))) return 9;
            if (id.contains(QStringLiteral("vaapi"))) return 10;
            return e.opt.isHardware ? 11 : 12;
        }
        return e.opt.isHardware ? 13 : 14;
    };
    std::sort(collected.begin(), collected.end(), [&](const RankedEncoder &a, const RankedEncoder &b) {
        const int ra = rankOf(a);
        const int rb = rankOf(b);
        return (ra != rb) ? (ra < rb) : (a.opt.displayName < b.opt.displayName);
    });

    std::vector<MultistreamEncoderOption> result;
    result.reserve(collected.size());
    for (auto &e : collected) {
        result.push_back(std::move(e.opt));
    }
    return result;
}

bool MultistreamManager::isValidRtmpUrl(const QString &url)
{
    const QString trimmed = url.trimmed();
    const bool okScheme = trimmed.startsWith(QLatin1String("rtmp://"), Qt::CaseInsensitive) ||
                          trimmed.startsWith(QLatin1String("rtmps://"), Qt::CaseInsensitive);
    if (!okScheme) {
        return false;
    }
    const int schemeEnd = trimmed.indexOf(QStringLiteral("://")) + 3;
    return trimmed.size() > schemeEnd + 2 && !trimmed.contains(QLatin1Char(' ')) && !trimmed.contains(QLatin1Char('\n'));
}

void MultistreamManager::sanitizePoolConfig(MultistreamPoolConfig &cfg) const
{
    const QString enc = cfg.videoEncoderId.trimmed();
    cfg.videoEncoderId = enc.isEmpty() ? QStringLiteral("auto") : enc;
    cfg.videoBitrateKbps = std::clamp(cfg.videoBitrateKbps, 500, 50000);
    cfg.keyintSec = std::clamp(cfg.keyintSec, 1, 10);
    cfg.scaleWidth = (cfg.scaleWidth > 0 && cfg.scaleHeight > 0) ? std::clamp(cfg.scaleWidth, 160, 7680) : 0;
    cfg.scaleHeight = (cfg.scaleWidth > 0 && cfg.scaleHeight > 0) ? std::clamp(cfg.scaleHeight, 90, 4320) : 0;
    cfg.audioBus = std::clamp(cfg.audioBus, 0, kAudioBusCount - 1);
    cfg.audioBitrateKbps = std::clamp(cfg.audioBitrateKbps, 64, 320);
    if (cfg.videoEncoderId == QLatin1String("auto") ||
        cfg.videoEncoderSettingsJson.toUtf8().size() > kMaxEncoderSettingsBytes) {
        cfg.videoEncoderSettingsJson.clear();
    } else {
        cfg.videoEncoderSettingsJson = cfg.videoEncoderSettingsJson.trimmed();
    }
}

void MultistreamManager::sanitizeTargetConfig(MultistreamTargetConfig &cfg, int indexHint) const
{
    if (cfg.id.trimmed().isEmpty()) {
        cfg.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    cfg.name = obs_inputswitcher::sanitizeDisplayName(cfg.name, 64);
    if (cfg.name.isEmpty()) {
        cfg.name = i18n::trFmt("Multistream.TargetDefaultName", std::max(0, indexHint) + 1);
    }
    if (cfg.presetId.trimmed().isEmpty()) {
        cfg.presetId = QStringLiteral("custom_rtmp");
    }
    cfg.serverUrl = cfg.serverUrl.trimmed();
    cfg.streamKey = cfg.streamKey.trimmed();
    cfg.orientation = obs_inputswitcher::safeEnumFromInt(
        static_cast<int>(cfg.orientation),
        MultistreamVideoOrientation::Horizontal,
        MultistreamVideoOrientation::Vertical,
        MultistreamVideoOrientation::Horizontal);
    cfg.encoderMode = obs_inputswitcher::safeEnumFromInt(
        static_cast<int>(cfg.encoderMode),
        MultistreamEncoderMode::SharedMainStream,
        MultistreamEncoderMode::Independent,
        MultistreamEncoderMode::SharedMultistreamPool);
    if (cfg.orientation == MultistreamVideoOrientation::Vertical &&
        cfg.encoderMode == MultistreamEncoderMode::SharedMainStream) {
        cfg.encoderMode = MultistreamEncoderMode::SharedMultistreamPool;
    }
    const QString enc = cfg.videoEncoderId.trimmed();
    cfg.videoEncoderId = enc.isEmpty() ? QStringLiteral("auto") : enc;
    cfg.videoBitrateKbps = std::clamp(cfg.videoBitrateKbps, 500, 50000);
    cfg.keyintSec = std::clamp(cfg.keyintSec, 1, 10);
    cfg.scaleWidth = (cfg.scaleWidth > 0 && cfg.scaleHeight > 0) ? std::clamp(cfg.scaleWidth, 160, 7680) : 0;
    cfg.scaleHeight = (cfg.scaleWidth > 0 && cfg.scaleHeight > 0) ? std::clamp(cfg.scaleHeight, 90, 4320) : 0;
    cfg.audioBus = std::clamp(cfg.audioBus, 0, kAudioBusCount - 1);
    cfg.audioBitrateKbps = std::clamp(cfg.audioBitrateKbps, 64, 320);
    cfg.retrySec = std::clamp(cfg.retrySec, 2, 60);
    if (cfg.videoEncoderId == QLatin1String("auto") ||
        cfg.videoEncoderSettingsJson.toUtf8().size() > kMaxEncoderSettingsBytes) {
        cfg.videoEncoderSettingsJson.clear();
    } else {
        cfg.videoEncoderSettingsJson = cfg.videoEncoderSettingsJson.trimmed();
    }
}

void MultistreamManager::setPoolConfig(const MultistreamPoolConfig &config)
{
    MultistreamPoolConfig next = config;
    sanitizePoolConfig(next);
    poolConfig_ = next;
    savePreferences();
    emit targetsChanged();
}

bool MultistreamManager::isPoolActive() const
{
    for (const auto &rt : runtimes_) {
        if (rt.stats.active && rt.usesHorizontalPool) {
            return true;
        }
    }
    for (const auto &td : pendingTeardowns_) {
        if (td && td->usesHorizontalPool) {
            return true;
        }
    }
    return false;
}

void MultistreamManager::setVerticalPoolConfig(const MultistreamPoolConfig &config)
{
    MultistreamPoolConfig next = config;
    sanitizePoolConfig(next);
    verticalPoolConfig_ = next;
    savePreferences();
    emit targetsChanged();
}

bool MultistreamManager::isVerticalPoolActive() const
{
    if (verticalPoolExternalRefCount_ > 0) {
        return true;
    }
    for (const auto &rt : runtimes_) {
        if (rt.stats.active && rt.usesVerticalPool) {
            return true;
        }
    }
    for (const auto &td : pendingTeardowns_) {
        if (td && td->usesVerticalPool) {
            return true;
        }
    }
    return false;
}

int MultistreamManager::verticalTargetCount() const
{
    int count = 0;
    for (const auto &cfg : targets_) {
        if (cfg.orientation == MultistreamVideoOrientation::Vertical) {
            ++count;
        }
    }
    return count;
}

int MultistreamManager::activeVerticalTargetCount() const
{
    int count = 0;
    for (size_t i = 0; i < targets_.size() && i < runtimes_.size(); ++i) {
        if (runtimes_[i].stats.active &&
            runtimes_[i].activeOrientation == MultistreamVideoOrientation::Vertical) {
            ++count;
        }
    }
    return count;
}

bool MultistreamManager::isValidTargetIndex(int index) const
{
    return index >= 0 && index < static_cast<int>(targets_.size());
}

MultistreamTargetConfig MultistreamManager::targetConfig(int index) const
{
    return isValidTargetIndex(index) ? targets_[static_cast<size_t>(index)] : MultistreamTargetConfig{};
}

MultistreamTargetStats MultistreamManager::targetStats(int index) const
{
    return (index >= 0 && index < static_cast<int>(runtimes_.size()))
        ? runtimes_[static_cast<size_t>(index)].stats
        : MultistreamTargetStats{};
}

QString MultistreamManager::targetDisplayLabel(int index) const
{
    if (!isValidTargetIndex(index)) {
        return i18n::trFmt("Common.MultistreamTargetN", std::max(0, index) + 1);
    }
    return targets_[static_cast<size_t>(index)].name;
}

QString MultistreamManager::targetConfigSummary(int index) const
{
    if (!isValidTargetIndex(index)) {
        return {};
    }
    const auto &cfg = targets_[static_cast<size_t>(index)];

    QString presetName;
    for (const auto &p : availablePresets()) {
        if (p.id == cfg.presetId) {
            presetName = p.displayName;
            break;
        }
    }
    if (presetName.isEmpty()) {
        presetName = i18n::tr("Multistream.PresetCustomRtmp");
    }

    QString modeDesc;
    if (cfg.encoderMode == MultistreamEncoderMode::SharedMainStream) {
        modeDesc = i18n::tr("Multistream.SummaryMainShort");
    } else if (cfg.encoderMode == MultistreamEncoderMode::SharedMultistreamPool) {
        const MultistreamPoolConfig &poolRef = (cfg.orientation == MultistreamVideoOrientation::Vertical)
            ? verticalPoolConfig_
            : poolConfig_;
        const QString poolTag = (cfg.orientation == MultistreamVideoOrientation::Vertical)
            ? i18n::tr("Multistream.SummaryPoolVerticalShort")
            : i18n::tr("Multistream.SummaryPoolShort");
        modeDesc = QStringLiteral("%1 • %2 kbps • Bus %3")
                       .arg(poolTag)
                       .arg(poolRef.videoBitrateKbps)
                       .arg(busLetter(poolRef.audioBus));
    } else {
        const QString res = (cfg.scaleWidth > 0 && cfg.scaleHeight > 0)
            ? i18n::trFmt("Multistream.SummaryScaledFmt", cfg.scaleWidth, cfg.scaleHeight) + QStringLiteral(" • ")
            : QString();
        const QString detail = QStringLiteral("%1%2 kbps • Bus %3")
                                   .arg(res)
                                   .arg(cfg.videoBitrateKbps)
                                   .arg(busLetter(cfg.audioBus));
        modeDesc = i18n::trFmt("Multistream.SummaryDedicatedShort", detail);
    }

    return QStringLiteral("%1 • %2").arg(presetName, modeDesc);
}

bool MultistreamManager::isTargetActive(int index) const
{
    return (index >= 0 && index < static_cast<int>(runtimes_.size())) &&
           runtimes_[static_cast<size_t>(index)].stats.active;
}

int MultistreamManager::activeTargetCount() const
{
    int count = 0;
    for (const auto &rt : runtimes_) {
        if (rt.stats.active) {
            ++count;
        }
    }
    return count;
}

int MultistreamManager::maxAllowedTargets() const
{
    const int allowed = checkMultistreamEntitlement(LicenseManager::currentGlobalProof())
                            ? obs_inputswitcher::license_gate::kProMultistreamTargets
                            : obs_inputswitcher::license_gate::kFreeMultistreamTargets;
    return std::min(kMaxTargets, allowed);
}

bool MultistreamManager::isTargetAllowedByLicense(int index) const
{
    return index >= 0 && index < maxAllowedTargets();
}

int MultistreamManager::addTarget(const MultistreamTargetConfig &config)
{
    if (!canAddTarget()) {
        return -1;
    }
    MultistreamTargetConfig copy = config;
    const int newIdx = static_cast<int>(targets_.size());
    sanitizeTargetConfig(copy, newIdx);

    targets_.push_back(std::move(copy));
    runtimes_.emplace_back();
    savePreferences();
    emit targetsChanged();
    emit activeCountChanged(activeTargetCount());
    return newIdx;
}

bool MultistreamManager::updateTarget(int index, const MultistreamTargetConfig &config)
{
    if (!isValidTargetIndex(index)) {
        return false;
    }

    MultistreamTargetConfig next = config;
    next.id = targets_[static_cast<size_t>(index)].id;
    sanitizeTargetConfig(next, index);

    const MultistreamTargetConfig &prev = targets_[static_cast<size_t>(index)];
    const bool wasActive = runtimes_[static_cast<size_t>(index)].stats.active;
    const bool needsRestart = (prev.serverUrl != next.serverUrl) ||
                              (prev.streamKey != next.streamKey) ||
                              (prev.orientation != next.orientation) ||
                              (prev.encoderMode != next.encoderMode) ||
                              (prev.autoReconnect != next.autoReconnect) ||
                              (prev.retrySec != next.retrySec) ||
                              (next.encoderMode == MultistreamEncoderMode::Independent &&
                               (prev.videoEncoderId != next.videoEncoderId ||
                                prev.videoBitrateKbps != next.videoBitrateKbps ||
                                prev.keyintSec != next.keyintSec ||
                                prev.scaleWidth != next.scaleWidth ||
                                prev.scaleHeight != next.scaleHeight ||
                                prev.audioBus != next.audioBus ||
                                prev.audioBitrateKbps != next.audioBitrateKbps ||
                                prev.videoEncoderSettingsJson != next.videoEncoderSettingsJson));

    targets_[static_cast<size_t>(index)] = std::move(next);
    savePreferences();

    if (wasActive && needsRestart) {
        stopTargetInternal(index, false);
        startTargetInternal(index);
    } else {
        emit targetsChanged();
    }
    return true;
}

bool MultistreamManager::removeTarget(int index)
{
    if (!isValidTargetIndex(index)) {
        return false;
    }
    stopTargetInternal(index, false);
    targets_.erase(targets_.begin() + index);
    runtimes_.erase(runtimes_.begin() + index);
    savePreferences();
    syncStatsTimer();
    emit targetsChanged();
    emit activeCountChanged(activeTargetCount());
    return true;
}

bool MultistreamManager::setTargetActive(int index, bool active)
{
    if (!isValidTargetIndex(index)) {
        return false;
    }
    if (active) {
        return startTargetInternal(index);
    }
    runtimes_[static_cast<size_t>(index)].stats.lastError.clear();
    stopTargetInternal(index, true);
    return true;
}

void MultistreamManager::toggleTargetActive(int index)
{
    if (!isValidTargetIndex(index)) {
        return;
    }
    setTargetActive(index, !isTargetActive(index));
}

void MultistreamManager::startAllTargets()
{
    for (int i = 0; i < static_cast<int>(targets_.size()); ++i) {
        if (!isTargetActive(i)) {
            startTargetInternal(i);
        }
    }
}

void MultistreamManager::stopAllTargets()
{
    for (int i = 0; i < static_cast<int>(targets_.size()); ++i) {
        if (isTargetActive(i)) {
            runtimes_[static_cast<size_t>(i)].stats.lastError.clear();
            stopTargetInternal(i, false);
        }
    }
    syncStatsTimer();
    emit targetsChanged();
    emit activeCountChanged(activeTargetCount());
}

MainStreamInfo MultistreamManager::mainStreamInfo() const
{
    MainStreamInfo info;
    info.active = obs_frontend_streaming_active();
    info.reconnecting = mainReconnecting_;
    info.bitrateKbps = mainBitrateKbps_;
    info.dropPercent = mainDropPercent_;
    info.elapsedSec = mainElapsedSec_;

    // Borrowed pointer from OBS frontend API (must NOT be released).
    obs_service_t *svc = obs_frontend_get_streaming_service();
    if (!svc) {
        return info;
    }

    const char *rawType = obs_service_get_type(svc);
    info.serviceType = rawType ? QString::fromUtf8(rawType) : QString();
    info.isCustomRtmp = (info.serviceType == QLatin1String("rtmp_custom"));

    OBSDataAutoRelease settings = obs_service_get_settings(svc);
    if (settings) {
        const char *rawSrv = obs_data_get_string(settings, "server");
        const char *rawKey = obs_data_get_string(settings, "key");
        const char *rawSvcName = obs_data_get_string(settings, "service");
        info.serverUrl = rawSrv ? QString::fromUtf8(rawSrv).trimmed() : QString();
        info.streamKey = rawKey ? QString::fromUtf8(rawKey).trimmed() : QString();
        info.serviceName = rawSvcName ? QString::fromUtf8(rawSvcName).trimmed() : QString();
    }

    auto stripTrailingSlash = [](QString u) {
        while (u.endsWith(QLatin1Char('/'))) {
            u.chop(1);
        }
        return u;
    };

    const char *rawConnectUrl = obs_service_get_connect_info(svc, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
    const char *rawConnectKey = obs_service_get_connect_info(svc, OBS_SERVICE_CONNECT_INFO_STREAM_KEY);
    const QString connectUrl = rawConnectUrl ? QString::fromUtf8(rawConnectUrl).trimmed() : QString();
    const QString connectKey = rawConnectKey ? QString::fromUtf8(rawConnectKey).trimmed() : QString();
    const bool canConnect = obs_service_can_try_to_connect(svc);

    if (info.serverUrl.isEmpty() && !connectUrl.isEmpty()) {
        info.serverUrl = connectUrl;
    }
    if (info.streamKey.isEmpty() && !connectKey.isEmpty()) {
        info.streamKey = connectKey;
    }

    const QString normUrl = stripTrailingSlash(info.serverUrl);
    if (info.isCustomRtmp) {
        info.presetId = QStringLiteral("custom_rtmp");
        for (const auto &p : availablePresets()) {
            if (!p.defaultServerUrl.isEmpty() &&
                normUrl.compare(stripTrailingSlash(p.defaultServerUrl), Qt::CaseInsensitive) == 0) {
                info.presetId = p.id;
                break;
            }
        }
        info.configured = canConnect && !info.serverUrl.isEmpty();
    } else {
        const QString lowSvc = info.serviceName.toLower();
        if (lowSvc.contains(QStringLiteral("youtube"))) {
            info.presetId = QStringLiteral("youtube");
        } else if (lowSvc.contains(QStringLiteral("twitch"))) {
            info.presetId = QStringLiteral("twitch");
        } else if (lowSvc.contains(QStringLiteral("facebook"))) {
            info.presetId = QStringLiteral("facebook");
        } else if (lowSvc.contains(QStringLiteral("instagram"))) {
            info.presetId = QStringLiteral("instagram");
        } else if (lowSvc.contains(QStringLiteral("kick"))) {
            info.presetId = QStringLiteral("kick");
        } else {
            info.presetId = QStringLiteral("custom_rtmp");
        }
        if (info.serviceType == QLatin1String("rtmp_common")) {
            info.configured = canConnect &&
                              (!connectUrl.isEmpty() || !info.serverUrl.isEmpty()) &&
                              (!connectKey.isEmpty() || !info.streamKey.isEmpty());
        } else {
            info.configured = canConnect &&
                              (!connectUrl.isEmpty() || !info.serverUrl.isEmpty());
        }
    }

    return info;
}

bool MultistreamManager::isMainStreamActive() const
{
    return obs_frontend_streaming_active();
}

bool MultistreamManager::isMainStreamConfigured() const
{
    return mainStreamInfo().configured;
}

bool MultistreamManager::updateMainStreamConfig(const QString &presetId,
                                                const QString &serverUrl,
                                                const QString &streamKey,
                                                QString *errOut)
{
    if (obs_frontend_streaming_active()) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.MainActiveEditBlocked");
        }
        return false;
    }

    const QString cleanUrl = serverUrl.trimmed();
    if (cleanUrl.isEmpty()) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.ServerRequired");
        }
        return false;
    }
    if (!isValidRtmpUrl(cleanUrl)) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.InvalidRtmpUrl");
        }
        return false;
    }

    const QString cleanKey = streamKey.trimmed();
    OBSDataAutoRelease settings = obs_data_create();
    obs_data_set_string(settings, "server", cleanUrl.toUtf8().constData());
    obs_data_set_string(settings, "key", cleanKey.toUtf8().constData());
    obs_data_set_bool(settings, "use_auth", false);

    OBSServiceAutoRelease newSvc = obs_service_create("rtmp_custom", "default_service", settings, nullptr);
    if (!newSvc) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.RtmpUnavailable");
        }
        return false;
    }

    obs_frontend_set_streaming_service(newSvc);
    obs_frontend_save_streaming_service();
    blog(LOG_INFO, "[InputSwitcher] Updated OBS main stream RTMP service (preset=%s)",
         presetId.toUtf8().constData());

    emit mainStreamChanged();
    emit targetsChanged();
    return true;
}

int MultistreamManager::totalActiveStreamCount() const
{
    return (obs_frontend_streaming_active() ? 1 : 0) + activeTargetCount();
}

int MultistreamManager::totalLiveBitrateKbps() const
{
    int total = obs_frontend_streaming_active() ? std::max(0, mainBitrateKbps_) : 0;
    for (const auto &rt : runtimes_) {
        if (rt.stats.active) {
            total += std::max(0, rt.stats.bitrateKbps);
        }
    }
    return total;
}

void MultistreamManager::setMainStreamActive(bool active)
{
    if (active && !obs_frontend_streaming_active()) {
        if (!isMainStreamConfigured()) {
            return;
        }
        obs_frontend_streaming_start();
    } else if (!active && obs_frontend_streaming_active()) {
        obs_frontend_streaming_stop();
    }
}

void MultistreamManager::startAllIncludingMain()
{
    const bool mainWasActive = obs_frontend_streaming_active();
    const bool mainStarting = !mainWasActive && isMainStreamConfigured();
    if (mainStarting) {
        startPendingSharedOnMainStart_ = true;
        obs_frontend_streaming_start();
    }

    for (int i = 0; i < static_cast<int>(targets_.size()); ++i) {
        if (isTargetActive(i)) {
            continue;
        }
        const auto &cfg = targets_[static_cast<size_t>(i)];
        const bool isVertical = (cfg.orientation == MultistreamVideoOrientation::Vertical);
        if (cfg.encoderMode == MultistreamEncoderMode::SharedMainStream &&
            !isVertical && !mainWasActive && mainStarting) {
            // Will start right after OBS_FRONTEND_EVENT_STREAMING_STARTED via startPendingSharedOnMainStart_.
            continue;
        }
        startTargetInternal(i);
    }
}

void MultistreamManager::stopAllIncludingMain()
{
    startPendingSharedOnMainStart_ = false;
    if (obs_frontend_streaming_active()) {
        obs_frontend_streaming_stop();
    }
    stopAllTargets();
}

bool MultistreamManager::ensureSharedPoolEncoders(const QString &preferredEncoderId, QString *errOut)
{
    if (poolVideoEncoder_ && poolAudioEncoder_) {
        return true;
    }

    if (poolVideoEncoder_) {
        obs_encoder_release(poolVideoEncoder_);
        poolVideoEncoder_ = nullptr;
    }
    if (poolAudioEncoder_) {
        obs_encoder_release(poolAudioEncoder_);
        poolAudioEncoder_ = nullptr;
    }

    const QString aEncId = resolveAacEncoderId();
    if (aEncId.isEmpty()) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }

    const QStringList vCandidates = candidateVideoEncoderList(preferredEncoderId);
    const size_t busIdx = static_cast<size_t>(std::clamp(poolConfig_.audioBus, 0, kAudioBusCount - 1));

    obs_encoder_t *vEnc = createConfiguredVideoEncoder(
        vCandidates.first(),
        QStringLiteral("inputswitcher_ms_pool_v"),
        obs_get_video(),
        poolConfig_.videoBitrateKbps,
        poolConfig_.keyintSec,
        poolConfig_.scaleWidth,
        poolConfig_.scaleHeight,
        (vCandidates.first() == poolConfig_.videoEncoderId) ? poolConfig_.videoEncoderSettingsJson : QString());
    if (!vEnc && vCandidates.size() > 1) {
        vEnc = createConfiguredVideoEncoder(
            vCandidates.last(),
            QStringLiteral("inputswitcher_ms_pool_v"),
            obs_get_video(),
            poolConfig_.videoBitrateKbps,
            poolConfig_.keyintSec,
            poolConfig_.scaleWidth,
            poolConfig_.scaleHeight,
            (vCandidates.last() == poolConfig_.videoEncoderId) ? poolConfig_.videoEncoderSettingsJson : QString());
    }
    if (!vEnc) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }

    obs_encoder_t *aEnc = createConfiguredAudioEncoder(
        aEncId,
        QStringLiteral("inputswitcher_ms_pool_a"),
        poolConfig_.audioBitrateKbps,
        busIdx);
    if (!aEnc) {
        obs_encoder_release(vEnc);
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }

    poolVideoEncoder_ = vEnc;
    poolAudioEncoder_ = aEnc;
    return true;
}

void MultistreamManager::maybeReleaseSharedPoolEncoders()
{
    if (!poolVideoEncoder_ && !poolAudioEncoder_) {
        return;
    }
    if (isPoolActive()) {
        return;
    }
    if (poolVideoEncoder_) {
        obs_encoder_release(poolVideoEncoder_);
        poolVideoEncoder_ = nullptr;
    }
    if (poolAudioEncoder_) {
        obs_encoder_release(poolAudioEncoder_);
        poolAudioEncoder_ = nullptr;
    }
}

bool MultistreamManager::ensureVerticalPoolEncoders(const QString &preferredEncoderId, QString *errOut)
{
    if (verticalPoolVideoEncoder_ && verticalPoolAudioEncoder_) {
        return true;
    }
    if (verticalPoolVideoEncoder_) {
        obs_encoder_release(verticalPoolVideoEncoder_);
        verticalPoolVideoEncoder_ = nullptr;
    }
    if (verticalPoolAudioEncoder_) {
        obs_encoder_release(verticalPoolAudioEncoder_);
        verticalPoolAudioEncoder_ = nullptr;
    }
    if (verticalPoolConsumerHeld_) {
        if (verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
        verticalPoolConsumerHeld_ = false;
    }

    if (!verticalProgramManager_ || !verticalProgramManager_->acquireVideoConsumer()) {
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.VerticalCanvasUnavailable");
        }
        return false;
    }
    verticalPoolConsumerHeld_ = true;

    video_t *vVideo = verticalProgramManager_->verticalVideo();
    if (!vVideo) {
        verticalProgramManager_->releaseVideoConsumer();
        verticalPoolConsumerHeld_ = false;
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.VerticalCanvasUnavailable");
        }
        return false;
    }

    const QString aEncId = resolveAacEncoderId();
    if (aEncId.isEmpty()) {
        verticalProgramManager_->releaseVideoConsumer();
        verticalPoolConsumerHeld_ = false;
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }

    const QStringList vCandidates = candidateVideoEncoderList(preferredEncoderId);
    const size_t busIdx = static_cast<size_t>(std::clamp(verticalPoolConfig_.audioBus, 0, kAudioBusCount - 1));

    obs_encoder_t *vEnc = createConfiguredVideoEncoder(
        vCandidates.first(),
        QStringLiteral("inputswitcher_ms_vpool_v"),
        vVideo,
        verticalPoolConfig_.videoBitrateKbps,
        verticalPoolConfig_.keyintSec,
        verticalPoolConfig_.scaleWidth,
        verticalPoolConfig_.scaleHeight,
        (vCandidates.first() == verticalPoolConfig_.videoEncoderId) ? verticalPoolConfig_.videoEncoderSettingsJson : QString());
    if (!vEnc && vCandidates.size() > 1) {
        vEnc = createConfiguredVideoEncoder(
            vCandidates.last(),
            QStringLiteral("inputswitcher_ms_vpool_v"),
            vVideo,
            verticalPoolConfig_.videoBitrateKbps,
            verticalPoolConfig_.keyintSec,
            verticalPoolConfig_.scaleWidth,
            verticalPoolConfig_.scaleHeight,
            (vCandidates.last() == verticalPoolConfig_.videoEncoderId) ? verticalPoolConfig_.videoEncoderSettingsJson : QString());
    }
    if (!vEnc) {
        verticalProgramManager_->releaseVideoConsumer();
        verticalPoolConsumerHeld_ = false;
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }

    obs_encoder_t *aEnc = createConfiguredAudioEncoder(
        aEncId,
        QStringLiteral("inputswitcher_ms_vpool_a"),
        verticalPoolConfig_.audioBitrateKbps,
        busIdx);
    if (!aEnc) {
        obs_encoder_release(vEnc);
        verticalProgramManager_->releaseVideoConsumer();
        verticalPoolConsumerHeld_ = false;
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }

    verticalPoolVideoEncoder_ = vEnc;
    verticalPoolAudioEncoder_ = aEnc;
    return true;
}

void MultistreamManager::maybeReleaseVerticalPoolEncoders()
{
    if (!verticalPoolVideoEncoder_ && !verticalPoolAudioEncoder_ && !verticalPoolConsumerHeld_) {
        return;
    }
    if (isVerticalPoolActive()) {
        return;
    }
    if (verticalPoolVideoEncoder_) {
        obs_encoder_release(verticalPoolVideoEncoder_);
        verticalPoolVideoEncoder_ = nullptr;
    }
    if (verticalPoolAudioEncoder_) {
        obs_encoder_release(verticalPoolAudioEncoder_);
        verticalPoolAudioEncoder_ = nullptr;
    }
    if (verticalPoolConsumerHeld_) {
        verticalPoolConsumerHeld_ = false;
        if (verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
    }
}

bool MultistreamManager::acquireVerticalPoolEncoders(obs_encoder_t **videoEncOut,
                                                     obs_encoder_t **audioEncOut,
                                                     QString *errOut)
{
    if (videoEncOut) {
        *videoEncOut = nullptr;
    }
    if (audioEncOut) {
        *audioEncOut = nullptr;
    }
    if (shutDown_.load(std::memory_order_acquire) || !videoEncOut || !audioEncOut) {
        return false;
    }
    if (!ensureVerticalPoolEncoders(verticalPoolConfig_.videoEncoderId, errOut)) {
        return false;
    }
    obs_encoder_t *vRef = obs_encoder_get_ref(verticalPoolVideoEncoder_);
    obs_encoder_t *aRef = obs_encoder_get_ref(verticalPoolAudioEncoder_);
    if (!vRef || !aRef) {
        if (vRef) obs_encoder_release(vRef);
        if (aRef) obs_encoder_release(aRef);
        maybeReleaseVerticalPoolEncoders();
        if (errOut) {
            *errOut = i18n::tr("Multistream.Err.EncoderFailed");
        }
        return false;
    }
    ++verticalPoolExternalRefCount_;
    *videoEncOut = vRef;
    *audioEncOut = aRef;
    return true;
}

void MultistreamManager::releaseVerticalPoolEncoders()
{
    if (verticalPoolExternalRefCount_ > 0) {
        --verticalPoolExternalRefCount_;
    }
    maybeReleaseVerticalPoolEncoders();
}

void MultistreamManager::stopVerticalTargetsSynchronously()
{
    bool stoppedAny = false;
    for (int i = 0; i < static_cast<int>(runtimes_.size()); ++i) {
        if (runtimes_[static_cast<size_t>(i)].activeOrientation == MultistreamVideoOrientation::Vertical &&
            runtimes_[static_cast<size_t>(i)].output) {
            stopTargetInternal(i, false, false, true);
            stoppedAny = true;
        }
    }
    auto remaining = std::move(pendingTeardowns_);
    pendingTeardowns_.clear();
    for (const auto &td : remaining) {
        if (!td || td->finalized.load(std::memory_order_acquire)) {
            continue;
        }
        if (td->activeOrientation == MultistreamVideoOrientation::Vertical ||
            td->usesVerticalPool || td->holdsVerticalConsumer) {
            if (td->output && !td->stopFired.load(std::memory_order_acquire)) {
                obs_output_set_reconnect_settings(td->output, 0, 0);
                obs_output_force_stop(td->output);
                for (int k = 0; k < 100 && !td->stopFired.load(std::memory_order_acquire); ++k) {
                    os_sleep_ms(20);
                }
            }
            const bool holdsConsumer = td->holdsVerticalConsumer;
            td->finalized.store(true, std::memory_order_release);
            td->destroyHandles();
            if (holdsConsumer && verticalProgramManager_) {
                verticalProgramManager_->releaseVideoConsumer();
            }
        } else {
            pendingTeardowns_.push_back(td);
        }
    }
    maybeReleaseVerticalPoolEncoders();
    if (stoppedAny) {
        syncStatsTimer();
        emit targetsChanged();
        emit activeCountChanged(activeTargetCount());
    }
}

bool MultistreamManager::startTargetInternal(int index)
{
    if (shutDown_.load(std::memory_order_acquire) || !isValidTargetIndex(index)) {
        return false;
    }
    if (!isTargetAllowedByLicense(index)) {
        auto &rt = runtimes_[static_cast<size_t>(index)];
        rt.stats.lastError = i18n::tr("License.ProLock.Multistream");
        emit targetsChanged();
        return false;
    }

    stopTargetInternal(index, false);

    const auto &cfg = targets_[static_cast<size_t>(index)];
    auto &rt = runtimes_[static_cast<size_t>(index)];
    rt.stats = MultistreamTargetStats{};

    if (cfg.serverUrl.trimmed().isEmpty()) {
        rt.stats.lastError = i18n::tr("Multistream.Err.ServerRequired");
        emit targetsChanged();
        return false;
    }
    if (!isValidRtmpUrl(cfg.serverUrl)) {
        rt.stats.lastError = i18n::tr("Multistream.Err.InvalidRtmpUrl");
        emit targetsChanged();
        return false;
    }
    if (obs_get_output_flags("rtmp_output") == 0) {
        rt.stats.lastError = i18n::tr("Multistream.Err.RtmpUnavailable");
        emit targetsChanged();
        return false;
    }

    OBSDataAutoRelease svcSettings = obs_data_create();
    obs_data_set_string(svcSettings, "server", cfg.serverUrl.toUtf8().constData());
    obs_data_set_string(svcSettings, "key", cfg.streamKey.toUtf8().constData());

    const QString aEncId = resolveAacEncoderId();
    QStringList vEncCandidates;
    int tryLimit = 1;

    if (cfg.encoderMode == MultistreamEncoderMode::Independent) {
        if (aEncId.isEmpty()) {
            rt.stats.lastError = i18n::tr("Multistream.Err.EncoderFailed");
            emit targetsChanged();
            return false;
        }
        vEncCandidates = candidateVideoEncoderList(cfg.videoEncoderId);
        if (cfg.videoEncoderId == QLatin1String("auto")) {
            tryLimit = static_cast<int>(vEncCandidates.size());
        }
    }

    QString lastStartErr;
    bool startedOk = false;

    for (int attempt = 0; attempt < tryLimit; ++attempt) {
        obs_encoder_t *vEnc = nullptr;
        obs_encoder_t *aEnc = nullptr;
        bool usesHPool = false;
        bool usesVPool = false;
        bool holdsVConsumer = false;
        const bool isVertical = (cfg.orientation == MultistreamVideoOrientation::Vertical);

        if (cfg.encoderMode == MultistreamEncoderMode::SharedMainStream && !isVertical) {
            OBSOutputAutoRelease mainOut = obs_frontend_get_streaming_output();
            if (!mainOut || !obs_output_active(mainOut)) {
                rt.stats.lastError = i18n::tr("Multistream.Err.MainStreamNotActive");
                emit targetsChanged();
                return false;
            }
            obs_encoder_t *borrowedV = obs_output_get_video_encoder(mainOut);
            obs_encoder_t *borrowedA = obs_output_get_audio_encoder(mainOut, 0);
            vEnc = borrowedV ? obs_encoder_get_ref(borrowedV) : nullptr;
            aEnc = borrowedA ? obs_encoder_get_ref(borrowedA) : nullptr;
            if (!vEnc || !aEnc) {
                if (vEnc) obs_encoder_release(vEnc);
                if (aEnc) obs_encoder_release(aEnc);
                rt.stats.lastError = i18n::tr("Multistream.Err.MainEncoderUnavailable");
                emit targetsChanged();
                return false;
            }
        } else if (cfg.encoderMode == MultistreamEncoderMode::SharedMultistreamPool ||
                   (isVertical && cfg.encoderMode == MultistreamEncoderMode::SharedMainStream)) {
            QString poolErr;
            if (isVertical) {
                if (!ensureVerticalPoolEncoders(verticalPoolConfig_.videoEncoderId, &poolErr)) {
                    rt.stats.lastError = poolErr;
                    emit targetsChanged();
                    return false;
                }
                vEnc = obs_encoder_get_ref(verticalPoolVideoEncoder_);
                aEnc = obs_encoder_get_ref(verticalPoolAudioEncoder_);
                usesVPool = true;
            } else {
                if (!ensureSharedPoolEncoders(poolConfig_.videoEncoderId, &poolErr)) {
                    rt.stats.lastError = poolErr;
                    emit targetsChanged();
                    return false;
                }
                vEnc = obs_encoder_get_ref(poolVideoEncoder_);
                aEnc = obs_encoder_get_ref(poolAudioEncoder_);
                usesHPool = true;
            }
            if (!vEnc || !aEnc) {
                if (vEnc) obs_encoder_release(vEnc);
                if (aEnc) obs_encoder_release(aEnc);
                maybeReleaseSharedPoolEncoders();
                maybeReleaseVerticalPoolEncoders();
                rt.stats.lastError = i18n::tr("Multistream.Err.EncoderFailed");
                emit targetsChanged();
                return false;
            }
        } else {
            video_t *targetVideo = obs_get_video();
            if (isVertical) {
                if (!verticalProgramManager_ || !verticalProgramManager_->acquireVideoConsumer()) {
                    rt.stats.lastError = i18n::tr("Multistream.Err.VerticalCanvasUnavailable");
                    emit targetsChanged();
                    return false;
                }
                holdsVConsumer = true;
                targetVideo = verticalProgramManager_->verticalVideo();
                if (!targetVideo) {
                    verticalProgramManager_->releaseVideoConsumer();
                    holdsVConsumer = false;
                    rt.stats.lastError = i18n::tr("Multistream.Err.VerticalCanvasUnavailable");
                    emit targetsChanged();
                    return false;
                }
            }
            const QString vEncId = vEncCandidates.at(attempt);
            vEnc = createConfiguredVideoEncoder(
                vEncId,
                QStringLiteral("inputswitcher_ms_v_%1_%2").arg(index + 1).arg(attempt),
                targetVideo,
                cfg.videoBitrateKbps,
                cfg.keyintSec,
                cfg.scaleWidth,
                cfg.scaleHeight,
                (vEncId == cfg.videoEncoderId) ? cfg.videoEncoderSettingsJson : QString());
            if (!vEnc) {
                if (holdsVConsumer && verticalProgramManager_) {
                    verticalProgramManager_->releaseVideoConsumer();
                }
                continue;
            }
            const size_t busIdx = static_cast<size_t>(std::clamp(cfg.audioBus, 0, kAudioBusCount - 1));
            aEnc = createConfiguredAudioEncoder(
                aEncId,
                QStringLiteral("inputswitcher_ms_a_%1_%2").arg(index + 1).arg(attempt),
                cfg.audioBitrateKbps,
                busIdx);
            if (!aEnc) {
                obs_encoder_release(vEnc);
                if (holdsVConsumer && verticalProgramManager_) {
                    verticalProgramManager_->releaseVideoConsumer();
                }
                continue;
            }
        }

        const QByteArray svcName = QStringLiteral("inputswitcher_ms_svc_%1_%2").arg(index + 1).arg(attempt).toUtf8();
        obs_service_t *svc = obs_service_create("rtmp_custom", svcName.constData(), svcSettings, nullptr);
        if (!svc) {
            obs_encoder_release(vEnc);
            obs_encoder_release(aEnc);
            if (holdsVConsumer && verticalProgramManager_) {
                verticalProgramManager_->releaseVideoConsumer();
            }
            continue;
        }

        OBSDataAutoRelease outSettings = obs_output_defaults("rtmp_output");
        if (!outSettings) {
            outSettings = obs_data_create();
        }
        const QByteArray outName = QStringLiteral("inputswitcher_ms_out_%1").arg(index + 1).toUtf8();
        obs_output_t *out = obs_output_create("rtmp_output", outName.constData(), outSettings, nullptr);
        if (!out) {
            obs_service_release(svc);
            obs_encoder_release(vEnc);
            obs_encoder_release(aEnc);
            if (holdsVConsumer && verticalProgramManager_) {
                verticalProgramManager_->releaseVideoConsumer();
            }
            continue;
        }

        obs_output_set_reconnect_settings(
            out,
            cfg.autoReconnect ? 20 : 0,
            std::clamp(cfg.retrySec, 2, 60));
        obs_output_set_video_encoder(out, vEnc);
        obs_output_set_audio_encoder(out, aEnc, 0);
        obs_output_set_service(out, svc);

        rt.output = out;
        rt.service = svc;
        rt.videoEncoder = vEnc;
        rt.audioEncoder = aEnc;
        rt.activeOrientation = cfg.orientation;
        rt.activeEncoderMode = (isVertical && cfg.encoderMode == MultistreamEncoderMode::SharedMainStream)
            ? MultistreamEncoderMode::SharedMultistreamPool
            : cfg.encoderMode;
        rt.usesHorizontalPool = usesHPool;
        rt.usesVerticalPool = usesVPool;
        rt.holdsVerticalConsumer = holdsVConsumer;
        if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
            rt.stopSignal.Connect(sh, "stop", &MultistreamManager::onObsOutputStopped, this);
        }

        rt.starting = true;
        const bool started = obs_output_start(out);
        rt.starting = false;

        if (started) {
            startedOk = true;
            break;
        }

        const char *rawErr = obs_output_get_last_error(out);
        lastStartErr = (rawErr && *rawErr) ? QString::fromUtf8(rawErr) : QString();
        releaseTargetRuntime(rt, true, false);
    }

    if (!startedOk) {
        if (rt.stats.lastError.isEmpty()) {
            rt.stats.lastError = !lastStartErr.isEmpty()
                ? lastStartErr
                : i18n::tr("Multistream.Err.StartFailed");
        }
        maybeReleaseSharedPoolEncoders();
        maybeReleaseVerticalPoolEncoders();
        emit targetsChanged();
        return false;
    }

    rt.stats.active = true;
    rt.elapsed.start();
    rt.lastBytes = 0;
    rt.lastBytesMs = 0;
    syncStatsTimer();
    if (audioBusManager_) {
        audioBusManager_->refreshAudioCallbackPriority();
        audioBusManager_->scheduleReprioritizeCallbacks();
    }

    blog(LOG_INFO, "[InputSwitcher] Started Multistream destination '%s' (orient=%s, mode=%d, sync=%s)",
         cfg.name.toUtf8().constData(),
         (cfg.orientation == MultistreamVideoOrientation::Vertical) ? "9:16" : "16:9",
         static_cast<int>(cfg.encoderMode),
         cfg.syncWithMainStream ? "true" : "false");

    emit targetsChanged();
    emit activeCountChanged(activeTargetCount());
    return true;
}

void MultistreamManager::stopTargetInternal(int index,
                                            bool emitSignals,
                                            bool outputAlreadyStopped,
                                            bool synchronousShutdown)
{
    if (!isValidTargetIndex(index)) {
        return;
    }

    auto &rt = runtimes_[static_cast<size_t>(index)];
    const bool wasActive = rt.stats.active;
    releaseTargetRuntime(rt, outputAlreadyStopped, synchronousShutdown);
    rt.stats.active = false;
    rt.stats.reconnecting = false;
    rt.stats.bitrateKbps = 0;
    rt.stats.elapsedSec = 0;
    maybeReleaseSharedPoolEncoders();
    maybeReleaseVerticalPoolEncoders();
    syncStatsTimer();

    if (emitSignals && wasActive) {
        emit targetsChanged();
        emit activeCountChanged(activeTargetCount());
    }
}

void MultistreamManager::releaseTargetRuntime(TargetRuntime &rt,
                                              bool outputAlreadyStopped,
                                              bool synchronousShutdown)
{
    obs_output_t *out = rt.output;
    obs_encoder_t *vEnc = rt.videoEncoder;
    obs_encoder_t *aEnc = rt.audioEncoder;
    obs_service_t *svc = rt.service;
    const bool usesHPool = rt.usesHorizontalPool;
    const bool usesVPool = rt.usesVerticalPool;
    const bool holdsVConsumer = rt.holdsVerticalConsumer;
    const MultistreamVideoOrientation activeOrient = rt.activeOrientation;

    rt.output = nullptr;
    rt.videoEncoder = nullptr;
    rt.audioEncoder = nullptr;
    rt.service = nullptr;
    rt.usesHorizontalPool = false;
    rt.usesVerticalPool = false;
    rt.holdsVerticalConsumer = false;

    if (!out) {
        rt.stopSignal.Disconnect();
        if (vEnc) obs_encoder_release(vEnc);
        if (aEnc) obs_encoder_release(aEnc);
        if (svc) obs_service_release(svc);
        if (holdsVConsumer && verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
        return;
    }

    if (outputAlreadyStopped) {
        rt.stopSignal.Disconnect();
        PendingStreamTeardown syncTd;
        syncTd.output = out;
        syncTd.videoEncoder = vEnc;
        syncTd.audioEncoder = aEnc;
        syncTd.service = svc;
        syncTd.usesHorizontalPool = usesHPool;
        syncTd.usesVerticalPool = usesVPool;
        syncTd.holdsVerticalConsumer = holdsVConsumer;
        syncTd.activeOrientation = activeOrient;
        syncTd.destroyHandles();
        if (holdsVConsumer && verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
        return;
    }

    if (synchronousShutdown) {
        PendingStreamTeardown syncTd;
        syncTd.output = out;
        syncTd.videoEncoder = vEnc;
        syncTd.audioEncoder = aEnc;
        syncTd.service = svc;
        syncTd.usesHorizontalPool = usesHPool;
        syncTd.usesVerticalPool = usesVPool;
        syncTd.holdsVerticalConsumer = holdsVConsumer;
        syncTd.activeOrientation = activeOrient;
        if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
            syncTd.stopSignal.Connect(sh, "stop", &MultistreamManager::onPendingTeardownStopped, &syncTd);
        }
        rt.stopSignal.Disconnect();
        obs_output_set_reconnect_settings(out, 0, 0);
        obs_output_force_stop(out);
        for (int k = 0;
             k < 100 && (!syncTd.stopFired.load(std::memory_order_acquire) ||
                         obs_output_active(out) ||
                         obs_output_reconnecting(out));
             ++k) {
            os_sleep_ms(20);
        }
        syncTd.destroyHandles();
        if (holdsVConsumer && verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
        return;
    }

    auto td = std::make_shared<PendingStreamTeardown>();
    td->owner = this;
    td->output = out;
    td->videoEncoder = vEnc;
    td->audioEncoder = aEnc;
    td->service = svc;
    td->usesHorizontalPool = usesHPool;
    td->usesVerticalPool = usesVPool;
    td->holdsVerticalConsumer = holdsVConsumer;
    td->activeOrientation = activeOrient;

    pendingTeardowns_.push_back(td);
    if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
        td->stopSignal.Connect(sh, "stop", &MultistreamManager::onPendingTeardownStopped, td.get());
    }
    rt.stopSignal.Disconnect();

    obs_output_set_reconnect_settings(out, 0, 0);
    obs_output_force_stop(out);
}

void MultistreamManager::onPendingTeardownStopped(void *privateData, calldata_t *)
{
    obs_inputswitcher::safeInvoke("MultistreamManager::onPendingTeardownStopped", [&]() {
        auto *rawTd = static_cast<PendingStreamTeardown *>(privateData);
        if (!rawTd) {
            return;
        }
        rawTd->stopFired.store(true, std::memory_order_release);
        QPointer<MultistreamManager> guard = rawTd->owner;
        if (!guard) {
            return;
        }
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, rawTd]() {
                if (!guard) {
                    return;
                }
                for (const auto &item : guard->pendingTeardowns_) {
                    if (item.get() == rawTd) {
                        guard->finalizePendingTeardown(item);
                        break;
                    }
                }
            },
            Qt::QueuedConnection);
    });
}

void MultistreamManager::finalizePendingTeardown(const std::shared_ptr<PendingStreamTeardown> &td)
{
    if (!td || td->finalized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const bool holdsVConsumer = td->holdsVerticalConsumer;
    td->destroyHandles();
    if (holdsVConsumer && verticalProgramManager_) {
        verticalProgramManager_->releaseVideoConsumer();
    }
    std::erase_if(pendingTeardowns_, [&](const std::shared_ptr<PendingStreamTeardown> &item) {
        return item.get() == td.get();
    });
    maybeReleaseSharedPoolEncoders();
    maybeReleaseVerticalPoolEncoders();
    blog(LOG_INFO, "[InputSwitcher] Finalized async multistream teardown cleanly");
}

void MultistreamManager::flushAllPendingTeardowns()
{
    auto remaining = std::move(pendingTeardowns_);
    pendingTeardowns_.clear();

    for (const auto &td : remaining) {
        if (!td || td->finalized.load(std::memory_order_acquire)) {
            continue;
        }
        if (td->output && !td->stopFired.load(std::memory_order_acquire)) {
            obs_output_set_reconnect_settings(td->output, 0, 0);
            obs_output_force_stop(td->output);
            for (int k = 0; k < 100 && !td->stopFired.load(std::memory_order_acquire); ++k) {
                os_sleep_ms(20);
            }
        }
        const bool holdsVConsumer = td->holdsVerticalConsumer;
        td->finalized.store(true, std::memory_order_release);
        td->destroyHandles();
        if (holdsVConsumer && verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
    }
}

void MultistreamManager::handleMainStreamStarted()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        startPendingSharedOnMainStart_ = false;
        return;
    }
    const bool startPending = startPendingSharedOnMainStart_;
    startPendingSharedOnMainStart_ = false;
    mainElapsed_.start();
    mainLastBytes_ = 0;
    mainLastBytesMs_ = 0;
    mainBitrateKbps_ = 0;
    mainDropPercent_ = 0.0;
    mainElapsedSec_ = 0;
    mainReconnecting_ = false;
    syncStatsTimer();

    for (int i = 0; i < static_cast<int>(targets_.size()); ++i) {
        const auto &cfg = targets_[static_cast<size_t>(i)];
        if ((cfg.syncWithMainStream || (startPending && cfg.encoderMode == MultistreamEncoderMode::SharedMainStream)) &&
            !isTargetActive(i)) {
            startTargetInternal(i);
        }
    }
    emit mainStreamChanged();
}

void MultistreamManager::handleMainStreamStopping()
{
    startPendingSharedOnMainStart_ = false;
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    mainElapsed_.invalidate();
    mainLastBytes_ = 0;
    mainLastBytesMs_ = 0;
    mainBitrateKbps_ = 0;
    mainDropPercent_ = 0.0;
    mainElapsedSec_ = 0;
    mainReconnecting_ = false;

    bool stoppedAny = false;
    for (int i = 0; i < static_cast<int>(targets_.size()); ++i) {
        const auto &cfg = targets_[static_cast<size_t>(i)];
        auto &rt = runtimes_[static_cast<size_t>(i)];
        if (!rt.stats.active) {
            continue;
        }
        if (cfg.syncWithMainStream || rt.activeEncoderMode == MultistreamEncoderMode::SharedMainStream) {
            rt.stats.lastError.clear();
            stopTargetInternal(i, false);
            stoppedAny = true;
        }
    }
    syncStatsTimer();
    if (stoppedAny) {
        emit targetsChanged();
        emit activeCountChanged(activeTargetCount());
    }
    emit mainStreamChanged();
}

void MultistreamManager::pollLiveStats()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    bool any = false;

    if (obs_frontend_streaming_active()) {
        any = true;
        if (!mainElapsed_.isValid()) {
            mainElapsed_.start();
            mainLastBytes_ = 0;
            mainLastBytesMs_ = 0;
        }
        const qint64 nowMs = mainElapsed_.elapsed();
        mainElapsedSec_ = nowMs / 1000;
        OBSOutputAutoRelease mainOut = obs_frontend_get_streaming_output();
        if (mainOut) {
            mainReconnecting_ = obs_output_reconnecting(mainOut);
            const int dropped = obs_output_get_frames_dropped(mainOut);
            const int totalFrames = obs_output_get_total_frames(mainOut);
            mainDropPercent_ = (totalFrames > 0)
                ? (100.0 * static_cast<double>(dropped) / static_cast<double>(totalFrames))
                : 0.0;
            const uint64_t totalBytes = obs_output_get_total_bytes(mainOut);
            if (mainLastBytesMs_ > 0 && nowMs > mainLastBytesMs_ && totalBytes >= mainLastBytes_) {
                const uint64_t deltaBytes = totalBytes - mainLastBytes_;
                const qint64 deltaMs = nowMs - mainLastBytesMs_;
                mainBitrateKbps_ = static_cast<int>((deltaBytes * 8ULL) / static_cast<uint64_t>(deltaMs));
            }
            mainLastBytes_ = totalBytes;
            mainLastBytesMs_ = nowMs;
        }
    } else {
        mainElapsed_.invalidate();
        mainLastBytes_ = 0;
        mainLastBytesMs_ = 0;
        mainBitrateKbps_ = 0;
        mainDropPercent_ = 0.0;
        mainElapsedSec_ = 0;
        mainReconnecting_ = false;
    }

    for (size_t i = 0; i < runtimes_.size(); ++i) {
        auto &rt = runtimes_[i];
        if (!rt.stats.active || !rt.output) {
            continue;
        }
        any = true;
        const qint64 nowMs = rt.elapsed.isValid() ? rt.elapsed.elapsed() : 0;
        rt.stats.elapsedSec = nowMs / 1000;
        rt.stats.reconnecting = obs_output_reconnecting(rt.output);
        rt.stats.droppedFrames = obs_output_get_frames_dropped(rt.output);
        rt.stats.totalFrames = obs_output_get_total_frames(rt.output);
        rt.stats.dropPercent = (rt.stats.totalFrames > 0)
            ? (100.0 * static_cast<double>(rt.stats.droppedFrames) / static_cast<double>(rt.stats.totalFrames))
            : 0.0;
        rt.stats.congestion = obs_output_get_congestion(rt.output);

        const uint64_t totalBytes = obs_output_get_total_bytes(rt.output);
        if (rt.lastBytesMs > 0 && nowMs > rt.lastBytesMs && totalBytes >= rt.lastBytes) {
            const uint64_t deltaBytes = totalBytes - rt.lastBytes;
            const qint64 deltaMs = nowMs - rt.lastBytesMs;
            rt.stats.bitrateKbps = static_cast<int>((deltaBytes * 8ULL) / static_cast<uint64_t>(deltaMs));
        }
        rt.lastBytes = totalBytes;
        rt.lastBytesMs = nowMs;
    }

    if (!any) {
        syncStatsTimer();
        return;
    }
    emit statsUpdated();
}

void MultistreamManager::onLicenseStateChanged()
{
    if (!shutDown_.load(std::memory_order_acquire)) {
        emit targetsChanged();
    }
}

void MultistreamManager::syncStatsTimer()
{
    if (!statsTimer_) {
        return;
    }
    if ((isAnyTargetActive() || obs_frontend_streaming_active()) &&
        !shutDown_.load(std::memory_order_acquire)) {
        if (!statsTimer_->isActive()) {
            statsTimer_->start();
        }
    } else if (statsTimer_->isActive()) {
        statsTimer_->stop();
    }
}

void MultistreamManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("MultistreamManager::onFrontendEvent", [&]() {
        auto *self = static_cast<MultistreamManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_STREAMING_STARTING:
        case OBS_FRONTEND_EVENT_PROFILE_CHANGED: {
            if (QThread::currentThread() == self->thread()) {
                emit self->mainStreamChanged();
            } else {
                QPointer<MultistreamManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard]() {
                        if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                            emit guard->mainStreamChanged();
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_STREAMING_STARTED: {
            if (QThread::currentThread() == self->thread()) {
                self->handleMainStreamStarted();
            } else {
                QPointer<MultistreamManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard]() {
                        if (guard) {
                            guard->handleMainStreamStarted();
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
        case OBS_FRONTEND_EVENT_STREAMING_STOPPED: {
            if (QThread::currentThread() == self->thread()) {
                self->handleMainStreamStopping();
            } else {
                QPointer<MultistreamManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard]() {
                        if (guard) {
                            guard->handleMainStreamStopping();
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
            self->stopVerticalTargetsSynchronously();
            break;

        case OBS_FRONTEND_EVENT_EXIT: {
            if (QThread::currentThread() == self->thread()) {
                self->shutdown();
            } else {
                QPointer<MultistreamManager> guard(self);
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
        }

        default:
            break;
        }
    });
}

void MultistreamManager::onObsOutputStopped(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("MultistreamManager::onObsOutputStopped", [&]() {
        auto *self = static_cast<MultistreamManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) || !cd) {
            return;
        }

        obs_output_t *stoppedOutput = nullptr;
        calldata_get_ptr(cd, "output", &stoppedOutput);
        if (!stoppedOutput) {
            return;
        }

        const int code = static_cast<int>(calldata_int(cd, "code"));
        const char *rawErr = obs_output_get_last_error(stoppedOutput);
        const QString errMsg = (rawErr && *rawErr)
            ? QString::fromUtf8(rawErr)
            : (code != OBS_OUTPUT_SUCCESS ? i18n::trFmt("Multistream.Err.OutputStoppedCode", code) : QString());

        QPointer<MultistreamManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, stoppedOutput, errMsg]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                for (int i = 0; i < static_cast<int>(guard->runtimes_.size()); ++i) {
                    auto &rt = guard->runtimes_[static_cast<size_t>(i)];
                    if (rt.output == stoppedOutput && !rt.starting) {
                        rt.stats.lastError = errMsg;
                        guard->stopTargetInternal(i, true, true, false);
                        break;
                    }
                }
            },
            Qt::QueuedConnection);
    });
}

void MultistreamManager::savePreferences() const
{
    QJsonObject poolObj;
    poolObj.insert(QStringLiteral("videoEncoderId"), poolConfig_.videoEncoderId);
    poolObj.insert(QStringLiteral("videoBitrateKbps"), poolConfig_.videoBitrateKbps);
    poolObj.insert(QStringLiteral("keyintSec"), poolConfig_.keyintSec);
    poolObj.insert(QStringLiteral("scaleWidth"), poolConfig_.scaleWidth);
    poolObj.insert(QStringLiteral("scaleHeight"), poolConfig_.scaleHeight);
    poolObj.insert(QStringLiteral("audioBus"), poolConfig_.audioBus);
    poolObj.insert(QStringLiteral("audioBitrateKbps"), poolConfig_.audioBitrateKbps);
    if (!poolConfig_.videoEncoderSettingsJson.isEmpty()) {
        poolObj.insert(QStringLiteral("videoEncoderSettingsJson"), poolConfig_.videoEncoderSettingsJson);
    }

    QJsonObject vPoolObj;
    vPoolObj.insert(QStringLiteral("videoEncoderId"), verticalPoolConfig_.videoEncoderId);
    vPoolObj.insert(QStringLiteral("videoBitrateKbps"), verticalPoolConfig_.videoBitrateKbps);
    vPoolObj.insert(QStringLiteral("keyintSec"), verticalPoolConfig_.keyintSec);
    vPoolObj.insert(QStringLiteral("scaleWidth"), verticalPoolConfig_.scaleWidth);
    vPoolObj.insert(QStringLiteral("scaleHeight"), verticalPoolConfig_.scaleHeight);
    vPoolObj.insert(QStringLiteral("audioBus"), verticalPoolConfig_.audioBus);
    vPoolObj.insert(QStringLiteral("audioBitrateKbps"), verticalPoolConfig_.audioBitrateKbps);
    if (!verticalPoolConfig_.videoEncoderSettingsJson.isEmpty()) {
        vPoolObj.insert(QStringLiteral("videoEncoderSettingsJson"), verticalPoolConfig_.videoEncoderSettingsJson);
    }

    QJsonArray arr;
    for (const auto &cfg : targets_) {
        QJsonObject obj;
        obj.insert(QStringLiteral("id"), cfg.id);
        obj.insert(QStringLiteral("name"), cfg.name);
        obj.insert(QStringLiteral("presetId"), cfg.presetId);
        obj.insert(QStringLiteral("serverUrl"), cfg.serverUrl);
        obj.insert(QStringLiteral("streamKey"), cfg.streamKey);
        obj.insert(QStringLiteral("syncWithMainStream"), cfg.syncWithMainStream);
        obj.insert(QStringLiteral("orientation"), static_cast<int>(cfg.orientation));
        obj.insert(QStringLiteral("encoderMode"), static_cast<int>(cfg.encoderMode));
        obj.insert(QStringLiteral("videoEncoderId"), cfg.videoEncoderId);
        obj.insert(QStringLiteral("videoBitrateKbps"), cfg.videoBitrateKbps);
        obj.insert(QStringLiteral("keyintSec"), cfg.keyintSec);
        obj.insert(QStringLiteral("scaleWidth"), cfg.scaleWidth);
        obj.insert(QStringLiteral("scaleHeight"), cfg.scaleHeight);
        obj.insert(QStringLiteral("audioBus"), cfg.audioBus);
        obj.insert(QStringLiteral("audioBitrateKbps"), cfg.audioBitrateKbps);
        obj.insert(QStringLiteral("autoReconnect"), cfg.autoReconnect);
        obj.insert(QStringLiteral("retrySec"), cfg.retrySec);
        if (!cfg.videoEncoderSettingsJson.isEmpty()) {
            obj.insert(QStringLiteral("videoEncoderSettingsJson"), cfg.videoEncoderSettingsJson);
        }
        arr.append(obj);
    }

    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("pool"), poolObj);
    root.insert(QStringLiteral("verticalPool"), vPoolObj);
    root.insert(QStringLiteral("targets"), arr);

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kSettingsKey),
                      QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact)));
}

void MultistreamManager::loadPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString json = settings.value(QString::fromLatin1(kSettingsKey)).toString();
    if (json.trimmed().isEmpty()) {
        return;
    }

    QJsonParseError err;
    const QJsonDocument doc = obs_inputswitcher::parseQtJsonBounded(
        json.toUtf8(), kMaxConfigJsonBytes, &err);
    if (!doc.isObject()) {
        if (!err.errorString().isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid saved multistream config: %s",
                 err.errorString().toUtf8().constData());
        }
        return;
    }

    const QJsonObject root = doc.object();
    if (root.value(QStringLiteral("pool")).isObject()) {
        const QJsonObject p = root.value(QStringLiteral("pool")).toObject();
        poolConfig_.videoEncoderId = p.value(QStringLiteral("videoEncoderId")).toString(QStringLiteral("auto"));
        poolConfig_.videoBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
            p.value(QStringLiteral("videoBitrateKbps")).toInteger(6000), 500, 50000);
        poolConfig_.keyintSec = obs_inputswitcher::safeClampInt64ToInt(
            p.value(QStringLiteral("keyintSec")).toInteger(2), 1, 10);
        poolConfig_.scaleWidth = obs_inputswitcher::safeClampInt64ToInt(
            p.value(QStringLiteral("scaleWidth")).toInteger(0), 0, 7680);
        poolConfig_.scaleHeight = obs_inputswitcher::safeClampInt64ToInt(
            p.value(QStringLiteral("scaleHeight")).toInteger(0), 0, 4320);
        poolConfig_.audioBus = obs_inputswitcher::safeClampInt64ToInt(
            p.value(QStringLiteral("audioBus")).toInteger(0), 0, kAudioBusCount - 1);
        poolConfig_.audioBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
            p.value(QStringLiteral("audioBitrateKbps")).toInteger(192), 64, 320);
        poolConfig_.videoEncoderSettingsJson = p.value(QStringLiteral("videoEncoderSettingsJson")).toString();
        sanitizePoolConfig(poolConfig_);
    }

    if (root.value(QStringLiteral("verticalPool")).isObject()) {
        const QJsonObject vp = root.value(QStringLiteral("verticalPool")).toObject();
        verticalPoolConfig_.videoEncoderId = vp.value(QStringLiteral("videoEncoderId")).toString(QStringLiteral("auto"));
        verticalPoolConfig_.videoBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
            vp.value(QStringLiteral("videoBitrateKbps")).toInteger(4500), 500, 50000);
        verticalPoolConfig_.keyintSec = obs_inputswitcher::safeClampInt64ToInt(
            vp.value(QStringLiteral("keyintSec")).toInteger(2), 1, 10);
        verticalPoolConfig_.scaleWidth = obs_inputswitcher::safeClampInt64ToInt(
            vp.value(QStringLiteral("scaleWidth")).toInteger(0), 0, 7680);
        verticalPoolConfig_.scaleHeight = obs_inputswitcher::safeClampInt64ToInt(
            vp.value(QStringLiteral("scaleHeight")).toInteger(0), 0, 4320);
        verticalPoolConfig_.audioBus = obs_inputswitcher::safeClampInt64ToInt(
            vp.value(QStringLiteral("audioBus")).toInteger(0), 0, kAudioBusCount - 1);
        verticalPoolConfig_.audioBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
            vp.value(QStringLiteral("audioBitrateKbps")).toInteger(192), 64, 320);
        verticalPoolConfig_.videoEncoderSettingsJson = vp.value(QStringLiteral("videoEncoderSettingsJson")).toString();
        sanitizePoolConfig(verticalPoolConfig_);
    }

    targets_.clear();
    runtimes_.clear();
    const QJsonArray arr = root.value(QStringLiteral("targets")).toArray();
    for (int i = 0; i < arr.size() && static_cast<int>(targets_.size()) < kMaxTargets; ++i) {
        if (!arr.at(i).isObject()) {
            continue;
        }
        const QJsonObject obj = arr.at(i).toObject();
        MultistreamTargetConfig cfg;
        cfg.id = obj.value(QStringLiteral("id")).toString();
        cfg.name = obj.value(QStringLiteral("name")).toString();
        cfg.presetId = obj.value(QStringLiteral("presetId")).toString(QStringLiteral("custom_rtmp"));
        cfg.serverUrl = obj.value(QStringLiteral("serverUrl")).toString();
        cfg.streamKey = obj.value(QStringLiteral("streamKey")).toString();
        cfg.syncWithMainStream = obj.value(QStringLiteral("syncWithMainStream")).toBool(true);
        cfg.orientation = obs_inputswitcher::safeEnumFromInt(
            obj.value(QStringLiteral("orientation")).toInteger(0),
            MultistreamVideoOrientation::Horizontal,
            MultistreamVideoOrientation::Vertical,
            MultistreamVideoOrientation::Horizontal);
        cfg.encoderMode = obs_inputswitcher::safeEnumFromInt(
            obj.value(QStringLiteral("encoderMode")).toInteger(1),
            MultistreamEncoderMode::SharedMainStream,
            MultistreamEncoderMode::Independent,
            MultistreamEncoderMode::SharedMultistreamPool);
        cfg.videoEncoderId = obj.value(QStringLiteral("videoEncoderId")).toString(QStringLiteral("auto"));
        cfg.videoBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("videoBitrateKbps")).toInteger(6000), 500, 50000);
        cfg.keyintSec = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("keyintSec")).toInteger(2), 1, 10);
        cfg.scaleWidth = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("scaleWidth")).toInteger(0), 0, 7680);
        cfg.scaleHeight = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("scaleHeight")).toInteger(0), 0, 4320);
        cfg.audioBus = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("audioBus")).toInteger(0), 0, kAudioBusCount - 1);
        cfg.audioBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("audioBitrateKbps")).toInteger(192), 64, 320);
        cfg.autoReconnect = obj.value(QStringLiteral("autoReconnect")).toBool(true);
        cfg.retrySec = obs_inputswitcher::safeClampInt64ToInt(
            obj.value(QStringLiteral("retrySec")).toInteger(5), 2, 60);
        cfg.videoEncoderSettingsJson = obj.value(QStringLiteral("videoEncoderSettingsJson")).toString();
        sanitizeTargetConfig(cfg, i);
        targets_.push_back(std::move(cfg));
        runtimes_.emplace_back();
    }
}
