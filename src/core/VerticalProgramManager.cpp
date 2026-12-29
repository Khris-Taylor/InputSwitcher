#include "core/VerticalProgramManager.hpp"
#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/MultistreamManager.hpp"
#include "core/ObsCompat.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"

#include <graphics/graphics.h>
#include <graphics/matrix4.h>
#include <util/base.h>
#include <util/platform.h>

#include <QColor>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace i18n = obs_inputswitcher::i18n;

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kSaveKey = "inputswitcher_vertical_v1";
constexpr const char *kSettingsKeyPrefix = "verticalProgramV1/";
constexpr uint64_t kCaptureIntervalNs = 33333333ULL; // ~30 fps preview capture
constexpr int kMaxEncoderSettingsBytes = 32768; // 32 KiB
constexpr int kAudioBusCount = 6; // M, A, B, C, D, E

int makeEvenDimension(int val, int minVal, int maxVal)
{
    int clamped = std::clamp(val, minVal, maxVal);
    if ((clamped & 1) != 0) {
        clamped = (clamped < maxVal) ? (clamped + 1) : (clamped - 1);
    }
    return clamped;
}

QString sanitizeRecordPrefix(const QString &raw)
{
    QString out;
    out.reserve(raw.size());
    for (const QChar ch : raw) {
        if (ch.unicode() < 32 ||
            ch == QLatin1Char('/') || ch == QLatin1Char('\\') ||
            ch == QLatin1Char('<') || ch == QLatin1Char('>') ||
            ch == QLatin1Char(':') || ch == QLatin1Char('"') ||
            ch == QLatin1Char('|') || ch == QLatin1Char('?') ||
            ch == QLatin1Char('*')) {
            continue;
        }
        out.append(ch);
    }
    out.replace(QStringLiteral(".."), QString());
    out = out.trimmed();
    if (out.size() > 64) {
        out.truncate(64);
    }
    if (out.isEmpty()) {
        return QStringLiteral("Vertical_");
    }
    return out;
}

VerticalRecordConfig clampRecordConfig(const VerticalRecordConfig &in)
{
    VerticalRecordConfig out = in;
    out.format = obs_inputswitcher::safeEnumFromInt(
        static_cast<int>(out.format),
        VerticalRecordFormat::HybridMp4,
        VerticalRecordFormat::Mp4,
        VerticalRecordFormat::HybridMp4);
    out.outputDirectory = out.outputDirectory.trimmed();
    out.filenamePrefix = sanitizeRecordPrefix(out.filenamePrefix);
    out.encoderMode = obs_inputswitcher::safeEnumFromInt(
        static_cast<int>(out.encoderMode),
        VerticalRecordEncoderMode::Dedicated,
        VerticalRecordEncoderMode::SharedVerticalStreamPool,
        VerticalRecordEncoderMode::Dedicated);
    const QString enc = out.videoEncoderId.trimmed();
    out.videoEncoderId = enc.isEmpty() ? QStringLiteral("auto") : enc;
    out.videoBitrateKbps = std::clamp(out.videoBitrateKbps, 500, 50000);
    out.keyintSec = std::clamp(out.keyintSec, 1, 10);
    if (out.scaleWidth > 0 && out.scaleHeight > 0) {
        out.scaleWidth = makeEvenDimension(out.scaleWidth, 160, 4320);
        out.scaleHeight = makeEvenDimension(out.scaleHeight, 160, 4320);
    } else {
        out.scaleWidth = 0;
        out.scaleHeight = 0;
    }
    out.audioBus = std::clamp(out.audioBus, 0, kAudioBusCount - 1);
    out.audioBitrateKbps = std::clamp(out.audioBitrateKbps, 64, 320);
    if (out.videoEncoderId == QLatin1String("auto") ||
        out.videoEncoderSettingsJson.toUtf8().size() > kMaxEncoderSettingsBytes) {
        out.videoEncoderSettingsJson.clear();
    } else {
        out.videoEncoderSettingsJson = out.videoEncoderSettingsJson.trimmed();
    }
    out.dskMask = static_cast<uint8_t>(out.dskMask & VerticalProgramManager::kAllDskMask);
    return out;
}

QJsonObject recordConfigToJson(const VerticalRecordConfig &rc)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("format"), static_cast<int>(rc.format));
    obj.insert(QStringLiteral("outputDirectory"), rc.outputDirectory);
    obj.insert(QStringLiteral("filenamePrefix"), rc.filenamePrefix);
    obj.insert(QStringLiteral("syncWithMainRecording"), rc.syncWithMainRecording);
    obj.insert(QStringLiteral("encoderMode"), static_cast<int>(rc.encoderMode));
    obj.insert(QStringLiteral("videoEncoderId"), rc.videoEncoderId);
    obj.insert(QStringLiteral("videoBitrateKbps"), rc.videoBitrateKbps);
    obj.insert(QStringLiteral("keyintSec"), rc.keyintSec);
    obj.insert(QStringLiteral("scaleWidth"), rc.scaleWidth);
    obj.insert(QStringLiteral("scaleHeight"), rc.scaleHeight);
    obj.insert(QStringLiteral("audioBus"), rc.audioBus);
    obj.insert(QStringLiteral("audioBitrateKbps"), rc.audioBitrateKbps);
    if (!rc.videoEncoderSettingsJson.isEmpty()) {
        obj.insert(QStringLiteral("videoEncoderSettingsJson"), rc.videoEncoderSettingsJson);
    }
    obj.insert(QStringLiteral("dskMask"), static_cast<int>(rc.dskMask & VerticalProgramManager::kAllDskMask));
    obj.insert(QStringLiteral("includeOverlay"), rc.includeOverlay);
    return obj;
}

VerticalRecordConfig recordConfigFromJson(const QJsonObject &obj)
{
    VerticalRecordConfig rc;
    rc.format = obs_inputswitcher::safeEnumFromInt(
        obj.value(QStringLiteral("format")).toInteger(0),
        VerticalRecordFormat::HybridMp4,
        VerticalRecordFormat::Mp4,
        VerticalRecordFormat::HybridMp4);
    rc.outputDirectory = obj.value(QStringLiteral("outputDirectory")).toString();
    rc.filenamePrefix = obj.value(QStringLiteral("filenamePrefix")).toString(QStringLiteral("Vertical_"));
    rc.syncWithMainRecording = obj.value(QStringLiteral("syncWithMainRecording")).toBool(false);
    rc.encoderMode = obs_inputswitcher::safeEnumFromInt(
        obj.value(QStringLiteral("encoderMode")).toInteger(0),
        VerticalRecordEncoderMode::Dedicated,
        VerticalRecordEncoderMode::SharedVerticalStreamPool,
        VerticalRecordEncoderMode::Dedicated);
    rc.videoEncoderId = obj.value(QStringLiteral("videoEncoderId")).toString(QStringLiteral("auto"));
    rc.videoBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("videoBitrateKbps")).toInteger(8000), 500, 50000);
    rc.keyintSec = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("keyintSec")).toInteger(2), 1, 10);
    rc.scaleWidth = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("scaleWidth")).toInteger(0), 0, 4320);
    rc.scaleHeight = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("scaleHeight")).toInteger(0), 0, 4320);
    rc.audioBus = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("audioBus")).toInteger(0), 0, kAudioBusCount - 1);
    rc.audioBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("audioBitrateKbps")).toInteger(192), 64, 320);
    rc.videoEncoderSettingsJson = obj.value(QStringLiteral("videoEncoderSettingsJson")).toString();
    if (obj.contains(QStringLiteral("dskMask"))) {
        rc.dskMask = static_cast<uint8_t>(
            obs_inputswitcher::safeClampInt64ToInt(obj.value(QStringLiteral("dskMask")).toInteger(0x0F), 0, 0x0F));
    } else {
        rc.dskMask = VerticalProgramManager::kAllDskMask;
    }
    rc.includeOverlay = obj.value(QStringLiteral("includeOverlay")).toBool(true);
    return clampRecordConfig(rc);
}

const char *resolveRecordOutputId(VerticalRecordFormat format)
{
    if (format == VerticalRecordFormat::HybridMp4 && obs_get_output_flags("mp4_output") != 0) {
        return "mp4_output";
    }
    return "ffmpeg_muxer";
}

QString recordExtensionForFormat(VerticalRecordFormat format)
{
    return (format == VerticalRecordFormat::Mkv) ? QStringLiteral("mkv") : QStringLiteral("mp4");
}

QString resolveAacAudioEncoderId()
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

obs_encoder_t *createVerticalRecVideoEncoder(const QString &vEncId,
                                             video_t *videoOutput,
                                             const VerticalRecordConfig &cfg,
                                             int attempt)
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
    obs_data_set_int(vSettings, "bitrate", std::clamp(cfg.videoBitrateKbps, 500, 50000));
    obs_data_set_int(vSettings, "keyint_sec", std::clamp(cfg.keyintSec, 1, 10));
    if (vEncId == QLatin1String("obs_x264")) {
        obs_data_set_string(vSettings, "preset", "veryfast");
    }
    if (vEncId == cfg.videoEncoderId) {
        const QByteArray customUtf8 = cfg.videoEncoderSettingsJson.trimmed().toUtf8();
        if (!customUtf8.isEmpty() && customUtf8.size() <= kMaxEncoderSettingsBytes) {
            OBSDataAutoRelease overlay = obs_data_create_from_json(customUtf8.constData());
            if (overlay) {
                obs_data_apply(vSettings, overlay);
            }
        }
    }

    const QByteArray nameUtf8 = QStringLiteral("inputswitcher_vrec_v_%1").arg(attempt).toUtf8();
    obs_encoder_t *vEnc = obs_video_encoder_create(idUtf8.constData(), nameUtf8.constData(), vSettings, nullptr);
    if (!vEnc) {
        return nullptr;
    }
    obs_encoder_set_video(vEnc, videoOutput);
    if (cfg.scaleWidth > 0 && cfg.scaleHeight > 0) {
        obs_encoder_set_scaled_size(
            vEnc,
            static_cast<uint32_t>(cfg.scaleWidth),
            static_cast<uint32_t>(cfg.scaleHeight));
    }
    return vEnc;
}

obs_encoder_t *createVerticalRecAudioEncoder(const QString &aEncId,
                                             int audioBitrateKbps,
                                             size_t busIdx,
                                             int attempt)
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
    const QByteArray nameUtf8 = QStringLiteral("inputswitcher_vrec_a_%1").arg(attempt).toUtf8();
    obs_encoder_t *aEnc = obs_audio_encoder_create(
        idUtf8.constData(), nameUtf8.constData(), aSettings, busIdx, nullptr);
    if (!aEnc) {
        return nullptr;
    }
    obs_encoder_set_audio(aEnc, obs_get_audio());
    return aEnc;
}

QStringList candidateRecordVideoEncoderList(VerticalRecordFormat format, const QString &preferredId)
{
    QStringList candidates;
    const auto opts = VerticalProgramManager::availableRecordVideoEncoders(format);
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

bool checkVerticalEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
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

bool s_earlySaveRegistered = false;
QPointer<VerticalProgramManager> s_activeManager;
QByteArray s_pendingVerticalLoadedJson;

QString currentCollectionHashKey()
{
    char *raw = obs_frontend_get_current_scene_collection();
    const QString name = raw ? QString::fromUtf8(raw) : QStringLiteral("default");
    if (raw) {
        bfree(raw);
    }
    return obs_inputswitcher::hashCollectionKeySha256(name);
}

uint32_t hexToObsColorAbgr(const QString &hex, uint8_t alpha = 255)
{
    QColor c(obs_inputswitcher::isValidHexColor(hex) ? hex : QStringLiteral("#000000"));
    if (!c.isValid()) {
        c = Qt::black;
    }
    const uint32_t r = static_cast<uint32_t>(c.red()) & 0xFFu;
    const uint32_t g = static_cast<uint32_t>(c.green()) & 0xFFu;
    const uint32_t b = static_cast<uint32_t>(c.blue()) & 0xFFu;
    const uint32_t a = static_cast<uint32_t>(alpha) & 0xFFu;
    return (a << 24) | (b << 16) | (g << 8) | r;
}

void clampCropPair(float &a, float &b)
{
    a = obs_inputswitcher::safeFiniteClamp(a, 0.0f, 0.45f, 0.0f);
    b = obs_inputswitcher::safeFiniteClamp(b, 0.0f, 0.45f, 0.0f);
    if (a + b > 0.90f) {
        const float excess = (a + b) - 0.90f;
        a = std::max(0.0f, a - excess * 0.5f);
        b = std::max(0.0f, b - excess * 0.5f);
    }
}

VerticalOverlayTransform clampOverlayTransform(const VerticalOverlayTransform &in)
{
    VerticalOverlayTransform out = in;
    out.posX = obs_inputswitcher::safeFiniteClamp(out.posX, -1.0f, 2.0f, 0.5f);
    out.posY = obs_inputswitcher::safeFiniteClamp(out.posY, -1.0f, 2.0f, 0.5f);
    out.scale = obs_inputswitcher::safeFiniteClamp(out.scale, 0.10f, 4.0f, 1.0f);
    clampCropPair(out.cropLeft, out.cropRight);
    clampCropPair(out.cropTop, out.cropBottom);
    return out;
}

VerticalFramingConfig clampFraming(const VerticalFramingConfig &in)
{
    VerticalFramingConfig out = in;
    out.panX = obs_inputswitcher::safeFiniteClamp(out.panX, -100.0f, 100.0f, 0.0f);
    out.panY = obs_inputswitcher::safeFiniteClamp(out.panY, -100.0f, 100.0f, 0.0f);
    out.zoom = obs_inputswitcher::safeFiniteClamp(out.zoom, 0.25f, 3.0f, 1.0f);
    if (!obs_inputswitcher::isValidHexColor(out.bgColorHex)) {
        out.bgColorHex = QStringLiteral("#000000");
    }
    out.posX = obs_inputswitcher::safeFiniteClamp(out.posX, -1.0f, 2.0f, 0.5f);
    out.posY = obs_inputswitcher::safeFiniteClamp(out.posY, -1.0f, 2.0f, 0.5f);
    clampCropPair(out.cropLeft, out.cropRight);
    clampCropPair(out.cropTop, out.cropBottom);
    return out;
}

QJsonObject overlayTransformToJson(const VerticalOverlayTransform &tr)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("custom"), tr.custom);
    obj.insert(QStringLiteral("posX"), static_cast<double>(tr.posX));
    obj.insert(QStringLiteral("posY"), static_cast<double>(tr.posY));
    obj.insert(QStringLiteral("scale"), static_cast<double>(tr.scale));
    obj.insert(QStringLiteral("cropL"), static_cast<double>(tr.cropLeft));
    obj.insert(QStringLiteral("cropR"), static_cast<double>(tr.cropRight));
    obj.insert(QStringLiteral("cropT"), static_cast<double>(tr.cropTop));
    obj.insert(QStringLiteral("cropB"), static_cast<double>(tr.cropBottom));
    return obj;
}

VerticalOverlayTransform overlayTransformFromJson(const QJsonObject &obj)
{
    VerticalOverlayTransform tr;
    tr.custom = obj.value(QStringLiteral("custom")).toBool(false);
    tr.posX = static_cast<float>(obj.value(QStringLiteral("posX")).toDouble(0.5));
    tr.posY = static_cast<float>(obj.value(QStringLiteral("posY")).toDouble(0.5));
    tr.scale = static_cast<float>(obj.value(QStringLiteral("scale")).toDouble(1.0));
    tr.cropLeft = static_cast<float>(obj.value(QStringLiteral("cropL")).toDouble(0.0));
    tr.cropRight = static_cast<float>(obj.value(QStringLiteral("cropR")).toDouble(0.0));
    tr.cropTop = static_cast<float>(obj.value(QStringLiteral("cropT")).toDouble(0.0));
    tr.cropBottom = static_cast<float>(obj.value(QStringLiteral("cropB")).toDouble(0.0));
    return clampOverlayTransform(tr);
}

QJsonObject framingToJson(const VerticalFramingConfig &f)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("mode"), static_cast<int>(f.mode));
    obj.insert(QStringLiteral("panX"), static_cast<double>(f.panX));
    obj.insert(QStringLiteral("panY"), static_cast<double>(f.panY));
    obj.insert(QStringLiteral("zoom"), static_cast<double>(f.zoom));
    obj.insert(QStringLiteral("bgColor"), f.bgColorHex);
    obj.insert(QStringLiteral("freePos"), f.freePosition);
    obj.insert(QStringLiteral("posX"), static_cast<double>(f.posX));
    obj.insert(QStringLiteral("posY"), static_cast<double>(f.posY));
    obj.insert(QStringLiteral("cropL"), static_cast<double>(f.cropLeft));
    obj.insert(QStringLiteral("cropR"), static_cast<double>(f.cropRight));
    obj.insert(QStringLiteral("cropT"), static_cast<double>(f.cropTop));
    obj.insert(QStringLiteral("cropB"), static_cast<double>(f.cropBottom));
    return obj;
}

VerticalFramingConfig framingFromJson(const QJsonObject &obj)
{
    VerticalFramingConfig f;
    f.mode = obs_inputswitcher::safeEnumFromInt(
        obj.value(QStringLiteral("mode")).toInteger(0),
        VerticalFramingMode::CropFill,
        VerticalFramingMode::FitSolid,
        VerticalFramingMode::CropFill);
    f.panX = static_cast<float>(obj.value(QStringLiteral("panX")).toDouble(0.0));
    f.panY = static_cast<float>(obj.value(QStringLiteral("panY")).toDouble(0.0));
    f.zoom = static_cast<float>(obj.value(QStringLiteral("zoom")).toDouble(1.0));
    f.bgColorHex = obj.value(QStringLiteral("bgColor")).toString(QStringLiteral("#000000"));
    f.freePosition = obj.value(QStringLiteral("freePos")).toBool(false);
    f.posX = static_cast<float>(obj.value(QStringLiteral("posX")).toDouble(0.5));
    f.posY = static_cast<float>(obj.value(QStringLiteral("posY")).toDouble(0.5));
    f.cropLeft = static_cast<float>(obj.value(QStringLiteral("cropL")).toDouble(0.0));
    f.cropRight = static_cast<float>(obj.value(QStringLiteral("cropR")).toDouble(0.0));
    f.cropTop = static_cast<float>(obj.value(QStringLiteral("cropT")).toDouble(0.0));
    f.cropBottom = static_cast<float>(obj.value(QStringLiteral("cropB")).toDouble(0.0));
    return clampFraming(f);
}

QByteArray serializeConfigToJson(const VerticalProgramConfig &cfg)
{
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("width"), cfg.width);
    root.insert(QStringLiteral("height"), cfg.height);
    root.insert(QStringLiteral("sourceMode"), static_cast<int>(cfg.sourceMode));
    root.insert(QStringLiteral("fixedInputName"), cfg.fixedInputName);
    root.insert(QStringLiteral("globalFraming"), framingToJson(cfg.globalFraming));
    root.insert(QStringLiteral("safeZone"), static_cast<int>(cfg.safeZone));
    root.insert(QStringLiteral("overlayScene"), cfg.independentOverlaySceneName);
    root.insert(QStringLiteral("overlayActive"), cfg.independentOverlayActive);
    root.insert(QStringLiteral("overlayTransform"), overlayTransformToJson(cfg.independentOverlayTransform));

    QJsonArray dskArr;
    for (int i = 0; i < VerticalProgramManager::kDskCount; ++i) {
        QJsonObject d;
        const auto &slot = cfg.dskSlots[static_cast<size_t>(i)];
        d.insert(QStringLiteral("mode"), static_cast<int>(slot.mode));
        d.insert(QStringLiteral("linkedScene"), slot.linkedSceneName);
        d.insert(QStringLiteral("transform"), overlayTransformToJson(slot.transform));
        dskArr.append(d);
    }
    root.insert(QStringLiteral("dskSlots"), dskArr);

    QJsonObject ovObj;
    for (auto it = cfg.inputOverrides.constBegin(); it != cfg.inputOverrides.constEnd(); ++it) {
        QJsonObject entry;
        entry.insert(QStringLiteral("enabled"), it.value().enabled);
        entry.insert(QStringLiteral("framing"), framingToJson(it.value().framing));
        entry.insert(QStringLiteral("alternateScene"), it.value().alternateSceneName);
        ovObj.insert(it.key(), entry);
    }
    root.insert(QStringLiteral("inputOverrides"), ovObj);
    root.insert(QStringLiteral("recording"), recordConfigToJson(cfg.recordConfig));

    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

bool deserializeConfigFromJson(const QByteArray &jsonBytes, VerticalProgramConfig &out)
{
    const QJsonDocument doc = obs_inputswitcher::parseQtJsonBounded(
        jsonBytes, obs_inputswitcher::kMaxSceneCollectionJsonBytes);
    if (!doc.isObject()) {
        return false;
    }
    const QJsonObject root = doc.object();
    if (root.isEmpty()) {
        return false;
    }

    VerticalProgramConfig cfg;
    cfg.width = makeEvenDimension(
        obs_inputswitcher::safeClampInt64ToInt(root.value(QStringLiteral("width")).toInteger(1080), 360, 2160),
        VerticalProgramManager::kMinWidth,
        VerticalProgramManager::kMaxWidth);
    cfg.height = makeEvenDimension(
        obs_inputswitcher::safeClampInt64ToInt(root.value(QStringLiteral("height")).toInteger(1920), 640, 3840),
        VerticalProgramManager::kMinHeight,
        VerticalProgramManager::kMaxHeight);
    cfg.sourceMode = obs_inputswitcher::safeEnumFromInt(
        root.value(QStringLiteral("sourceMode")).toInteger(0),
        VerticalSourceMode::FollowProgram,
        VerticalSourceMode::FixedInput,
        VerticalSourceMode::FollowProgram);
    cfg.fixedInputName = root.value(QStringLiteral("fixedInputName")).toString();
    if (root.value(QStringLiteral("globalFraming")).isObject()) {
        cfg.globalFraming = framingFromJson(root.value(QStringLiteral("globalFraming")).toObject());
    }
    cfg.safeZone = obs_inputswitcher::safeEnumFromInt(
        root.value(QStringLiteral("safeZone")).toInteger(0),
        VerticalSafeZonePreset::Off,
        VerticalSafeZonePreset::GridCenter,
        VerticalSafeZonePreset::Off);
    cfg.independentOverlaySceneName = root.value(QStringLiteral("overlayScene")).toString();
    cfg.independentOverlayActive = root.value(QStringLiteral("overlayActive")).toBool(false);
    if (root.value(QStringLiteral("overlayTransform")).isObject()) {
        cfg.independentOverlayTransform = overlayTransformFromJson(
            root.value(QStringLiteral("overlayTransform")).toObject());
    }

    if (root.value(QStringLiteral("dskSlots")).isArray()) {
        const QJsonArray arr = root.value(QStringLiteral("dskSlots")).toArray();
        for (int i = 0; i < VerticalProgramManager::kDskCount && i < arr.size(); ++i) {
            if (!arr.at(i).isObject()) {
                continue;
            }
            const QJsonObject d = arr.at(i).toObject();
            VerticalDskSlotConfig dc;
            dc.mode = obs_inputswitcher::safeEnumFromInt(
                d.value(QStringLiteral("mode")).toInteger(0),
                VerticalDskMode::Disabled,
                VerticalDskMode::LinkedVerticalInput,
                VerticalDskMode::Disabled);
            dc.linkedSceneName = d.value(QStringLiteral("linkedScene")).toString();
            if (d.value(QStringLiteral("transform")).isObject()) {
                dc.transform = overlayTransformFromJson(d.value(QStringLiteral("transform")).toObject());
            }
            cfg.dskSlots[static_cast<size_t>(i)] = dc;
        }
    }

    if (root.value(QStringLiteral("inputOverrides")).isObject()) {
        const QJsonObject ovObj = root.value(QStringLiteral("inputOverrides")).toObject();
        int count = 0;
        for (auto it = ovObj.constBegin(); it != ovObj.constEnd(); ++it) {
            if (++count > obs_inputswitcher::kMaxCollectionItems) {
                break;
            }
            if (!it.value().isObject()) {
                continue;
            }
            const QJsonObject entry = it.value().toObject();
            VerticalInputOverride ov;
            ov.enabled = entry.value(QStringLiteral("enabled")).toBool(false);
            if (entry.value(QStringLiteral("framing")).isObject()) {
                ov.framing = framingFromJson(entry.value(QStringLiteral("framing")).toObject());
            }
            ov.alternateSceneName = entry.value(QStringLiteral("alternateScene")).toString();
            cfg.inputOverrides.insert(it.key(), ov);
        }
    }

    if (root.value(QStringLiteral("recording")).isObject()) {
        cfg.recordConfig = recordConfigFromJson(root.value(QStringLiteral("recording")).toObject());
    }

    out = std::move(cfg);
    return true;
}

} // namespace

struct VerticalProgramManager::PreviewRenderState {
    std::mutex canvasMutex;
    obs_canvas_t *canvas = nullptr;

    std::atomic<bool> alive{true};
    std::atomic<bool> visible{false};
    std::atomic<bool> framePending{false};

    std::mutex ownerMutex;
    VerticalProgramManager *owner = nullptr;

    std::mutex imageMutex;
    QImage latestFrame;
    QImage renderBuf;

    gs_texrender_t *texrender = nullptr;
    gs_stagesurf_t *stages[2] = {nullptr, nullptr};
    bool stageReady[2] = {false, false};
    uint32_t stageW = 0;
    uint32_t stageH = 0;
    int writeIdx = 0;
    uint64_t lastCaptureNs = 0;
};

namespace {

void destroyPreviewGraphics(VerticalProgramManager::PreviewRenderState &state)
{
    for (int i = 0; i < 2; ++i) {
        if (state.stages[i]) {
            gs_stagesurface_destroy(state.stages[i]);
            state.stages[i] = nullptr;
        }
        state.stageReady[i] = false;
    }
    state.stageW = 0;
    state.stageH = 0;
    if (state.texrender) {
        gs_texrender_destroy(state.texrender);
        state.texrender = nullptr;
    }
}

class VerticalPreviewRenderHub {
public:
    static VerticalPreviewRenderHub &instance()
    {
        static VerticalPreviewRenderHub hub;
        return hub;
    }

    void setState(const std::shared_ptr<VerticalProgramManager::PreviewRenderState> &state)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (exiting_) {
            return;
        }
        state_ = state;
        if (state_ && !callbackRegistered_) {
            obs_add_main_render_callback(&VerticalPreviewRenderHub::onMainRender, this);
            callbackRegistered_ = true;
        }
    }

    void clearState(const std::shared_ptr<VerticalProgramManager::PreviewRenderState> &state)
    {
        bool needGraphicsFree = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (state_ == state) {
                state_.reset();
                needGraphicsFree = (state != nullptr);
            }
        }
        if (needGraphicsFree && obs_get_video() != nullptr) {
            obs_enter_graphics();
            destroyPreviewGraphics(*state);
            obs_leave_graphics();
        }
    }

    void shutdown()
    {
        std::shared_ptr<VerticalProgramManager::PreviewRenderState> st;
        bool needRemove = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            exiting_ = true;
            st.swap(state_);
            needRemove = callbackRegistered_;
            callbackRegistered_ = false;
        }
        if (needRemove) {
            obs_remove_main_render_callback(&VerticalPreviewRenderHub::onMainRender, this);
        }
        if (st && obs_get_video() != nullptr) {
            obs_enter_graphics();
            destroyPreviewGraphics(*st);
            obs_leave_graphics();
        }
    }

private:
    VerticalPreviewRenderHub() = default;
    ~VerticalPreviewRenderHub() = default;

    static void onMainRender(void *param, uint32_t, uint32_t)
    {
        obs_inputswitcher::safeInvokeNoLog([param]() {
            auto *self = static_cast<VerticalPreviewRenderHub *>(param);
            if (!self) {
                return;
            }
            std::shared_ptr<VerticalProgramManager::PreviewRenderState> st;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                st = self->state_;
            }
            if (!st || !st->alive.load(std::memory_order_acquire) ||
                !st->visible.load(std::memory_order_relaxed)) {
                return;
            }

            const uint64_t nowNs = os_gettime_ns();
            if (st->lastCaptureNs != 0 && (nowNs - st->lastCaptureNs) < kCaptureIntervalNs) {
                return;
            }

            obs_canvas_t *canvas = nullptr;
            {
                std::lock_guard<std::mutex> lock(st->canvasMutex);
                if (st->canvas) {
                    canvas = obs_canvas_get_ref(st->canvas);
                }
            }
            if (!canvas) {
                return;
            }

            struct obs_video_info ovi {};
            if (!obs_canvas_get_video_info(canvas, &ovi) || ovi.base_width == 0 || ovi.base_height == 0) {
                obs_canvas_release(canvas);
                return;
            }

            const uint32_t capW = static_cast<uint32_t>(VerticalProgramManager::kPreviewWidth);
            const uint32_t capH = static_cast<uint32_t>(VerticalProgramManager::kPreviewHeight);

            if (!st->texrender) {
                st->texrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
            }
            if (!st->texrender) {
                obs_canvas_release(canvas);
                return;
            }
            if (st->stageW != capW || st->stageH != capH || !st->stages[0] || !st->stages[1]) {
                for (int i = 0; i < 2; ++i) {
                    if (st->stages[i]) {
                        gs_stagesurface_destroy(st->stages[i]);
                    }
                    st->stages[i] = gs_stagesurface_create(capW, capH, GS_BGRA);
                    st->stageReady[i] = false;
                }
                st->stageW = capW;
                st->stageH = capH;
            }
            if (!st->stages[0] || !st->stages[1]) {
                obs_canvas_release(canvas);
                return;
            }

            st->lastCaptureNs = nowNs;

            const int curIdx = st->writeIdx & 1;
            const int prevIdx = (curIdx + 1) & 1;

            gs_texrender_reset(st->texrender);
            if (gs_texrender_begin(st->texrender, capW, capH)) {
                struct vec4 bg{};
                vec4_set(&bg, 0.0f, 0.0f, 0.0f, 1.0f);
                gs_clear(GS_CLEAR_COLOR, &bg, 0.0f, 0);
                gs_ortho(0.0f, static_cast<float>(ovi.base_width),
                         0.0f, static_cast<float>(ovi.base_height),
                         -100.0f, 100.0f);
                obs_canvas_render(canvas);
                gs_texrender_end(st->texrender);

                if (gs_texture_t *tex = gs_texrender_get_texture(st->texrender)) {
                    gs_stage_texture(st->stages[curIdx], tex);
                    st->stageReady[curIdx] = true;
                }
            }

            obs_canvas_release(canvas);

            if (st->stageReady[prevIdx]) {
                uint8_t *data = nullptr;
                uint32_t linesize = 0;
                if (gs_stagesurface_map(st->stages[prevIdx], &data, &linesize)) {
                    if (st->renderBuf.width() != static_cast<int>(capW) ||
                        st->renderBuf.height() != static_cast<int>(capH) ||
                        st->renderBuf.format() != QImage::Format_RGB32) {
                        st->renderBuf = QImage(static_cast<int>(capW),
                                               static_cast<int>(capH),
                                               QImage::Format_RGB32);
                    }
                    const uint32_t rowBytes = capW * 4u;
                    for (uint32_t y = 0; y < capH; ++y) {
                        std::memcpy(st->renderBuf.scanLine(static_cast<int>(y)),
                                    data + static_cast<size_t>(y) * linesize,
                                    rowBytes);
                    }
                    gs_stagesurface_unmap(st->stages[prevIdx]);

                    {
                        std::lock_guard<std::mutex> imgLock(st->imageMutex);
                        st->latestFrame.swap(st->renderBuf);
                    }

                    bool expected = false;
                    if (st->framePending.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
                        std::lock_guard<std::mutex> ownerLock(st->ownerMutex);
                        if (st->owner) {
                            QPointer<VerticalProgramManager> guard(st->owner);
                            QMetaObject::invokeMethod(
                                st->owner,
                                [guard]() {
                                    if (guard) {
                                        guard->notifyPreviewFrameReady();
                                    }
                                },
                                Qt::QueuedConnection);
                        } else {
                            st->framePending.store(false, std::memory_order_release);
                        }
                    }
                }
            }

            st->writeIdx = prevIdx;
        });
    }

    std::mutex mutex_;
    std::shared_ptr<VerticalProgramManager::PreviewRenderState> state_;
    bool callbackRegistered_ = false;
    bool exiting_ = false;
};

} // namespace

void VerticalProgramManager::registerEarlySaveCallback()
{
    if (s_earlySaveRegistered) {
        return;
    }
    obs_frontend_add_save_callback(&VerticalProgramManager::onSaveCallback, nullptr);
    s_earlySaveRegistered = true;
}

void VerticalProgramManager::unregisterEarlySaveCallback()
{
    if (s_earlySaveRegistered) {
        obs_frontend_remove_save_callback(&VerticalProgramManager::onSaveCallback, nullptr);
        s_earlySaveRegistered = false;
    }
    s_activeManager = nullptr;
    s_pendingVerticalLoadedJson.clear();
}

void VerticalProgramManager::shutdownRenderHub()
{
    VerticalPreviewRenderHub::instance().shutdown();
}

struct VerticalProgramManager::PendingRecTeardown {
    QPointer<VerticalProgramManager> owner;
    obs_output_t *output = nullptr;
    obs_encoder_t *videoEncoder = nullptr;
    obs_encoder_t *audioEncoder = nullptr;
    obs_canvas_t *cleanCanvas = nullptr;
    OBSSignal stopSignal;
    bool usesSharedVerticalPool = false;
    QString filePath;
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
        VerticalProgramManager::destroyFilteredCanvas(cleanCanvas);
    }
};

std::vector<VerticalEncoderOption> VerticalProgramManager::availableRecordVideoEncoders(VerticalRecordFormat format)
{
    const char *outputId = resolveRecordOutputId(format);
    QStringList allowedCodecs;
    if (const char *rawSupported = obs_get_output_supported_video_codecs(outputId)) {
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
        allowedCodecs << QStringLiteral("h264") << QStringLiteral("hevc") << QStringLiteral("av1");
    }

    struct RankedEncoder {
        VerticalEncoderOption opt;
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
        VerticalEncoderOption opt;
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
        if (e.codec == QLatin1String("av1")) {
            if (id.contains(QStringLiteral("nvenc"))) return 13;
            if (id.contains(QStringLiteral("qsv"))) return 14;
            if (id.contains(QStringLiteral("amf"))) return 15;
            if (id.contains(QStringLiteral("vaapi"))) return 16;
            return e.opt.isHardware ? 17 : 18;
        }
        return e.opt.isHardware ? 19 : 20;
    };
    std::sort(collected.begin(), collected.end(), [&](const RankedEncoder &a, const RankedEncoder &b) {
        const int ra = rankOf(a);
        const int rb = rankOf(b);
        return (ra != rb) ? (ra < rb) : (a.opt.displayName < b.opt.displayName);
    });

    std::vector<VerticalEncoderOption> result;
    result.reserve(collected.size());
    for (auto &e : collected) {
        result.push_back(std::move(e.opt));
    }
    return result;
}

VerticalProgramManager::VerticalProgramManager(QObject *parent)
    : QObject(parent)
{
    renderState_ = std::make_shared<PreviewRenderState>();
    renderState_->owner = this;
    recStatsTimer_ = new QTimer(this);
    recStatsTimer_->setInterval(1000);
    connect(recStatsTimer_, &QTimer::timeout, this, &VerticalProgramManager::pollRecordStats);
}

VerticalProgramManager::~VerticalProgramManager()
{
    shutdown();
}

void VerticalProgramManager::setDskEngine(DskEngine *dskEngine)
{
    if (dskEngine_ == dskEngine) {
        return;
    }
    if (dskEngine_) {
        disconnect(dskEngine_, &DskEngine::slotChanged,
                   this, &VerticalProgramManager::onHorizontalDskSlotChanged);
        disconnect(dskEngine_, &DskEngine::slotsChanged,
                   this, &VerticalProgramManager::onHorizontalDskSlotsChanged);
    }
    dskEngine_ = dskEngine;
    if (dskEngine_) {
        connect(dskEngine_, &DskEngine::slotChanged,
                this, &VerticalProgramManager::onHorizontalDskSlotChanged);
        connect(dskEngine_, &DskEngine::slotsChanged,
                this, &VerticalProgramManager::onHorizontalDskSlotsChanged);
    }
    if (canvas_) {
        syncAllVerticalDsks();
    }
}

void VerticalProgramManager::setInputManager(InputManager *inputManager)
{
    inputManager_ = inputManager;
}

void VerticalProgramManager::setAudioBusManager(AudioBusManager *audioBusManager)
{
    audioBusManager_ = audioBusManager;
}

void VerticalProgramManager::setMultistreamManager(MultistreamManager *multistreamManager)
{
    multistreamManager_ = multistreamManager;
}

void VerticalProgramManager::initialize()
{
    if (initialized_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    initialized_ = true;
    s_activeManager = this;

    loadPreferences();

    if (!s_pendingVerticalLoadedJson.isEmpty()) {
        VerticalProgramConfig loaded;
        if (deserializeConfigFromJson(s_pendingVerticalLoadedJson, loaded)) {
            config_ = std::move(loaded);
            loadedFromObsDataThisCollection_ = true;
            savePreferences();
            emit configChanged();
        }
        s_pendingVerticalLoadedJson.clear();
    }

    obs_frontend_add_event_callback(&VerticalProgramManager::onFrontendEvent, this);
    callbackRegistered_ = true;

    if (!s_earlySaveRegistered) {
        obs_frontend_add_save_callback(&VerticalProgramManager::onSaveCallback, this);
        saveCallbackRegistered_ = true;
    }

    renameSignal_.Connect(obs_get_signal_handler(), "source_rename",
                          &VerticalProgramManager::onSourceRenamed, this);

    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this, [this]() {
            if (shutDown_.load(std::memory_order_acquire)) {
                return;
            }
            if (canvas_) {
                rebuildStageItems();
                syncAllVerticalDsks();
                syncIndependentOverlay(false);
                emit dskStateChanged();
            }
            emit configChanged();
        });
    }

    if (shouldEngineRun()) {
        ensureEngineStarted();
    }
}

void VerticalProgramManager::shutdown()
{
    if (shutDown_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (s_activeManager == this) {
        s_activeManager = nullptr;
    }

    if (recStatsTimer_) {
        recStatsTimer_->stop();
    }

    renameSignal_.Disconnect();

    if (callbackRegistered_) {
        obs_frontend_remove_event_callback(&VerticalProgramManager::onFrontendEvent, this);
        callbackRegistered_ = false;
    }
    if (saveCallbackRegistered_) {
        obs_frontend_remove_save_callback(&VerticalProgramManager::onSaveCallback, this);
        saveCallbackRegistered_ = false;
    }

    stopRecording(true);
    flushAllPendingRecTeardowns();

    if (renderState_) {
        renderState_->visible.store(false, std::memory_order_relaxed);
        renderState_->alive.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(renderState_->ownerMutex);
            renderState_->owner = nullptr;
        }
        VerticalPreviewRenderHub::instance().clearState(renderState_);
    }

    stopEngine();
}

bool VerticalProgramManager::hasActiveOutputs() const
{
    return recordingActive_ || recordingStopping_ ||
           !pendingRecTeardowns_.empty() || externalConsumerCount_ > 0;
}

bool VerticalProgramManager::shouldEngineRun() const
{
    return !shutDown_.load(std::memory_order_acquire) &&
           !inSceneCollectionCleanup_ &&
           (previewVisible_ || recordingActive_ || recordingStopping_ ||
            !pendingRecTeardowns_.empty() || externalConsumerCount_ > 0);
}

bool VerticalProgramManager::acquireVideoConsumer()
{
    if (shutDown_.load(std::memory_order_acquire) || inSceneCollectionCleanup_) {
        return false;
    }
    const bool hadOutputs = hasActiveOutputs();
    ++externalConsumerCount_;
    if (!ensureEngineStarted()) {
        --externalConsumerCount_;
        if (externalConsumerCount_ < 0) {
            externalConsumerCount_ = 0;
        }
        return false;
    }
    if (!hadOutputs && hasActiveOutputs()) {
        emit activeOutputsChanged();
    }
    return true;
}

void VerticalProgramManager::releaseVideoConsumer()
{
    if (externalConsumerCount_ > 0) {
        --externalConsumerCount_;
    }
    if (!shouldEngineRun()) {
        stopEngine();
    }
    if (!hasActiveOutputs()) {
        emit activeOutputsChanged();
    }
}

void VerticalProgramManager::setRecordConfig(const VerticalRecordConfig &cfg)
{
    const VerticalRecordConfig next = clampRecordConfig(cfg);
    config_.recordConfig = next;
    if (recordingActive_ && recCleanCanvas_) {
        applyLayerMaskToCanvas(recCleanCanvas_, composeLayerMask(next.dskMask, next.includeOverlay));
    }
    savePreferences();
    emit configChanged();
}

QString VerticalProgramManager::resolvedRecordDirectory() const
{
    const QString customDir = config_.recordConfig.outputDirectory.trimmed();
    if (!customDir.isEmpty()) {
        return customDir;
    }
    if (char *rawObsPath = obs_frontend_get_current_record_output_path()) {
        const QString obsDir = QString::fromUtf8(rawObsPath).trimmed();
        bfree(rawObsPath);
        if (!obsDir.isEmpty()) {
            return obsDir;
        }
    }
    const QString movies = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    if (!movies.isEmpty()) {
        return movies;
    }
    return QDir::homePath();
}

bool VerticalProgramManager::hasProVerticalCapabilities() const
{
    return checkVerticalEntitlement(LicenseManager::currentGlobalProof());
}

bool VerticalProgramManager::startRecording()
{
    if (shutDown_.load(std::memory_order_acquire) || inSceneCollectionCleanup_) {
        return false;
    }
    if (recordingActive_ || recordingStopping_ || recStarting_) {
        return recordingActive_;
    }
    if (!hasProVerticalCapabilities()) {
        recStats_.lastError = i18n::tr("License.Gate.VerticalRec");
        emit recordingStatsUpdated();
        return false;
    }

    const bool hadOutputs = hasActiveOutputs();
    recStats_.lastError.clear();

    if (!ensureEngineStarted()) {
        recStats_.lastError = i18n::tr("Vertical.Rec.Err.CanvasUnavailable");
        emit recordingStatsUpdated();
        return false;
    }
    video_t *vVideo = verticalVideo();
    if (!vVideo) {
        recStats_.lastError = i18n::tr("Vertical.Rec.Err.CanvasUnavailable");
        if (!shouldEngineRun()) {
            stopEngine();
        }
        emit recordingStatsUpdated();
        return false;
    }

    const VerticalRecordConfig cfg = clampRecordConfig(config_.recordConfig);
    const QString dir = resolvedRecordDirectory();
    if (!QDir().mkpath(dir)) {
        recStats_.lastError = i18n::trFmt("Vertical.Rec.Err.DirCreateFailed", dir);
        if (!shouldEngineRun()) {
            stopEngine();
        }
        emit recordingStatsUpdated();
        return false;
    }

    const QString ext = recordExtensionForFormat(cfg.format);
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss"));
    QString fullPath = QDir(dir).filePath(QStringLiteral("%1%2.%3").arg(cfg.filenamePrefix, stamp, ext));
    for (int suffix = 1; QFileInfo::exists(fullPath) && suffix < 1000; ++suffix) {
        fullPath = QDir(dir).filePath(QStringLiteral("%1%2_%3.%4").arg(cfg.filenamePrefix, stamp).arg(suffix).arg(ext));
    }

    const char *outputId = resolveRecordOutputId(cfg.format);
    if (obs_get_output_flags(outputId) == 0) {
        recStats_.lastError = i18n::trFmt("Vertical.Rec.Err.OutputUnavailable", QString::fromLatin1(outputId));
        if (!shouldEngineRun()) {
            stopEngine();
        }
        emit recordingStatsUpdated();
        return false;
    }

    const uint8_t recLayerMask = composeLayerMask(cfg.dskMask, cfg.includeOverlay);
    const bool needsCleanCanvas = (recLayerMask != kAllLayersMask);
    const bool useSharedPool = (!needsCleanCanvas && cfg.encoderMode == VerticalRecordEncoderMode::SharedVerticalStreamPool);
    QString lastStartErr;
    bool startedOk = false;

    if (useSharedPool) {
        if (!multistreamManager_) {
            recStats_.lastError = i18n::tr("Vertical.Rec.Err.SharedPoolUnavailable");
            if (!shouldEngineRun()) {
                stopEngine();
            }
            emit recordingStatsUpdated();
            return false;
        }
        obs_encoder_t *vEnc = nullptr;
        obs_encoder_t *aEnc = nullptr;
        QString poolErr;
        if (!multistreamManager_->acquireVerticalPoolEncoders(&vEnc, &aEnc, &poolErr)) {
            recStats_.lastError = !poolErr.isEmpty()
                ? poolErr
                : i18n::tr("Vertical.Rec.Err.SharedPoolUnavailable");
            if (!shouldEngineRun()) {
                stopEngine();
            }
            emit recordingStatsUpdated();
            return false;
        }

        OBSDataAutoRelease outSettings = obs_output_defaults(outputId);
        if (!outSettings) {
            outSettings = obs_data_create();
        }
        const QByteArray fullPathUtf8 = fullPath.toUtf8();
        obs_data_set_string(outSettings, "path", fullPathUtf8.constData());

        obs_output_t *out = obs_output_create(outputId, "inputswitcher_vertical_rec", outSettings, nullptr);
        if (!out) {
            obs_encoder_release(vEnc);
            obs_encoder_release(aEnc);
            multistreamManager_->releaseVerticalPoolEncoders();
            recStats_.lastError = i18n::trFmt("Vertical.Rec.Err.OutputUnavailable", QString::fromLatin1(outputId));
            if (!shouldEngineRun()) {
                stopEngine();
            }
            emit recordingStatsUpdated();
            return false;
        }

        obs_output_set_video_encoder(out, vEnc);
        obs_output_set_audio_encoder(out, aEnc, 0);

        recOutput_ = out;
        recVideoEncoder_ = vEnc;
        recAudioEncoder_ = aEnc;
        recUsesSharedVerticalPool_ = true;
        if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
            recStopSignal_.Connect(sh, "stop", &VerticalProgramManager::onRecOutputStopped, this);
        }

        recStarting_ = true;
        startedOk = obs_output_start(out);
        recStarting_ = false;
        if (!startedOk) {
            const char *rawErr = obs_output_get_last_error(out);
            lastStartErr = (rawErr && *rawErr) ? QString::fromUtf8(rawErr) : QString();
            releaseRecHandles(true, false);
        }
    } else {
        const QString aEncId = resolveAacAudioEncoderId();
        if (aEncId.isEmpty()) {
            recStats_.lastError = i18n::tr("Vertical.Rec.Err.EncoderFailed");
            if (!shouldEngineRun()) {
                stopEngine();
            }
            emit recordingStatsUpdated();
            return false;
        }

        const QStringList vCandidates = candidateRecordVideoEncoderList(cfg.format, cfg.videoEncoderId);
        const int tryLimit = (cfg.videoEncoderId == QLatin1String("auto"))
            ? static_cast<int>(vCandidates.size())
            : 1;
        const size_t busIdx = static_cast<size_t>(std::clamp(cfg.audioBus, 0, kAudioBusCount - 1));

        obs_canvas_t *cleanCanvas = nullptr;
        video_t *recVideo = vVideo;
        if (needsCleanCanvas) {
            cleanCanvas = createFilteredCanvas("InputSwitcher Vertical Rec Clean", recLayerMask);
            recVideo = cleanCanvas ? obs_canvas_get_video(cleanCanvas) : nullptr;
            if (!recVideo) {
                destroyFilteredCanvas(cleanCanvas);
                recStats_.lastError = i18n::tr("Vertical.Rec.Err.CanvasUnavailable");
                if (!shouldEngineRun()) {
                    stopEngine();
                }
                emit recordingStatsUpdated();
                return false;
            }
        }

        for (int attempt = 0; attempt < tryLimit; ++attempt) {
            const QString vEncId = vCandidates.at(attempt);
            obs_encoder_t *vEnc = createVerticalRecVideoEncoder(vEncId, recVideo, cfg, attempt);
            if (!vEnc) {
                continue;
            }
            obs_encoder_t *aEnc = createVerticalRecAudioEncoder(aEncId, cfg.audioBitrateKbps, busIdx, attempt);
            if (!aEnc) {
                obs_encoder_release(vEnc);
                continue;
            }

            OBSDataAutoRelease outSettings = obs_output_defaults(outputId);
            if (!outSettings) {
                outSettings = obs_data_create();
            }
            const QByteArray fullPathUtf8 = fullPath.toUtf8();
            obs_data_set_string(outSettings, "path", fullPathUtf8.constData());

            obs_output_t *out = obs_output_create(outputId, "inputswitcher_vertical_rec", outSettings, nullptr);
            if (!out) {
                obs_encoder_release(vEnc);
                obs_encoder_release(aEnc);
                continue;
            }

            obs_output_set_video_encoder(out, vEnc);
            obs_output_set_audio_encoder(out, aEnc, 0);

            recOutput_ = out;
            recVideoEncoder_ = vEnc;
            recAudioEncoder_ = aEnc;
            recUsesSharedVerticalPool_ = false;
            if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
                recStopSignal_.Connect(sh, "stop", &VerticalProgramManager::onRecOutputStopped, this);
            }

            recStarting_ = true;
            const bool started = obs_output_start(out);
            recStarting_ = false;
            if (started) {
                recCleanCanvas_ = cleanCanvas;
                cleanCanvas = nullptr;
                startedOk = true;
                break;
            }

            const char *rawErr = obs_output_get_last_error(out);
            lastStartErr = (rawErr && *rawErr) ? QString::fromUtf8(rawErr) : QString();
            releaseRecHandles(true, false);
        }

        if (!startedOk && cleanCanvas) {
            destroyFilteredCanvas(cleanCanvas);
        }
    }

    if (!startedOk) {
        recStats_.active = false;
        recStats_.stopping = false;
        recStats_.paused = false;
        recStats_.lastError = !lastStartErr.isEmpty()
            ? lastStartErr
            : i18n::tr("Vertical.Rec.Err.StartFailed");
        if (!shouldEngineRun()) {
            stopEngine();
        }
        emit recordingStatsUpdated();
        return false;
    }

    recordingActive_ = true;
    recordingStopping_ = false;
    recAccumulatedMs_ = 0;
    recPausedState_ = false;
    recElapsed_.start();

    recStats_.active = true;
    recStats_.stopping = false;
    recStats_.paused = false;
    recStats_.elapsedSec = 0;
    recStats_.totalBytes = 0;
    recStats_.filePath = fullPath;
    recStats_.lastError.clear();

    if (recStatsTimer_ && !recStatsTimer_->isActive()) {
        recStatsTimer_->start();
    }
    if (audioBusManager_) {
        audioBusManager_->refreshAudioCallbackPriority();
        audioBusManager_->scheduleReprioritizeCallbacks();
    }

    blog(LOG_INFO, "[InputSwitcher] Started vertical recording (%s, mode=%s, mask=0x%02x) -> %s",
         outputId,
         useSharedPool ? "shared_vpool" : "dedicated",
         static_cast<unsigned int>(recLayerMask),
         fullPath.toUtf8().constData());

    emit recordingStateChanged(true);
    if (!hadOutputs) {
        emit activeOutputsChanged();
    }
    emit recordingStatsUpdated();
    return true;
}

void VerticalProgramManager::stopRecording(bool synchronous)
{
    if (!recOutput_) {
        if (synchronous) {
            flushAllPendingRecTeardowns();
        }
        if (recordingActive_ || recStats_.active) {
            recordingActive_ = false;
            recStats_.active = false;
            recStats_.paused = false;
            recStats_.elapsedSec = 0;
            if (recStatsTimer_) {
                recStatsTimer_->stop();
            }
            emit recordingStateChanged(false);
            if (!hasActiveOutputs()) {
                emit activeOutputsChanged();
            }
            emit recordingStatsUpdated();
        }
        return;
    }

    if (recStatsTimer_) {
        recStatsTimer_->stop();
    }

    const bool wasActive = recordingActive_;
    recordingActive_ = false;
    recStats_.active = false;
    recStats_.paused = false;
    recStats_.elapsedSec = 0;
    recAccumulatedMs_ = 0;
    recPausedState_ = false;

    if (synchronous) {
        recordingStopping_ = false;
        recStats_.stopping = false;
        const QString finishedPath = recStats_.filePath;
        releaseRecHandles(false, true);
        if (!finishedPath.isEmpty()) {
            recStats_.lastRecordedFilePath = finishedPath;
            recStats_.filePath.clear();
        }
        flushAllPendingRecTeardowns();
        if (wasActive) {
            emit recordingStateChanged(false);
        }
        if (!hasActiveOutputs()) {
            emit activeOutputsChanged();
        }
        emit recordingStatsUpdated();
        return;
    }

    recordingStopping_ = true;
    recStats_.stopping = true;
    releaseRecHandles(false, false);
    if (wasActive) {
        emit recordingStateChanged(false);
    }
    emit recordingStatsUpdated();
}

void VerticalProgramManager::toggleRecording()
{
    if (recordingActive_) {
        stopRecording(false);
    } else if (!recordingStopping_) {
        startRecording();
    }
}

void VerticalProgramManager::setRecordingPaused(bool paused)
{
    if (!recordingActive_ || !recOutput_) {
        return;
    }
    if (!obs_output_can_pause(recOutput_)) {
        return;
    }
    if (obs_output_pause(recOutput_, paused)) {
        if (paused && !recPausedState_) {
            recAccumulatedMs_ += recElapsed_.isValid() ? recElapsed_.elapsed() : 0;
            recPausedState_ = true;
        } else if (!paused && recPausedState_) {
            recElapsed_.restart();
            recPausedState_ = false;
        }
        recStats_.paused = paused;
        emit recordingStatsUpdated();
    }
}

void VerticalProgramManager::releaseRecHandles(bool outputAlreadyStopped, bool synchronous)
{
    obs_output_t *out = recOutput_;
    obs_encoder_t *vEnc = recVideoEncoder_;
    obs_encoder_t *aEnc = recAudioEncoder_;
    obs_canvas_t *cleanCanvas = recCleanCanvas_;
    const bool usesSharedPool = recUsesSharedVerticalPool_;
    const QString filePath = recStats_.filePath;

    recOutput_ = nullptr;
    recVideoEncoder_ = nullptr;
    recAudioEncoder_ = nullptr;
    recCleanCanvas_ = nullptr;
    recUsesSharedVerticalPool_ = false;

    if (!out) {
        recStopSignal_.Disconnect();
        if (vEnc) {
            obs_encoder_release(vEnc);
        }
        if (aEnc) {
            obs_encoder_release(aEnc);
        }
        destroyFilteredCanvas(cleanCanvas);
        if (usesSharedPool && multistreamManager_) {
            multistreamManager_->releaseVerticalPoolEncoders();
        }
        return;
    }

    if (outputAlreadyStopped) {
        recStopSignal_.Disconnect();
        PendingRecTeardown syncTd;
        syncTd.output = out;
        syncTd.videoEncoder = vEnc;
        syncTd.audioEncoder = aEnc;
        syncTd.cleanCanvas = cleanCanvas;
        syncTd.usesSharedVerticalPool = usesSharedPool;
        syncTd.destroyHandles();
        if (usesSharedPool && multistreamManager_) {
            multistreamManager_->releaseVerticalPoolEncoders();
        }
        return;
    }

    if (synchronous) {
        PendingRecTeardown syncTd;
        syncTd.output = out;
        syncTd.videoEncoder = vEnc;
        syncTd.audioEncoder = aEnc;
        syncTd.cleanCanvas = cleanCanvas;
        syncTd.usesSharedVerticalPool = usesSharedPool;
        if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
            syncTd.stopSignal.Connect(sh, "stop", &VerticalProgramManager::onPendingRecTeardownStopped, &syncTd);
        }
        recStopSignal_.Disconnect();

        // Graceful stop first so MP4/Hybrid MP4/MKV finalizes trailer cleanly.
        obs_output_stop(out);
        for (int k = 0;
             k < 250 && (!syncTd.stopFired.load(std::memory_order_acquire) || obs_output_active(out));
             ++k) {
            os_sleep_ms(20);
        }
        if (!syncTd.stopFired.load(std::memory_order_acquire) && obs_output_active(out)) {
            blog(LOG_WARNING, "[InputSwitcher] Vertical recording stop timed out, forcing stop");
            obs_output_force_stop(out);
            for (int k = 0; k < 50 && !syncTd.stopFired.load(std::memory_order_acquire); ++k) {
                os_sleep_ms(20);
            }
        }
        syncTd.destroyHandles();
        if (usesSharedPool && multistreamManager_) {
            multistreamManager_->releaseVerticalPoolEncoders();
        }
        return;
    }

    auto td = std::make_shared<PendingRecTeardown>();
    td->owner = this;
    td->output = out;
    td->videoEncoder = vEnc;
    td->audioEncoder = aEnc;
    td->cleanCanvas = cleanCanvas;
    td->usesSharedVerticalPool = usesSharedPool;
    td->filePath = filePath;

    pendingRecTeardowns_.push_back(td);
    if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
        td->stopSignal.Connect(sh, "stop", &VerticalProgramManager::onPendingRecTeardownStopped, td.get());
    }
    recStopSignal_.Disconnect();

    obs_output_stop(out);
}

void VerticalProgramManager::onPendingRecTeardownStopped(void *privateData, calldata_t *)
{
    obs_inputswitcher::safeInvoke("VerticalProgramManager::onPendingRecTeardownStopped", [&]() {
        auto *rawTd = static_cast<PendingRecTeardown *>(privateData);
        if (!rawTd) {
            return;
        }
        rawTd->stopFired.store(true, std::memory_order_release);
        QPointer<VerticalProgramManager> guard = rawTd->owner;
        if (!guard) {
            return;
        }
        QMetaObject::invokeMethod(
            guard.data(),
            [guard, rawTd]() {
                if (!guard) {
                    return;
                }
                for (const auto &item : guard->pendingRecTeardowns_) {
                    if (item.get() == rawTd) {
                        guard->finalizePendingRecTeardown(item);
                        break;
                    }
                }
            },
            Qt::QueuedConnection);
    });
}

void VerticalProgramManager::finalizePendingRecTeardown(const std::shared_ptr<PendingRecTeardown> &td)
{
    if (!td || td->finalized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const bool usesSharedPool = td->usesSharedVerticalPool;
    const QString finishedPath = td->filePath;
    td->destroyHandles();
    if (usesSharedPool && multistreamManager_) {
        multistreamManager_->releaseVerticalPoolEncoders();
    }
    std::erase_if(pendingRecTeardowns_, [&](const std::shared_ptr<PendingRecTeardown> &item) {
        return item.get() == td.get();
    });

    if (pendingRecTeardowns_.empty() && !recordingActive_) {
        recordingStopping_ = false;
        recStats_.stopping = false;
        if (!finishedPath.isEmpty()) {
            recStats_.lastRecordedFilePath = finishedPath;
            recStats_.filePath.clear();
        }
    }
    if (!shouldEngineRun()) {
        stopEngine();
    }

    blog(LOG_INFO, "[InputSwitcher] Finalized vertical recording stop cleanly: %s",
         finishedPath.toUtf8().constData());

    emit recordingStateChanged(recordingActive_);
    if (!hasActiveOutputs()) {
        emit activeOutputsChanged();
    }
    emit recordingStatsUpdated();
}

void VerticalProgramManager::flushAllPendingRecTeardowns()
{
    auto remaining = std::move(pendingRecTeardowns_);
    pendingRecTeardowns_.clear();

    for (const auto &td : remaining) {
        if (!td || td->finalized.load(std::memory_order_acquire)) {
            continue;
        }
        if (td->output && !td->stopFired.load(std::memory_order_acquire)) {
            obs_output_stop(td->output);
            for (int k = 0; k < 250 && !td->stopFired.load(std::memory_order_acquire); ++k) {
                os_sleep_ms(20);
            }
            if (!td->stopFired.load(std::memory_order_acquire) && obs_output_active(td->output)) {
                obs_output_force_stop(td->output);
                for (int k = 0; k < 50 && !td->stopFired.load(std::memory_order_acquire); ++k) {
                    os_sleep_ms(20);
                }
            }
        }
        const bool usesSharedPool = td->usesSharedVerticalPool;
        td->finalized.store(true, std::memory_order_release);
        td->destroyHandles();
        if (usesSharedPool && multistreamManager_) {
            multistreamManager_->releaseVerticalPoolEncoders();
        }
    }
    recordingStopping_ = false;
    recStats_.stopping = false;
}

void VerticalProgramManager::onRecOutputStopped(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("VerticalProgramManager::onRecOutputStopped", [&]() {
        auto *self = static_cast<VerticalProgramManager *>(privateData);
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
            : (code != OBS_OUTPUT_SUCCESS ? i18n::trFmt("Vertical.Rec.Err.StoppedCode", code) : QString());

        QPointer<VerticalProgramManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, stoppedOutput, errMsg]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                if (guard->recOutput_ == stoppedOutput && !guard->recStarting_) {
                    const QString finishedPath = guard->recStats_.filePath;
                    guard->recordingActive_ = false;
                    guard->recordingStopping_ = false;
                    guard->recStats_.active = false;
                    guard->recStats_.stopping = false;
                    guard->recStats_.paused = false;
                    guard->recStats_.elapsedSec = 0;
                    guard->recStats_.lastError = errMsg;
                    if (errMsg.isEmpty() && !finishedPath.isEmpty()) {
                        guard->recStats_.lastRecordedFilePath = finishedPath;
                    }
                    guard->recStats_.filePath.clear();
                    if (guard->recStatsTimer_) {
                        guard->recStatsTimer_->stop();
                    }
                    guard->releaseRecHandles(true, false);
                    if (!guard->shouldEngineRun()) {
                        guard->stopEngine();
                    }
                    emit guard->recordingStateChanged(false);
                    if (!guard->hasActiveOutputs()) {
                        emit guard->activeOutputsChanged();
                    }
                    emit guard->recordingStatsUpdated();
                }
            },
            Qt::QueuedConnection);
    });
}

void VerticalProgramManager::pollRecordStats()
{
    if (!recordingActive_ || !recOutput_ || shutDown_.load(std::memory_order_acquire)) {
        if (recStatsTimer_ && recStatsTimer_->isActive()) {
            recStatsTimer_->stop();
        }
        return;
    }
    const bool paused = obs_output_paused(recOutput_);
    if (paused && !recPausedState_) {
        recAccumulatedMs_ += recElapsed_.isValid() ? recElapsed_.elapsed() : 0;
        recPausedState_ = true;
    } else if (!paused && recPausedState_) {
        recElapsed_.restart();
        recPausedState_ = false;
    }
    const qint64 totalMs = recPausedState_
        ? recAccumulatedMs_
        : (recAccumulatedMs_ + (recElapsed_.isValid() ? recElapsed_.elapsed() : 0));
    recStats_.paused = paused;
    recStats_.elapsedSec = totalMs / 1000;
    recStats_.totalBytes = obs_output_get_total_bytes(recOutput_);
    emit recordingStatsUpdated();
}

void VerticalProgramManager::handleMainRecordingEvent(enum obs_frontend_event event)
{
    if (shutDown_.load(std::memory_order_acquire) || !config_.recordConfig.syncWithMainRecording) {
        return;
    }
    switch (event) {
    case OBS_FRONTEND_EVENT_RECORDING_STARTED:
        if (!recordingActive_ && !recordingStopping_ && hasProVerticalCapabilities()) {
            startRecording();
        }
        break;
    case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
    case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
        if (recordingActive_) {
            stopRecording(false);
        }
        break;
    case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
        if (recordingActive_) {
            setRecordingPaused(true);
        }
        break;
    case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED:
        if (recordingActive_) {
            setRecordingPaused(false);
        }
        break;
    default:
        break;
    }
}

void VerticalProgramManager::setPreviewVisible(bool visible)
{
    if (previewVisible_ == visible) {
        return;
    }
    previewVisible_ = visible;
    if (renderState_) {
        renderState_->visible.store(visible, std::memory_order_relaxed);
    }

    if (shouldEngineRun()) {
        ensureEngineStarted();
    } else {
        stopEngine();
    }
}

video_t *VerticalProgramManager::verticalVideo() const
{
    return canvas_ ? obs_canvas_get_video(canvas_) : nullptr;
}

obs_source_t *VerticalProgramManager::verticalLayerSource(int channel) const
{
    if (channel == 0) {
        return stageScene_ ? obs_scene_get_source(stageScene_) : nullptr;
    }
    if (channel >= 1 && channel <= kDskCount) {
        obs_scene_t *sc = dskLayerScenes_[static_cast<size_t>(channel - 1)];
        return sc ? obs_scene_get_source(sc) : nullptr;
    }
    if (channel == 5) {
        return overlayLayerScene_ ? obs_scene_get_source(overlayLayerScene_) : nullptr;
    }
    return nullptr;
}

void VerticalProgramManager::applyLayerMaskToCanvas(obs_canvas_t *targetCanvas, uint8_t layerMask) const
{
    if (!targetCanvas) {
        return;
    }
    obs_canvas_set_channel(targetCanvas, 0, verticalLayerSource(0));
    for (int d = 0; d < kDskCount; ++d) {
        obs_canvas_set_channel(
            targetCanvas,
            static_cast<uint32_t>(1 + d),
            (layerMask & (1u << d)) != 0 ? verticalLayerSource(1 + d) : nullptr);
    }
    obs_canvas_set_channel(
        targetCanvas,
        5,
        (layerMask & kOverlayMaskBit) != 0 ? verticalLayerSource(5) : nullptr);
    obs_canvas_set_channel(targetCanvas, 6, nullptr);
    obs_canvas_set_channel(targetCanvas, 7, nullptr);
}

obs_canvas_t *VerticalProgramManager::createFilteredCanvas(const char *name, uint8_t layerMask) const
{
    if (!canvas_ || !stageScene_) {
        return nullptr;
    }
    struct obs_video_info ovi {};
    if (!obs_canvas_get_video_info(canvas_, &ovi) || ovi.base_width == 0 || ovi.base_height == 0) {
        return nullptr;
    }
    // NEVER pass MIX_AUDIO on private vertical canvases.
    obs_canvas_t *filtered = obs_canvas_create_private(
        (name && *name) ? name : "InputSwitcher Vertical Filtered",
        &ovi,
        ACTIVATE | EPHEMERAL);
    if (!filtered) {
        return nullptr;
    }
    applyLayerMaskToCanvas(filtered, layerMask);
    return filtered;
}

void VerticalProgramManager::destroyFilteredCanvas(obs_canvas_t *&targetCanvas)
{
    if (!targetCanvas) {
        return;
    }
    for (uint32_t ch = 0; ch < 8; ++ch) {
        obs_canvas_set_channel(targetCanvas, ch, nullptr);
    }
    obs_canvas_remove(targetCanvas);
    obs_canvas_release(targetCanvas);
    targetCanvas = nullptr;
}

bool VerticalProgramManager::ensureEngineStarted()
{
    if (shutDown_.load(std::memory_order_acquire) || inSceneCollectionCleanup_) {
        return false;
    }
    if (canvas_) {
        return true;
    }

    struct obs_video_info ovi {};
    if (!obs_get_video_info(&ovi)) {
        blog(LOG_WARNING, "[InputSwitcher] Vertical canvas skipped: main video info unavailable");
        return false;
    }

    const int w = makeEvenDimension(config_.width, kMinWidth, kMaxWidth);
    const int h = makeEvenDimension(config_.height, kMinHeight, kMaxHeight);
    ovi.base_width = static_cast<uint32_t>(w);
    ovi.base_height = static_cast<uint32_t>(h);
    ovi.output_width = static_cast<uint32_t>(w);
    ovi.output_height = static_cast<uint32_t>(h);

    // NEVER pass MIX_AUDIO so audio is never double-mixed with the main OBS canvas.
    canvas_ = obs_canvas_create_private("InputSwitcher Vertical", &ovi, ACTIVATE | EPHEMERAL);
    if (!canvas_) {
        blog(LOG_ERROR, "[InputSwitcher] Failed to create private vertical canvas (%dx%d)", w, h);
        return false;
    }

    stageScene_ = obs_scene_create_private("InputSwitcher_Vertical_Stage");
    if (stageScene_) {
        obs_canvas_set_channel(canvas_, 0, obs_scene_get_source(stageScene_));
    }
    for (int i = 0; i < kDskCount; ++i) {
        const QByteArray sceneName = QStringLiteral("InputSwitcher_Vertical_Dsk%1").arg(i + 1).toUtf8();
        dskLayerScenes_[static_cast<size_t>(i)] = obs_scene_create_private(sceneName.constData());
        if (dskLayerScenes_[static_cast<size_t>(i)]) {
            obs_canvas_set_channel(
                canvas_,
                static_cast<uint32_t>(1 + i),
                obs_scene_get_source(dskLayerScenes_[static_cast<size_t>(i)]));
        }
    }
    overlayLayerScene_ = obs_scene_create_private("InputSwitcher_Vertical_Overlay");
    if (overlayLayerScene_) {
        obs_canvas_set_channel(canvas_, 5, obs_scene_get_source(overlayLayerScene_));
    }

    blurProxyScene_ = obs_scene_create_private("InputSwitcher_Vertical_BlurProxy");
    if (blurProxyScene_) {
        OBSDataAutoRelease scaleSettings = obs_data_create();
        obs_data_set_string(scaleSettings.Get(), "resolution", "36x64");
        obs_data_set_string(scaleSettings.Get(), "sampling", "bilinear");
        obs_data_set_bool(scaleSettings.Get(), "undistort", false);
        blurScaleFilter_ = obs_source_create_private("scale_filter", "InputSwitcher_VBlur_Scale", scaleSettings.Get());
        if (blurScaleFilter_) {
            obs_source_filter_add(obs_scene_get_source(blurProxyScene_), blurScaleFilter_);
        }
    }

    {
        OBSDataAutoRelease s = obs_data_create();
        obs_data_set_int(s.Get(), "color", static_cast<long long>(hexToObsColorAbgr(config_.globalFraming.bgColorHex)));
        obs_data_set_int(s.Get(), "width", w);
        obs_data_set_int(s.Get(), "height", h);
        solidBgSource_ = obs_source_create_private("color_source", "InputSwitcher_V_SolidBg", s.Get());
        lastSolidBgColorHex_ = config_.globalFraming.bgColorHex;
    }

    {
        OBSDataAutoRelease s = obs_data_create();
        obs_data_set_int(s.Get(), "color", 0x73000000LL); // ~45% black tint
        obs_data_set_int(s.Get(), "width", w);
        obs_data_set_int(s.Get(), "height", h);
        blurTintSource_ = obs_source_create_private("color_source", "InputSwitcher_V_BlurTint", s.Get());
    }

    if (stageScene_) {
        if (solidBgSource_) {
            solidBgItem_ = obs_scene_add(stageScene_, solidBgSource_);
        }
        if (blurProxyScene_) {
            blurBgItem_ = obs_scene_add(stageScene_, obs_scene_get_source(blurProxyScene_));
        }
        if (blurTintSource_) {
            blurTintItem_ = obs_scene_add(stageScene_, blurTintSource_);
        }
    }

    for (int i = 0; i < kDskCount; ++i) {
        vDskItems_[static_cast<size_t>(i)] = nullptr;
        vDskCurrentWeak_[static_cast<size_t>(i)] = nullptr;
        vDskActive_[static_cast<size_t>(i)] = false;
    }
    vOverlayItem_ = nullptr;
    vOverlayCurrentWeak_ = nullptr;

    if (renderState_) {
        {
            std::lock_guard<std::mutex> lock(renderState_->canvasMutex);
            renderState_->canvas = canvas_;
        }
        renderState_->visible.store(previewVisible_, std::memory_order_relaxed);
        VerticalPreviewRenderHub::instance().setState(renderState_);
    }

    rebuildStageItems();
    syncAllVerticalDsks();
    syncIndependentOverlay(true);

    blog(LOG_INFO, "[InputSwitcher] Vertical canvas started (%dx%d)", w, h);
    emit engineStateChanged(true);
    return true;
}

void VerticalProgramManager::removeStageOverlayItem(obs_sceneitem_t *&item, OBSWeakSource &currentWeak)
{
    if (item) {
        obs_sceneitem_set_transition(item, true, nullptr);
        obs_sceneitem_set_transition(item, false, nullptr);
        obs_sceneitem_remove(item);
        item = nullptr;
    }
    currentWeak = nullptr;
}

void VerticalProgramManager::clearCanvasSourceRefs(bool recreateItemsAfter)
{
    Q_UNUSED(recreateItemsAfter);

    if (mainItem_) {
        obs_sceneitem_remove(mainItem_);
        mainItem_ = nullptr;
    }
    currentMainWeak_ = nullptr;

    if (blurProxyItem_) {
        obs_sceneitem_remove(blurProxyItem_);
        blurProxyItem_ = nullptr;
    }
    currentBlurWeak_ = nullptr;

    for (int i = 0; i < kDskCount; ++i) {
        const size_t idx = static_cast<size_t>(i);
        removeStageOverlayItem(vDskItems_[idx], vDskCurrentWeak_[idx]);
        vDskActive_[idx] = false;
    }

    removeStageOverlayItem(vOverlayItem_, vOverlayCurrentWeak_);
}

void VerticalProgramManager::stopEngine()
{
    if (!canvas_) {
        return;
    }

    if (renderState_) {
        {
            std::lock_guard<std::mutex> lock(renderState_->canvasMutex);
            renderState_->canvas = nullptr;
        }
        renderState_->visible.store(false, std::memory_order_relaxed);
    }

    for (uint32_t ch = 0; ch < 8; ++ch) {
        obs_canvas_set_channel(canvas_, ch, nullptr);
    }

    clearCanvasSourceRefs(false);

    solidBgItem_ = nullptr;
    blurBgItem_ = nullptr;
    blurTintItem_ = nullptr;

    if (blurScaleFilter_) {
        if (blurProxyScene_) {
            obs_source_filter_remove(obs_scene_get_source(blurProxyScene_), blurScaleFilter_);
        }
        obs_source_release(blurScaleFilter_);
        blurScaleFilter_ = nullptr;
    }
    if (blurProxyScene_) {
        obs_scene_release(blurProxyScene_);
        blurProxyScene_ = nullptr;
    }
    if (stageScene_) {
        obs_scene_release(stageScene_);
        stageScene_ = nullptr;
    }
    for (int i = 0; i < kDskCount; ++i) {
        if (dskLayerScenes_[static_cast<size_t>(i)]) {
            obs_scene_release(dskLayerScenes_[static_cast<size_t>(i)]);
            dskLayerScenes_[static_cast<size_t>(i)] = nullptr;
        }
    }
    if (overlayLayerScene_) {
        obs_scene_release(overlayLayerScene_);
        overlayLayerScene_ = nullptr;
    }
    if (solidBgSource_) {
        obs_source_release(solidBgSource_);
        solidBgSource_ = nullptr;
    }
    if (blurTintSource_) {
        obs_source_release(blurTintSource_);
        blurTintSource_ = nullptr;
    }

    obs_canvas_remove(canvas_);
    obs_canvas_release(canvas_);
    canvas_ = nullptr;
    lastSolidBgColorHex_.clear();

    blog(LOG_INFO, "[InputSwitcher] Vertical canvas stopped");
    emit engineStateChanged(false);
}

obs_source_t *VerticalProgramManager::findSceneOrSourceByName(const QString &name) const
{
    if (name.trimmed().isEmpty()) {
        return nullptr;
    }
    const QByteArray utf8 = name.toUtf8();
    return obs_get_source_by_name(utf8.constData());
}

obs_source_t *VerticalProgramManager::resolveVerticalSourceByName(const QString &name,
                                                                  bool *needsDelayedCheckOut) const
{
    if (needsDelayedCheckOut) {
        *needsDelayedCheckOut = false;
    }
    OBSSourceAutoRelease src = findSceneOrSourceByName(name);
    if (!src) {
        return nullptr;
    }

    obs_scene_t *scene = obs_scene_from_source(src.Get());
    if (!scene) {
        return obs_source_get_ref(src.Get());
    }

    // Keep the scene wrapper if it has scene-level filters.
    if (obs_source_filter_count(src.Get()) > 0) {
        return obs_source_get_ref(src.Get());
    }

    struct InspectState {
        int videoCount = 0;
        bool disqualified = false;
        bool hasTransformMod = false;
        obs_source_t *onlySrc = nullptr;
    } st;

    obs_scene_enum_items(
        scene,
        [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            auto *state = static_cast<InspectState *>(param);
            if (!item || !obs_sceneitem_visible(item)) {
                return true;
            }
            obs_source_t *itemSrc = obs_sceneitem_get_source(item);
            if (!itemSrc) {
                return true;
            }
            const uint32_t flags = obs_source_get_output_flags(itemSrc);
            if ((flags & OBS_SOURCE_VIDEO) == 0) {
                return true;
            }
            ++state->videoCount;
            if (state->videoCount > 1) {
                state->disqualified = true;
                return false;
            }
            if (obs_sceneitem_is_group(item) ||
                obs_scene_from_source(itemSrc) != nullptr ||
                obs_source_get_type(itemSrc) != OBS_SOURCE_TYPE_INPUT) {
                state->disqualified = true;
                return false;
            }
            if (std::abs(obs_sceneitem_get_rot(item)) > 0.01f) {
                state->hasTransformMod = true;
                return false;
            }
            struct obs_sceneitem_crop crop {};
            obs_sceneitem_get_crop(item, &crop);
            if (crop.left != 0 || crop.right != 0 || crop.top != 0 || crop.bottom != 0) {
                state->hasTransformMod = true;
                return false;
            }
            state->onlySrc = itemSrc;
            return true;
        },
        &st);

    if (st.disqualified || st.hasTransformMod || st.videoCount != 1 || !st.onlySrc) {
        return obs_source_get_ref(src.Get());
    }

    uint32_t w = obs_source_get_width(st.onlySrc);
    uint32_t h = obs_source_get_height(st.onlySrc);
    if (w == 0 || h == 0) {
        const char *id = obs_source_get_id(st.onlySrc);
        if (id && std::strcmp(id, "browser_source") == 0) {
            OBSDataAutoRelease s = obs_source_get_settings(st.onlySrc);
            if (s) {
                const long long bw = obs_data_get_int(s.Get(), "width");
                const long long bh = obs_data_get_int(s.Get(), "height");
                if (bw > 0 && bh > 0) {
                    w = static_cast<uint32_t>(bw);
                    h = static_cast<uint32_t>(bh);
                }
            }
        } else {
            if (needsDelayedCheckOut) {
                *needsDelayedCheckOut = true;
            }
            return obs_source_get_ref(src.Get());
        }
    }

    if (w > 0 && h > 0 && h > w) {
        const char *innerRaw = obs_source_get_name(st.onlySrc);
        const QString innerName = innerRaw ? QString::fromUtf8(innerRaw) : QString();
        if (loggedBypassMap_.value(name) != innerName) {
            loggedBypassMap_.insert(name, innerName);
            const QByteArray sceneUtf8 = name.toUtf8();
            const QByteArray innerUtf8 = innerName.toUtf8();
            blog(LOG_INFO,
                 "[InputSwitcher] Vertical native portrait bypass: '%s' -> '%s' (%ux%u)",
                 sceneUtf8.constData(), innerUtf8.constData(), w, h);
        }
        return obs_source_get_ref(st.onlySrc);
    }

    return obs_source_get_ref(src.Get());
}

void VerticalProgramManager::scheduleDelayedPortraitRecheck()
{
    if (delayedPortraitRecheckScheduled_ || !canvas_ ||
        shutDown_.load(std::memory_order_acquire) || inSceneCollectionCleanup_) {
        return;
    }
    delayedPortraitRecheckScheduled_ = true;
    QPointer<VerticalProgramManager> guard(this);
    QTimer::singleShot(400, this, [guard]() {
        if (!guard) {
            return;
        }
        guard->delayedPortraitRecheckScheduled_ = false;
        if (!guard->canvas_ || guard->shutDown_.load(std::memory_order_acquire) ||
            guard->inSceneCollectionCleanup_) {
            return;
        }
        guard->rebuildStageItems();
        guard->syncAllVerticalDsks();
        guard->syncIndependentOverlay(true);
    });
}

QString VerticalProgramManager::activeProgramSceneName() const
{
    if (config_.sourceMode == VerticalSourceMode::FixedInput) {
        return config_.fixedInputName;
    }
    OBSSourceAutoRelease scene = obs_frontend_get_current_scene();
    if (!scene) {
        return {};
    }
    const char *raw = obs_source_get_name(scene.Get());
    return raw ? QString::fromUtf8(raw) : QString();
}

void VerticalProgramManager::rebuildStageItems()
{
    if (!canvas_ || !stageScene_ || inSceneCollectionCleanup_) {
        return;
    }

    const QString prevActiveName = currentActiveSceneName_;
    currentActiveSceneName_ = activeProgramSceneName();

    OBSSourceAutoRelease targetSource;
    bool needsRecheck = false;
    if (config_.sourceMode == VerticalSourceMode::FixedInput) {
        targetSource = resolveVerticalSourceByName(config_.fixedInputName, &needsRecheck);
    } else {
        auto ovIt = config_.inputOverrides.constFind(currentActiveSceneName_);
        if (ovIt != config_.inputOverrides.constEnd() &&
            ovIt.value().enabled &&
            !ovIt.value().alternateSceneName.isEmpty()) {
            targetSource = resolveVerticalSourceByName(ovIt.value().alternateSceneName, &needsRecheck);
        }
        if (!targetSource) {
            targetSource = obs_get_output_source(0);
        }
        if (!targetSource) {
            targetSource = obs_frontend_get_current_scene();
        }
    }
    if (needsRecheck) {
        scheduleDelayedPortraitRecheck();
    }

    OBSSourceAutoRelease prevMain = OBSGetStrongRef(currentMainWeak_);
    if (targetSource.Get() != prevMain.Get()) {
        if (mainItem_) {
            obs_sceneitem_remove(mainItem_);
            mainItem_ = nullptr;
        }
        currentMainWeak_ = nullptr;
        if (targetSource) {
            mainItem_ = obs_scene_add(stageScene_, targetSource.Get());
            currentMainWeak_ = OBSGetWeakRef(targetSource.Get());
        }
    }

    if (blurProxyScene_) {
        OBSSourceAutoRelease prevBlur = OBSGetStrongRef(currentBlurWeak_);
        if (targetSource.Get() != prevBlur.Get()) {
            if (blurProxyItem_) {
                obs_sceneitem_remove(blurProxyItem_);
                blurProxyItem_ = nullptr;
            }
            currentBlurWeak_ = nullptr;
            if (targetSource) {
                blurProxyItem_ = obs_scene_add(blurProxyScene_, targetSource.Get());
                currentBlurWeak_ = OBSGetWeakRef(targetSource.Get());
            }
        }
    }

    enforceStageZOrder();

    applyFramingTransform(targetSource.Get());

    if (prevActiveName != currentActiveSceneName_) {
        emit activeSourceChanged(currentActiveSceneName_);
    }
}

void VerticalProgramManager::updateSolidBgColor(const QString &colorHex)
{
    if (!solidBgSource_ || colorHex == lastSolidBgColorHex_) {
        return;
    }
    OBSDataAutoRelease s = obs_source_get_settings(solidBgSource_);
    if (s) {
        obs_data_set_int(s.Get(), "color", static_cast<long long>(hexToObsColorAbgr(colorHex)));
        obs_source_update(solidBgSource_, s.Get());
    }
    lastSolidBgColorHex_ = colorHex;
}

void VerticalProgramManager::applyFramingTransform(obs_source_t *mainSource)
{
    if (!canvas_ || !stageScene_) {
        return;
    }

    const float W = static_cast<float>(config_.width);
    const float H = static_cast<float>(config_.height);
    const VerticalFramingConfig f = effectiveFramingForActiveSource(nullptr);

    const QString bgHex = (f.mode == VerticalFramingMode::FitSolid)
        ? f.bgColorHex
        : QStringLiteral("#000000");
    updateSolidBgColor(bgHex);

    if (solidBgItem_) {
        // Keep an opaque base layer always visible so transparent/black regions never ghost previous frames.
        obs_sceneitem_set_visible(solidBgItem_, true);
        obs_transform_info info{};
        info.pos = {0.0f, 0.0f};
        info.scale = {1.0f, 1.0f};
        info.alignment = OBS_ALIGN_TOP | OBS_ALIGN_LEFT;
        info.bounds_type = OBS_BOUNDS_STRETCH;
        info.bounds_alignment = OBS_ALIGN_CENTER;
        info.bounds = {W, H};
        obs_sceneitem_set_info2(solidBgItem_, &info);
    }

    const bool showBlur = (f.mode == VerticalFramingMode::FitBlur);
    if (blurBgItem_) {
        obs_sceneitem_set_visible(blurBgItem_, showBlur);
        obs_transform_info info{};
        info.pos = {W * 0.5f, H * 0.5f};
        info.scale = {1.0f, 1.0f};
        info.alignment = OBS_ALIGN_CENTER;
        info.bounds_type = OBS_BOUNDS_SCALE_OUTER;
        info.bounds_alignment = OBS_ALIGN_CENTER;
        info.bounds = {W, H};
        obs_sceneitem_set_info2(blurBgItem_, &info);
    }
    if (blurTintItem_) {
        obs_sceneitem_set_visible(blurTintItem_, showBlur);
        obs_transform_info info{};
        info.pos = {0.0f, 0.0f};
        info.scale = {1.0f, 1.0f};
        info.alignment = OBS_ALIGN_TOP | OBS_ALIGN_LEFT;
        info.bounds_type = OBS_BOUNDS_STRETCH;
        info.bounds_alignment = OBS_ALIGN_CENTER;
        info.bounds = {W, H};
        obs_sceneitem_set_info2(blurTintItem_, &info);
    }

    if (blurProxyItem_) {
        obs_transform_info binfo{};
        binfo.pos = {0.0f, 0.0f};
        binfo.scale = {1.0f, 1.0f};
        binfo.alignment = OBS_ALIGN_TOP | OBS_ALIGN_LEFT;
        binfo.bounds_type = OBS_BOUNDS_SCALE_OUTER;
        binfo.bounds_alignment = OBS_ALIGN_CENTER;
        struct obs_video_info mainOvi {};
        float mw = 1920.0f;
        float mh = 1080.0f;
        if (obs_get_video_info(&mainOvi) && mainOvi.base_width > 0 && mainOvi.base_height > 0) {
            mw = static_cast<float>(mainOvi.base_width);
            mh = static_cast<float>(mainOvi.base_height);
        }
        binfo.bounds = {mw, mh};
        obs_sceneitem_set_info2(blurProxyItem_, &binfo);
    }

    if (!mainItem_) {
        return;
    }

    float srcW = 1920.0f;
    float srcH = 1080.0f;
    resolveSourceDims(mainSource, srcW, srcH);

    const float baseScale = (f.mode == VerticalFramingMode::CropFill)
        ? std::max(W / srcW, H / srcH)
        : std::min(W / srcW, H / srcH);
    const float zoom = std::clamp(f.zoom, 0.25f, 3.0f);
    const float s = baseScale * zoom;

    struct obs_sceneitem_crop crop {};
    crop.left = static_cast<int>(std::max(0L, std::lround(srcW * f.cropLeft)));
    crop.right = static_cast<int>(std::max(0L, std::lround(srcW * f.cropRight)));
    crop.top = static_cast<int>(std::max(0L, std::lround(srcH * f.cropTop)));
    crop.bottom = static_cast<int>(std::max(0L, std::lround(srcH * f.cropBottom)));
    obs_sceneitem_set_crop(mainItem_, &crop);

    const float visW = std::max(1.0f, srcW - static_cast<float>(crop.left) - static_cast<float>(crop.right));
    const float visH = std::max(1.0f, srcH - static_cast<float>(crop.top) - static_cast<float>(crop.bottom));
    const float drawW = visW * s;
    const float drawH = visH * s;

    float cx = W * 0.5f;
    float cy = H * 0.5f;
    if (f.freePosition) {
        cx = f.posX * W;
        cy = f.posY * H;
    } else {
        const float panXNorm = std::clamp(f.panX / 100.0f, -1.0f, 1.0f);
        const float panYNorm = std::clamp(f.panY / 100.0f, -1.0f, 1.0f);
        const float travelX = std::abs(drawW - W) * 0.5f;
        const float travelY = std::abs(drawH - H) * 0.5f;
        cx = W * 0.5f - panXNorm * travelX;
        cy = H * 0.5f - panYNorm * travelY;
    }

    obs_transform_info info{};
    info.alignment = OBS_ALIGN_CENTER;
    info.bounds_type = OBS_BOUNDS_NONE;
    info.scale = {s, s};
    info.pos = {cx, cy};
    obs_inputswitcher::compat::setTransformCropToBounds(info, false);
    obs_inputswitcher::compat::sceneItemSetInfo(mainItem_, &info);
}

void VerticalProgramManager::resolveSourceDims(obs_source_t *src, float &srcW, float &srcH) const
{
    srcW = src ? static_cast<float>(obs_source_get_width(src)) : 0.0f;
    srcH = src ? static_cast<float>(obs_source_get_height(src)) : 0.0f;
    if ((srcW <= 0.0f || srcH <= 0.0f) && src) {
        const char *id = obs_source_get_id(src);
        if (id && std::strcmp(id, "browser_source") == 0) {
            OBSDataAutoRelease s = obs_source_get_settings(src);
            if (s) {
                const long long bw = obs_data_get_int(s.Get(), "width");
                const long long bh = obs_data_get_int(s.Get(), "height");
                if (bw > 0 && bh > 0) {
                    srcW = static_cast<float>(bw);
                    srcH = static_cast<float>(bh);
                }
            }
        }
    }
    if (srcW <= 0.0f || srcH <= 0.0f) {
        struct obs_video_info mainOvi {};
        if (obs_get_video_info(&mainOvi) && mainOvi.base_width > 0 && mainOvi.base_height > 0) {
            srcW = static_cast<float>(mainOvi.base_width);
            srcH = static_cast<float>(mainOvi.base_height);
        } else {
            srcW = 1920.0f;
            srcH = 1080.0f;
        }
    }
}

void VerticalProgramManager::enforceStageZOrder()
{
    if (!stageScene_) {
        return;
    }
    if (solidBgItem_) {
        obs_sceneitem_set_order(solidBgItem_, OBS_ORDER_MOVE_BOTTOM);
    }
    if (blurBgItem_) {
        obs_sceneitem_set_order(blurBgItem_, OBS_ORDER_MOVE_TOP);
    }
    if (blurTintItem_) {
        obs_sceneitem_set_order(blurTintItem_, OBS_ORDER_MOVE_TOP);
    }
    if (mainItem_) {
        obs_sceneitem_set_order(mainItem_, OBS_ORDER_MOVE_TOP);
    }
}

void VerticalProgramManager::applyOverlayItemTransform(obs_sceneitem_t *item,
                                                       obs_source_t *src,
                                                       bool fillOuter,
                                                       const VerticalOverlayTransform &rawTr)
{
    if (!item) {
        return;
    }
    const VerticalOverlayTransform tr = clampOverlayTransform(rawTr);
    const float W = static_cast<float>(config_.width);
    const float H = static_cast<float>(config_.height);
    float srcW = 1920.0f;
    float srcH = 1080.0f;
    resolveSourceDims(src, srcW, srcH);

    const bool isNativePortrait = (srcH > srcW);
    const float baseScale = (fillOuter && !isNativePortrait)
        ? std::max(W / srcW, H / srcH)
        : std::min(W / srcW, H / srcH);
    const float s = tr.custom ? (baseScale * tr.scale) : baseScale;

    struct obs_sceneitem_crop crop {};
    if (tr.custom) {
        crop.left = static_cast<int>(std::max(0L, std::lround(srcW * tr.cropLeft)));
        crop.right = static_cast<int>(std::max(0L, std::lround(srcW * tr.cropRight)));
        crop.top = static_cast<int>(std::max(0L, std::lround(srcH * tr.cropTop)));
        crop.bottom = static_cast<int>(std::max(0L, std::lround(srcH * tr.cropBottom)));
    }
    obs_sceneitem_set_crop(item, &crop);

    const float cx = tr.custom ? (tr.posX * W) : (W * 0.5f);
    const float cy = tr.custom ? (tr.posY * H) : (H * 0.5f);

    obs_transform_info info{};
    info.pos = {cx, cy};
    info.scale = {s, s};
    info.alignment = OBS_ALIGN_CENTER;
    info.bounds_type = OBS_BOUNDS_NONE;
    obs_inputswitcher::compat::setTransformCropToBounds(info, false);
    obs_inputswitcher::compat::sceneItemSetInfo(item, &info);
}

namespace {

void ensureItemFadeTransitions(obs_sceneitem_t *item, uint32_t durationMs)
{
    if (!item) {
        return;
    }
    if (!obs_sceneitem_get_transition(item, true)) {
        OBSSourceAutoRelease showTr = obs_source_create_private(
            "fade_transition", "InputSwitcher_V_FadeShow", nullptr);
        if (showTr) {
            obs_sceneitem_set_transition(item, true, showTr.Get());
        }
    }
    obs_sceneitem_set_transition_duration(item, true, durationMs);

    if (!obs_sceneitem_get_transition(item, false)) {
        OBSSourceAutoRelease hideTr = obs_source_create_private(
            "fade_transition", "InputSwitcher_V_FadeHide", nullptr);
        if (hideTr) {
            obs_sceneitem_set_transition(item, false, hideTr.Get());
        }
    }
    obs_sceneitem_set_transition_duration(item, false, durationMs);
}

} // namespace

void VerticalProgramManager::syncAllVerticalDsks()
{
    for (int i = 0; i < kDskCount; ++i) {
        syncVerticalDskSlot(i, true);
    }
    emit dskStateChanged();
}

void VerticalProgramManager::syncVerticalDskSlot(int slot, bool instant)
{
    if (slot < 0 || slot >= kDskCount || !canvas_ || inSceneCollectionCleanup_) {
        return;
    }
    const size_t idx = static_cast<size_t>(slot);
    obs_scene_t *dskScene = dskLayerScenes_[idx];
    if (!dskScene) {
        return;
    }
    const VerticalDskSlotConfig &dskCfg = config_.dskSlots[idx];
    const bool proAllowed = (slot < obs_inputswitcher::license_gate::kFreeDskSlots) ||
                            hasProVerticalCapabilities();
    const bool horizActive = proAllowed && dskEngine_ && dskEngine_->isSlotActive(slot);

    OBSSourceAutoRelease targetSrc;
    bool fillOuter = false;
    bool needsRecheck = false;
    if (horizActive && dskCfg.mode == VerticalDskMode::MirrorHorizontal && dskEngine_) {
        targetSrc = OBSGetStrongRef(dskEngine_->slotScene(slot));
        fillOuter = false;
    } else if (horizActive && dskCfg.mode == VerticalDskMode::LinkedVerticalInput) {
        targetSrc = resolveVerticalSourceByName(dskCfg.linkedSceneName, &needsRecheck);
        fillOuter = true;
    }
    if (needsRecheck) {
        scheduleDelayedPortraitRecheck();
    }

    obs_sceneitem_t *&item = vDskItems_[idx];
    OBSWeakSource &weak = vDskCurrentWeak_[idx];

    if (targetSrc) {
        OBSSourceAutoRelease prevSrc = OBSGetStrongRef(weak);
        const bool isNewItem = (!item || prevSrc.Get() != targetSrc.Get());
        if (isNewItem) {
            removeStageOverlayItem(item, weak);
            item = obs_scene_add(dskScene, targetSrc.Get());
            weak = item ? OBSGetWeakRef(targetSrc.Get()) : nullptr;
            if (item && !instant) {
                obs_sceneitem_set_transition(item, true, nullptr);
                obs_sceneitem_set_visible(item, false);
            }
        }
        if (item) {
            applyOverlayItemTransform(item, targetSrc.Get(), fillOuter, dskCfg.transform);
            if (instant) {
                obs_sceneitem_set_transition(item, true, nullptr);
                obs_sceneitem_set_transition(item, false, nullptr);
            } else {
                ensureItemFadeTransitions(item, DskEngine::kDefaultFadeMs);
            }
            obs_sceneitem_set_visible(item, true);
            vDskActive_[idx] = true;
        } else {
            vDskActive_[idx] = false;
        }
    } else {
        if (item) {
            if (instant) {
                removeStageOverlayItem(item, weak);
            } else {
                ensureItemFadeTransitions(item, DskEngine::kDefaultFadeMs);
                obs_sceneitem_set_visible(item, false);
            }
        }
        vDskActive_[idx] = false;
    }
}

void VerticalProgramManager::syncIndependentOverlay(bool instant)
{
    if (!canvas_ || !overlayLayerScene_ || inSceneCollectionCleanup_) {
        return;
    }
    OBSSourceAutoRelease targetSrc;
    bool needsRecheck = false;
    if (hasProVerticalCapabilities() && config_.independentOverlayActive &&
        !config_.independentOverlaySceneName.isEmpty()) {
        targetSrc = resolveVerticalSourceByName(config_.independentOverlaySceneName, &needsRecheck);
    }
    if (needsRecheck) {
        scheduleDelayedPortraitRecheck();
    }

    if (targetSrc) {
        OBSSourceAutoRelease prevSrc = OBSGetStrongRef(vOverlayCurrentWeak_);
        const bool isNewItem = (!vOverlayItem_ || prevSrc.Get() != targetSrc.Get());
        if (isNewItem) {
            removeStageOverlayItem(vOverlayItem_, vOverlayCurrentWeak_);
            vOverlayItem_ = obs_scene_add(overlayLayerScene_, targetSrc.Get());
            vOverlayCurrentWeak_ = vOverlayItem_ ? OBSGetWeakRef(targetSrc.Get()) : nullptr;
            if (vOverlayItem_ && !instant) {
                obs_sceneitem_set_transition(vOverlayItem_, true, nullptr);
                obs_sceneitem_set_visible(vOverlayItem_, false);
            }
        }
        if (vOverlayItem_) {
            applyOverlayItemTransform(vOverlayItem_, targetSrc.Get(), true, config_.independentOverlayTransform);
            if (instant) {
                obs_sceneitem_set_transition(vOverlayItem_, true, nullptr);
                obs_sceneitem_set_transition(vOverlayItem_, false, nullptr);
            } else {
                ensureItemFadeTransitions(vOverlayItem_, DskEngine::kDefaultFadeMs);
            }
            obs_sceneitem_set_visible(vOverlayItem_, true);
        }
    } else if (vOverlayItem_) {
        if (instant) {
            removeStageOverlayItem(vOverlayItem_, vOverlayCurrentWeak_);
        } else {
            ensureItemFadeTransitions(vOverlayItem_, DskEngine::kDefaultFadeMs);
            obs_sceneitem_set_visible(vOverlayItem_, false);
        }
    }
}

bool VerticalProgramManager::isVerticalDskActive(int slot) const
{
    if (slot < 0 || slot >= kDskCount) {
        return false;
    }
    if (slot >= obs_inputswitcher::license_gate::kFreeDskSlots && !hasProVerticalCapabilities()) {
        return false;
    }
    return vDskActive_[static_cast<size_t>(slot)];
}

void VerticalProgramManager::setResolution(int width, int height)
{
    if (hasActiveOutputs()) {
        blog(LOG_WARNING,
             "[InputSwitcher] Ignoring vertical resolution change while vertical outputs are active");
        return;
    }
    const int w = makeEvenDimension(width, kMinWidth, kMaxWidth);
    const int h = makeEvenDimension(height, kMinHeight, kMaxHeight);
    if (config_.width == w && config_.height == h) {
        return;
    }
    config_.width = w;
    config_.height = h;
    savePreferences();

    if (canvas_) {
        struct obs_video_info ovi {};
        if (obs_canvas_get_video_info(canvas_, &ovi)) {
            ovi.base_width = static_cast<uint32_t>(w);
            ovi.base_height = static_cast<uint32_t>(h);
            ovi.output_width = static_cast<uint32_t>(w);
            ovi.output_height = static_cast<uint32_t>(h);
            obs_canvas_reset_video(canvas_, &ovi);
        }
        rebuildStageItems();
        syncAllVerticalDsks();
        syncIndependentOverlay(true);
    }
    emit configChanged();
}

void VerticalProgramManager::setSourceMode(VerticalSourceMode mode)
{
    if (config_.sourceMode == mode) {
        return;
    }
    config_.sourceMode = mode;
    savePreferences();
    if (canvas_) {
        rebuildStageItems();
    }
    emit configChanged();
}

void VerticalProgramManager::setFixedInputName(const QString &sceneName)
{
    if (config_.fixedInputName == sceneName) {
        return;
    }
    config_.fixedInputName = sceneName;
    savePreferences();
    if (canvas_ && config_.sourceMode == VerticalSourceMode::FixedInput) {
        rebuildStageItems();
    }
    emit configChanged();
}

void VerticalProgramManager::setGlobalFraming(const VerticalFramingConfig &framing)
{
    const VerticalFramingConfig clamped = clampFraming(framing);
    if (config_.globalFraming == clamped) {
        return;
    }
    config_.globalFraming = clamped;
    savePreferences();
    if (canvas_) {
        OBSSourceAutoRelease main = OBSGetStrongRef(currentMainWeak_);
        applyFramingTransform(main.Get());
    }
    emit configChanged();
}

void VerticalProgramManager::setSafeZone(VerticalSafeZonePreset preset)
{
    if (config_.safeZone == preset) {
        return;
    }
    config_.safeZone = preset;
    savePreferences();
    emit configChanged();
}

bool VerticalProgramManager::hasInputOverride(const QString &sceneName) const
{
    auto it = config_.inputOverrides.constFind(sceneName);
    return it != config_.inputOverrides.constEnd() && it.value().enabled;
}

VerticalInputOverride VerticalProgramManager::inputOverride(const QString &sceneName) const
{
    auto it = config_.inputOverrides.constFind(sceneName);
    if (it != config_.inputOverrides.constEnd()) {
        return it.value();
    }
    VerticalInputOverride ov;
    ov.enabled = false;
    ov.framing = config_.globalFraming;
    return ov;
}

void VerticalProgramManager::setInputOverride(const QString &sceneName, const VerticalInputOverride &ov)
{
    if (sceneName.trimmed().isEmpty()) {
        return;
    }
    if (ov.enabled && !hasProVerticalCapabilities()) {
        return;
    }
    VerticalInputOverride clean = ov;
    clean.framing = clampFraming(clean.framing);
    config_.inputOverrides.insert(sceneName, clean);
    savePreferences();
    if (canvas_ && sceneName == activeProgramSceneName()) {
        rebuildStageItems();
    }
    emit configChanged();
}

void VerticalProgramManager::removeInputOverride(const QString &sceneName)
{
    if (config_.inputOverrides.remove(sceneName) == 0) {
        return;
    }
    savePreferences();
    if (canvas_ && sceneName == activeProgramSceneName()) {
        rebuildStageItems();
    }
    emit configChanged();
}

VerticalFramingConfig VerticalProgramManager::effectiveFramingForActiveSource(bool *usingOverrideOut) const
{
    if (hasProVerticalCapabilities()) {
        const QString activeName = activeProgramSceneName();
        if (!activeName.isEmpty()) {
            auto it = config_.inputOverrides.constFind(activeName);
            if (it != config_.inputOverrides.constEnd() && it.value().enabled) {
                if (usingOverrideOut) {
                    *usingOverrideOut = true;
                }
                return it.value().framing;
            }
        }
    }
    if (usingOverrideOut) {
        *usingOverrideOut = false;
    }
    return config_.globalFraming;
}

void VerticalProgramManager::setActiveFramingQuick(const VerticalFramingConfig &framing,
                                                   bool applyToCurrentInputOverride)
{
    const VerticalFramingConfig clamped = clampFraming(framing);
    const QString activeName = activeProgramSceneName();
    if (applyToCurrentInputOverride && hasProVerticalCapabilities() && !activeName.isEmpty()) {
        VerticalInputOverride ov = inputOverride(activeName);
        ov.enabled = true;
        ov.framing = clamped;
        config_.inputOverrides.insert(activeName, ov);
    } else {
        config_.globalFraming = clamped;
    }
    savePreferences();
    if (canvas_) {
        OBSSourceAutoRelease main = OBSGetStrongRef(currentMainWeak_);
        applyFramingTransform(main.Get());
    }
    emit configChanged();
}

VerticalItemGeometry VerticalProgramManager::itemGeometry(VerticalEditTargetKind kind) const
{
    VerticalItemGeometry geom;
    geom.kind = kind;
    if (!canvas_ || config_.width <= 0 || config_.height <= 0) {
        return geom;
    }

    const float W = static_cast<float>(config_.width);
    const float H = static_cast<float>(config_.height);

    if (kind == VerticalEditTargetKind::Main) {
        if (!mainItem_) {
            return geom;
        }
        OBSSourceAutoRelease src = OBSGetStrongRef(currentMainWeak_);
        float srcW = 1920.0f;
        float srcH = 1080.0f;
        resolveSourceDims(src.Get(), srcW, srcH);

        const VerticalFramingConfig f = effectiveFramingForActiveSource(nullptr);
        const float baseScale = (f.mode == VerticalFramingMode::CropFill)
            ? std::max(W / srcW, H / srcH)
            : std::min(W / srcW, H / srcH);
        const float zoom = std::clamp(f.zoom, 0.25f, 3.0f);
        const float s = baseScale * zoom;

        const float cropL = static_cast<float>(std::max(0L, std::lround(srcW * f.cropLeft)));
        const float cropR = static_cast<float>(std::max(0L, std::lround(srcW * f.cropRight)));
        const float cropT = static_cast<float>(std::max(0L, std::lround(srcH * f.cropTop)));
        const float cropB = static_cast<float>(std::max(0L, std::lround(srcH * f.cropBottom)));
        const float visW = std::max(1.0f, srcW - cropL - cropR);
        const float visH = std::max(1.0f, srcH - cropT - cropB);
        const float drawW = visW * s;
        const float drawH = visH * s;

        float cx = W * 0.5f;
        float cy = H * 0.5f;
        if (f.freePosition) {
            cx = f.posX * W;
            cy = f.posY * H;
        } else {
            const float panXNorm = std::clamp(f.panX / 100.0f, -1.0f, 1.0f);
            const float panYNorm = std::clamp(f.panY / 100.0f, -1.0f, 1.0f);
            const float travelX = std::abs(drawW - W) * 0.5f;
            const float travelY = std::abs(drawH - H) * 0.5f;
            cx = W * 0.5f - panXNorm * travelX;
            cy = H * 0.5f - panYNorm * travelY;
        }

        geom.active = true;
        geom.srcWidth = srcW;
        geom.srcHeight = srcH;
        geom.baseScale = baseScale;
        geom.scale = zoom;
        geom.cropLeft = f.cropLeft;
        geom.cropRight = f.cropRight;
        geom.cropTop = f.cropTop;
        geom.cropBottom = f.cropBottom;
        geom.canvasRect = QRectF(cx - drawW * 0.5f, cy - drawH * 0.5f, drawW, drawH);
        return geom;
    }

    auto fillOverlayGeom = [&](obs_sceneitem_t *item,
                               const OBSWeakSource &weak,
                               bool fillOuter,
                               const VerticalOverlayTransform &rawTr) {
        if (!item) {
            return;
        }
        OBSSourceAutoRelease src = OBSGetStrongRef(weak);
        if (!src) {
            return;
        }
        const VerticalOverlayTransform tr = clampOverlayTransform(rawTr);
        float srcW = 1920.0f;
        float srcH = 1080.0f;
        resolveSourceDims(src.Get(), srcW, srcH);

        const bool isNativePortrait = (srcH > srcW);
        const float baseScale = (fillOuter && !isNativePortrait)
            ? std::max(W / srcW, H / srcH)
            : std::min(W / srcW, H / srcH);
        const float relScale = tr.custom ? tr.scale : 1.0f;
        const float s = baseScale * relScale;

        const float cL = tr.custom ? tr.cropLeft : 0.0f;
        const float cR = tr.custom ? tr.cropRight : 0.0f;
        const float cT = tr.custom ? tr.cropTop : 0.0f;
        const float cB = tr.custom ? tr.cropBottom : 0.0f;
        const float cropL = static_cast<float>(std::max(0L, std::lround(srcW * cL)));
        const float cropR = static_cast<float>(std::max(0L, std::lround(srcW * cR)));
        const float cropT = static_cast<float>(std::max(0L, std::lround(srcH * cT)));
        const float cropB = static_cast<float>(std::max(0L, std::lround(srcH * cB)));
        const float visW = std::max(1.0f, srcW - cropL - cropR);
        const float visH = std::max(1.0f, srcH - cropT - cropB);
        const float drawW = visW * s;
        const float drawH = visH * s;
        const float cx = tr.custom ? (tr.posX * W) : (W * 0.5f);
        const float cy = tr.custom ? (tr.posY * H) : (H * 0.5f);

        geom.active = true;
        geom.srcWidth = srcW;
        geom.srcHeight = srcH;
        geom.baseScale = baseScale;
        geom.scale = relScale;
        geom.cropLeft = cL;
        geom.cropRight = cR;
        geom.cropTop = cT;
        geom.cropBottom = cB;
        geom.canvasRect = QRectF(cx - drawW * 0.5f, cy - drawH * 0.5f, drawW, drawH);
    };

    if (kind == VerticalEditTargetKind::Overlay) {
        if (config_.independentOverlayActive && vOverlayItem_) {
            fillOverlayGeom(vOverlayItem_, vOverlayCurrentWeak_, true, config_.independentOverlayTransform);
        }
        return geom;
    }

    const int slot = static_cast<int>(kind) - static_cast<int>(VerticalEditTargetKind::Dsk1);
    if (slot >= 0 && slot < kDskCount && vDskActive_[static_cast<size_t>(slot)]) {
        const auto &dc = config_.dskSlots[static_cast<size_t>(slot)];
        const bool fillOuter = (dc.mode == VerticalDskMode::LinkedVerticalInput);
        fillOverlayGeom(vDskItems_[static_cast<size_t>(slot)],
                        vDskCurrentWeak_[static_cast<size_t>(slot)],
                        fillOuter,
                        dc.transform);
    }
    return geom;
}

QList<VerticalItemGeometry> VerticalProgramManager::interactiveItemGeometries() const
{
    QList<VerticalItemGeometry> list;
    const VerticalItemGeometry mainG = itemGeometry(VerticalEditTargetKind::Main);
    if (mainG.active) {
        list.push_back(mainG);
    }
    for (int i = 0; i < kDskCount; ++i) {
        const auto kind = static_cast<VerticalEditTargetKind>(
            static_cast<int>(VerticalEditTargetKind::Dsk1) + i);
        const VerticalItemGeometry g = itemGeometry(kind);
        if (g.active) {
            list.push_back(g);
        }
    }
    const VerticalItemGeometry ovG = itemGeometry(VerticalEditTargetKind::Overlay);
    if (ovG.active) {
        list.push_back(ovG);
    }
    return list;
}

void VerticalProgramManager::setMainDirectTransform(float posX,
                                                    float posY,
                                                    float zoom,
                                                    float cropL,
                                                    float cropR,
                                                    float cropT,
                                                    float cropB,
                                                    bool applyToCurrentInputOverride,
                                                    bool persist)
{
    bool usingOv = false;
    VerticalFramingConfig next = effectiveFramingForActiveSource(&usingOv);
    next.freePosition = true;
    next.posX = posX;
    next.posY = posY;
    next.zoom = zoom;
    next.cropLeft = cropL;
    next.cropRight = cropR;
    next.cropTop = cropT;
    next.cropBottom = cropB;
    next = clampFraming(next);

    // Back-compute Pan X/Y so sliders stay visually synced when feasible.
    if (config_.width > 0 && config_.height > 0) {
        const float W = static_cast<float>(config_.width);
        const float H = static_cast<float>(config_.height);
        OBSSourceAutoRelease mainSrc = OBSGetStrongRef(currentMainWeak_);
        float srcW = 1920.0f;
        float srcH = 1080.0f;
        resolveSourceDims(mainSrc.Get(), srcW, srcH);
        const float baseScale = (next.mode == VerticalFramingMode::CropFill)
            ? std::max(W / srcW, H / srcH)
            : std::min(W / srcW, H / srcH);
        const float s = baseScale * next.zoom;
        const float visW = std::max(1.0f, srcW * (1.0f - next.cropLeft - next.cropRight));
        const float visH = std::max(1.0f, srcH * (1.0f - next.cropTop - next.cropBottom));
        const float travelX = std::abs(visW * s - W) * 0.5f;
        const float travelY = std::abs(visH * s - H) * 0.5f;
        next.panX = (travelX > 1.0f)
            ? std::clamp(((W * 0.5f) - (next.posX * W)) / travelX * 100.0f, -100.0f, 100.0f)
            : 0.0f;
        next.panY = (travelY > 1.0f)
            ? std::clamp(((H * 0.5f) - (next.posY * H)) / travelY * 100.0f, -100.0f, 100.0f)
            : 0.0f;
    }

    const QString activeName = activeProgramSceneName();
    if ((applyToCurrentInputOverride || usingOv) && !activeName.isEmpty()) {
        VerticalInputOverride ov = inputOverride(activeName);
        ov.enabled = true;
        ov.framing = next;
        config_.inputOverrides.insert(activeName, ov);
    } else {
        config_.globalFraming = next;
    }

    if (canvas_) {
        OBSSourceAutoRelease main = OBSGetStrongRef(currentMainWeak_);
        applyFramingTransform(main.Get());
    }
    if (persist) {
        savePreferences();
        emit configChanged();
    }
}

void VerticalProgramManager::resetMainTransform(bool applyToCurrentInputOverride)
{
    bool usingOv = false;
    VerticalFramingConfig next = effectiveFramingForActiveSource(&usingOv);
    next.panX = 0.0f;
    next.panY = 0.0f;
    next.zoom = 1.0f;
    next.freePosition = false;
    next.posX = 0.5f;
    next.posY = 0.5f;
    next.cropLeft = 0.0f;
    next.cropRight = 0.0f;
    next.cropTop = 0.0f;
    next.cropBottom = 0.0f;
    setActiveFramingQuick(next, applyToCurrentInputOverride || usingOv);
}

void VerticalProgramManager::setDskTransform(int slot, const VerticalOverlayTransform &tr, bool persist)
{
    if (slot < 0 || slot >= kDskCount) {
        return;
    }
    const size_t idx = static_cast<size_t>(slot);
    VerticalOverlayTransform clean = clampOverlayTransform(tr);
    clean.custom = true;
    config_.dskSlots[idx].transform = clean;

    if (canvas_ && vDskItems_[idx] && vDskActive_[idx]) {
        OBSSourceAutoRelease src = OBSGetStrongRef(vDskCurrentWeak_[idx]);
        const bool fillOuter = (config_.dskSlots[idx].mode == VerticalDskMode::LinkedVerticalInput);
        applyOverlayItemTransform(vDskItems_[idx], src.Get(), fillOuter, clean);
    }
    if (persist) {
        savePreferences();
        emit configChanged();
    }
}

void VerticalProgramManager::resetDskTransform(int slot)
{
    if (slot < 0 || slot >= kDskCount) {
        return;
    }
    const size_t idx = static_cast<size_t>(slot);
    config_.dskSlots[idx].transform = VerticalOverlayTransform{};
    if (canvas_ && vDskItems_[idx] && vDskActive_[idx]) {
        OBSSourceAutoRelease src = OBSGetStrongRef(vDskCurrentWeak_[idx]);
        const bool fillOuter = (config_.dskSlots[idx].mode == VerticalDskMode::LinkedVerticalInput);
        applyOverlayItemTransform(vDskItems_[idx], src.Get(), fillOuter, config_.dskSlots[idx].transform);
    }
    savePreferences();
    emit configChanged();
}

void VerticalProgramManager::setIndependentOverlayTransform(const VerticalOverlayTransform &tr, bool persist)
{
    VerticalOverlayTransform clean = clampOverlayTransform(tr);
    clean.custom = true;
    config_.independentOverlayTransform = clean;

    if (canvas_ && vOverlayItem_ && config_.independentOverlayActive) {
        OBSSourceAutoRelease src = OBSGetStrongRef(vOverlayCurrentWeak_);
        applyOverlayItemTransform(vOverlayItem_, src.Get(), true, clean);
    }
    if (persist) {
        savePreferences();
        emit configChanged();
    }
}

void VerticalProgramManager::resetIndependentOverlayTransform()
{
    config_.independentOverlayTransform = VerticalOverlayTransform{};
    if (canvas_ && vOverlayItem_ && config_.independentOverlayActive) {
        OBSSourceAutoRelease src = OBSGetStrongRef(vOverlayCurrentWeak_);
        applyOverlayItemTransform(vOverlayItem_, src.Get(), true, config_.independentOverlayTransform);
    }
    savePreferences();
    emit configChanged();
}

void VerticalProgramManager::flushPreferences()
{
    savePreferences();
    emit configChanged();
}

VerticalDskSlotConfig VerticalProgramManager::dskSlotConfig(int slot) const
{
    if (slot < 0 || slot >= kDskCount) {
        return {};
    }
    return config_.dskSlots[static_cast<size_t>(slot)];
}

void VerticalProgramManager::setDskSlotConfig(int slot, const VerticalDskSlotConfig &cfg)
{
    if (slot < 0 || slot >= kDskCount) {
        return;
    }
    if (slot >= obs_inputswitcher::license_gate::kFreeDskSlots &&
        cfg.mode != VerticalDskMode::Disabled &&
        !hasProVerticalCapabilities()) {
        return;
    }
    config_.dskSlots[static_cast<size_t>(slot)] = cfg;
    savePreferences();
    if (canvas_) {
        syncVerticalDskSlot(slot, false);
        emit dskStateChanged();
    }
    emit configChanged();
}

void VerticalProgramManager::setIndependentOverlayScene(const QString &sceneName)
{
    if (config_.independentOverlaySceneName == sceneName) {
        return;
    }
    config_.independentOverlaySceneName = sceneName;
    if (sceneName.isEmpty()) {
        config_.independentOverlayActive = false;
    }
    savePreferences();
    if (canvas_) {
        syncIndependentOverlay(false);
    }
    emit configChanged();
}

void VerticalProgramManager::setIndependentOverlayActive(bool active)
{
    const bool pro = hasProVerticalCapabilities();
    if (active && !pro) {
        if (config_.independentOverlayActive) {
            config_.independentOverlayActive = false;
            savePreferences();
            if (canvas_) {
                syncIndependentOverlay(false);
            }
            emit configChanged();
        }
        return;
    }
    const bool eff = active && pro && !config_.independentOverlaySceneName.isEmpty();
    if (config_.independentOverlayActive == eff) {
        return;
    }
    config_.independentOverlayActive = eff;
    savePreferences();
    if (canvas_) {
        syncIndependentOverlay(false);
    }
    emit configChanged();
}

void VerticalProgramManager::toggleIndependentOverlay()
{
    setIndependentOverlayActive(!config_.independentOverlayActive);
}

QStringList VerticalProgramManager::availableSceneNames() const
{
    QStringList names;
    struct obs_frontend_source_list list = {};
    obs_frontend_get_scenes(&list);
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *src = list.sources.array[i];
        if (!src) {
            continue;
        }
        const char *raw = obs_source_get_name(src);
        const QString name = raw ? QString::fromUtf8(raw) : QString();
        if (!name.isEmpty()) {
            names.push_back(name);
        }
    }
    obs_frontend_source_list_free(&list);
    return names;
}

bool VerticalProgramManager::takeLatestPreviewFrame(QImage &out)
{
    if (!renderState_) {
        return false;
    }
    std::lock_guard<std::mutex> lock(renderState_->imageMutex);
    if (renderState_->latestFrame.isNull()) {
        return false;
    }
    out.swap(renderState_->latestFrame);
    return true;
}

void VerticalProgramManager::notifyPreviewFrameReady()
{
    if (renderState_) {
        renderState_->framePending.store(false, std::memory_order_release);
    }
    emit previewFrameAvailable();
}

void VerticalProgramManager::onHorizontalDskSlotChanged(int slot)
{
    if (canvas_) {
        syncVerticalDskSlot(slot, false);
        emit dskStateChanged();
    }
}

void VerticalProgramManager::onHorizontalDskSlotsChanged()
{
    if (canvas_) {
        syncAllVerticalDsks();
    }
}

void VerticalProgramManager::handleSourceRenamed(const QString &oldName, const QString &newName)
{
    if (oldName.isEmpty() || newName.isEmpty() || oldName == newName) {
        return;
    }
    bool changed = false;
    if (config_.fixedInputName == oldName) {
        config_.fixedInputName = newName;
        changed = true;
    }
    if (config_.independentOverlaySceneName == oldName) {
        config_.independentOverlaySceneName = newName;
        changed = true;
    }
    for (auto &d : config_.dskSlots) {
        if (d.linkedSceneName == oldName) {
            d.linkedSceneName = newName;
            changed = true;
        }
    }
    if (config_.inputOverrides.contains(oldName)) {
        VerticalInputOverride ov = config_.inputOverrides.take(oldName);
        config_.inputOverrides.insert(newName, ov);
        changed = true;
    }
    for (auto it = config_.inputOverrides.begin(); it != config_.inputOverrides.end(); ++it) {
        if (it.value().alternateSceneName == oldName) {
            it.value().alternateSceneName = newName;
            changed = true;
        }
    }
    if (changed) {
        savePreferences();
        if (canvas_) {
            rebuildStageItems();
            syncAllVerticalDsks();
            syncIndependentOverlay(true);
        }
        emit configChanged();
    }
}

void VerticalProgramManager::savePreferences() const
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    const QByteArray bytes = serializeConfigToJson(config_);
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QStringLiteral("%1%2").arg(QString::fromLatin1(kSettingsKeyPrefix),
                                                 currentCollectionHashKey()),
                      QString::fromUtf8(bytes));
}

void VerticalProgramManager::loadPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QByteArray bytes = settings.value(
        QStringLiteral("%1%2").arg(QString::fromLatin1(kSettingsKeyPrefix),
                                   currentCollectionHashKey())).toByteArray();
    if (!bytes.isEmpty()) {
        VerticalProgramConfig loaded;
        if (deserializeConfigFromJson(bytes, loaded)) {
            config_ = std::move(loaded);
            emit configChanged();
        }
    }
}

void VerticalProgramManager::applySavedData(obs_data_t *root)
{
    if (!root) {
        return;
    }
    const char *raw = obs_data_get_string(root, kSaveKey);
    if (!raw || raw[0] == '\0') {
        return;
    }
    VerticalProgramConfig loaded;
    if (deserializeConfigFromJson(QByteArray(raw), loaded)) {
        config_ = std::move(loaded);
        loadedFromObsDataThisCollection_ = true;
        savePreferences();
        emit configChanged();
    }
}

void VerticalProgramManager::writeSaveData(obs_data_t *root) const
{
    if (!root) {
        return;
    }
    const QByteArray bytes = serializeConfigToJson(config_);
    obs_data_set_string(root, kSaveKey, bytes.constData());
}

void VerticalProgramManager::onSaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("VerticalProgramManager::onSaveCallback", [saveData, saving, privateData]() {
        if (!saveData) {
            return;
        }
        VerticalProgramManager *self = privateData
            ? static_cast<VerticalProgramManager *>(privateData)
            : s_activeManager.data();
        if (!saving && (!self || self->shutDown_.load(std::memory_order_acquire))) {
            const char *raw = obs_data_get_string(saveData, kSaveKey);
            if (raw && raw[0] != '\0') {
                const QByteArray copy(raw);
                if (static_cast<size_t>(copy.size()) <= obs_inputswitcher::kMaxSceneCollectionJsonBytes) {
                    s_pendingVerticalLoadedJson = copy;
                }
            }
            return;
        }
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        if (saving) {
            self->writeSaveData(saveData);
            self->savePreferences();
        } else {
            self->applySavedData(saveData);
        }
    });
}

void VerticalProgramManager::onSourceRenamed(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("VerticalProgramManager::onSourceRenamed", [privateData, cd]() {
        auto *self = static_cast<VerticalProgramManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) || !cd) {
            return;
        }
        const char *oldRaw = calldata_string(cd, "prev_name");
        const char *newRaw = calldata_string(cd, "new_name");
        if (!oldRaw || !newRaw) {
            return;
        }
        const QString oldName = QString::fromUtf8(oldRaw);
        const QString newName = QString::fromUtf8(newRaw);
        QPointer<VerticalProgramManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, oldName, newName]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->handleSourceRenamed(oldName, newName);
                }
            },
            Qt::QueuedConnection);
    });
}

void VerticalProgramManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("VerticalProgramManager::onFrontendEvent", [event, privateData]() {
        auto *self = static_cast<VerticalProgramManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_TRANSITION_CHANGED:
        case OBS_FRONTEND_EVENT_TRANSITION_STOPPED: {
            QPointer<VerticalProgramManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire) && guard->canvas_) {
                        guard->rebuildStageItems();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_RECORDING_STARTED:
        case OBS_FRONTEND_EVENT_RECORDING_STOPPING:
        case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
        case OBS_FRONTEND_EVENT_RECORDING_PAUSED:
        case OBS_FRONTEND_EVENT_RECORDING_UNPAUSED: {
            QPointer<VerticalProgramManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard, event]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->handleMainRecordingEvent(event);
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP:
            self->inSceneCollectionCleanup_ = true;
            self->loadedFromObsDataThisCollection_ = false;
            self->stopRecording(true);
            self->flushAllPendingRecTeardowns();
            self->stopEngine();
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED: {
            QPointer<VerticalProgramManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    guard->inSceneCollectionCleanup_ = false;
                    if (!guard->loadedFromObsDataThisCollection_) {
                        guard->loadPreferences();
                    }
                    if (guard->shouldEngineRun()) {
                        guard->ensureEngineStarted();
                    }
                    emit guard->configChanged();
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_RENAMED: {
            QPointer<VerticalProgramManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->savePreferences();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_EXIT:
            self->shutdown();
            break;

        default:
            break;
        }
    });
}
