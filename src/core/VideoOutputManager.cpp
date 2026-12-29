#include "core/VideoOutputManager.hpp"
#include "core/AudioBusManager.hpp"
#include "core/AudioOutputRouter.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"
#include "core/VerticalProgramManager.hpp"
#include "ui/ThemeStyle.hpp"

#include <graphics/vec4.h>
#include <util/base.h>
#include <util/platform.h>

#include <QAction>
#include <QCloseEvent>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QHideEvent>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMenu>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QScreen>
#include <QSettings>
#include <QShowEvent>
#include <QThread>
#include <QTimer>
#include <QWindow>

#include <algorithm>
#include <atomic>
#include <cmath>

namespace i18n = obs_inputswitcher::i18n;
#include <cstring>
#include <functional>
#include <mutex>

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kSettingsKey = "videoOutputs/configJsonV2";
constexpr const char *kSaveRootKey = "inputswitcher_video_outputs_v2";
constexpr uint32_t kProjMaxWidth = 1280;
constexpr uint32_t kProjMaxHeight = 720;
constexpr uint64_t kProjIntervalNs = 33'333'333ULL; // ~30 FPS para economizar readback GPU/RAM
constexpr size_t kMaxOutputSettingsJsonBytes = 65536; // 64 KiB

bool checkVideoOutputEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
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

QString defaultLabelForSlot(int slotIndex)
{
    return VideoOutputManager::isVirtualCamSlot(slotIndex)
        ? i18n::tr("VideoOutputs.VirtualCamera")
        : i18n::trFmt("Common.OutputN", slotIndex + 1);
}

bool isDefaultSlotLabel(int slotIndex, const QString &label)
{
    const QString trimmed = label.trimmed();
    if (trimmed.isEmpty()) {
        return true;
    }
    if (trimmed.compare(defaultLabelForSlot(slotIndex), Qt::CaseInsensitive) == 0) {
        return true;
    }
    if (VideoOutputManager::isVirtualCamSlot(slotIndex)) {
        return trimmed.compare(QStringLiteral("Virtual Camera"), Qt::CaseInsensitive) == 0 ||
               trimmed.compare(QString::fromUtf8("Câmera virtual"), Qt::CaseInsensitive) == 0 ||
               trimmed.compare(QStringLiteral("Camera virtual"), Qt::CaseInsensitive) == 0;
    }
    const int num = slotIndex + 1;
    return trimmed.compare(QStringLiteral("Output %1").arg(num), Qt::CaseInsensitive) == 0 ||
           trimmed.compare(QString::fromUtf8("Saída %1").arg(num), Qt::CaseInsensitive) == 0 ||
           trimmed.compare(QString::fromUtf8("Saida %1").arg(num), Qt::CaseInsensitive) == 0;
}

bool isVirtualOrHardwareVideoOutput(const QString &id, uint32_t flags)
{
    if (id.trimmed().isEmpty()) {
        return false;
    }
    if ((flags & OBS_OUTPUT_VIDEO) == 0) {
        return false;
    }
    if ((flags & (OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE)) != 0) {
        return false;
    }
    if (id.startsWith(QStringLiteral("test_"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("rtmp"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("ffmpeg"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("flv"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("mp4"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("replay"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("null"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("file"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("stream"), Qt::CaseInsensitive) ||
        id.contains(QStringLiteral("record"), Qt::CaseInsensitive)) {
        return false;
    }
    return true;
}

bool isSafePersistedOutputId(const QString &id)
{
    const QString trimmed = id.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }
    if (trimmed.startsWith(QStringLiteral("test_"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("rtmp"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("ffmpeg"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("flv"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("mp4"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("replay"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("null"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("file"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("stream"), Qt::CaseInsensitive) ||
        trimmed.contains(QStringLiteral("record"), Qt::CaseInsensitive)) {
        return false;
    }
    if (trimmed == QLatin1String(VideoOutputManager::kSrtOutputId)) {
        return true;
    }
    const QByteArray utf8 = trimmed.toUtf8();
    const uint32_t flags = obs_get_output_flags(utf8.constData());
    if (flags != 0) {
        return isVirtualOrHardwareVideoOutput(trimmed, flags);
    }
    return trimmed == QLatin1String("virtualcam_output");
}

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

QString extractHardwareConflictKey(const QString &obsOutputId, const QString &settingsJson)
{
    const QString trimmedId = obsOutputId.trimmed();
    if (trimmedId.isEmpty()) {
        return {};
    }
    if (trimmedId == QLatin1String("virtualcam_output")) {
        return QStringLiteral("virtualcam_output");
    }
    if (trimmedId == QLatin1String(VideoOutputManager::kSrtOutputId)) {
        const SrtOutputSettings s = VideoOutputManager::parseSrtSettings(settingsJson, 0);
        if (s.mode == QLatin1String("listener")) {
            return QStringLiteral("srt:listener:%1").arg(s.port);
        }
        const QString h = s.host.trimmed().toLower();
        return h.isEmpty()
            ? QString()
            : QStringLiteral("srt:%1:%2:%3:%4").arg(s.mode, h).arg(s.port).arg(s.streamId);
    }
    if (settingsJson.trimmed().isEmpty()) {
        return {};
    }

    OBSDataAutoRelease data = obs_inputswitcher::parseObsJsonBounded(
        settingsJson.toUtf8(), obs_inputswitcher::kMaxOutputSettingsJsonBytes);
    if (!data) {
        return {};
    }

    if (trimmedId.contains(QStringLiteral("decklink"), Qt::CaseInsensitive)) {
        const QString hash = QString::fromUtf8(obs_data_get_string(data, "device_hash")).trimmed();
        const QString name = QString::fromUtf8(obs_data_get_string(data, "device_name")).trimmed();
        const QString key = !hash.isEmpty() ? hash : name;
        return key.isEmpty() ? QString() : QStringLiteral("decklink:%1").arg(key);
    }

    if (trimmedId.contains(QStringLiteral("aja"), Qt::CaseInsensitive)) {
        const QString dev = QString::fromUtf8(obs_data_get_string(data, "device")).trimmed();
        const QString out = QString::fromUtf8(obs_data_get_string(data, "output")).trimmed();
        const QString io = QString::fromUtf8(obs_data_get_string(data, "io_select")).trimmed();
        const QString port = !out.isEmpty() ? out : io;
        if (dev.isEmpty()) {
            return {};
        }
        return port.isEmpty() ? QStringLiteral("aja:%1").arg(dev)
                              : QStringLiteral("aja:%1:%2").arg(dev, port);
    }

    if (trimmedId.contains(QStringLiteral("ndi"), Qt::CaseInsensitive)) {
        const QString ndiName = QString::fromUtf8(obs_data_get_string(data, "ndi_name")).trimmed();
        return ndiName.isEmpty() ? QString() : QStringLiteral("ndi:%1").arg(ndiName);
    }

    return {};
}

QString formatHardwareChannelSummary(const QString &obsOutputId, const QString &settingsJson)
{
    if (obsOutputId.trimmed() == QLatin1String(VideoOutputManager::kSrtOutputId)) {
        const SrtOutputSettings s = VideoOutputManager::parseSrtSettings(settingsJson, 0);
        QString modeLabel = QStringLiteral("Listener");
        QString endpoint = QStringLiteral(":%1").arg(s.port);
        if (s.mode == QLatin1String("caller")) {
            modeLabel = QStringLiteral("Caller");
            endpoint = QStringLiteral("%1:%2").arg(s.host.trimmed().isEmpty() ? QStringLiteral("?") : s.host.trimmed()).arg(s.port);
        } else if (s.mode == QLatin1String("rendezvous")) {
            modeLabel = QStringLiteral("Rendezvous");
            endpoint = QStringLiteral("%1:%2").arg(s.host.trimmed().isEmpty() ? QStringLiteral("?") : s.host.trimmed()).arg(s.port);
        }
        QStringList parts{modeLabel, endpoint, QStringLiteral("%1ms").arg(s.latencyMs),
                          QStringLiteral("%1 kbps").arg(s.videoBitrateKbps)};
        if (s.mode == QLatin1String("caller") && !s.streamId.trimmed().isEmpty()) {
            parts << QStringLiteral("ID:%1").arg(s.streamId.trimmed());
        }
        if (!s.passphrase.isEmpty()) {
            const int bits = (s.pbkeylen == 32) ? 256 : (s.pbkeylen == 24 ? 192 : 128);
            parts << QStringLiteral("AES-%1").arg(bits);
        }
        return parts.join(QStringLiteral(" • "));
    }

    if (settingsJson.trimmed().isEmpty()) {
        return {};
    }
    OBSDataAutoRelease data = obs_inputswitcher::parseObsJsonBounded(
        settingsJson.toUtf8(), obs_inputswitcher::kMaxOutputSettingsJsonBytes);
    if (!data) {
        return {};
    }

    QString primary;
    if (obsOutputId.contains(QStringLiteral("decklink"), Qt::CaseInsensitive)) {
        primary = QString::fromUtf8(obs_data_get_string(data, "device_name")).trimmed();
        if (primary.isEmpty()) {
            primary = QString::fromUtf8(obs_data_get_string(data, "device_hash")).trimmed();
        }
    } else if (obsOutputId.contains(QStringLiteral("aja"), Qt::CaseInsensitive)) {
        primary = QString::fromUtf8(obs_data_get_string(data, "device")).trimmed();
        const QString out = QString::fromUtf8(obs_data_get_string(data, "output")).trimmed();
        if (!primary.isEmpty() && !out.isEmpty()) {
            primary += QStringLiteral(" • %1").arg(out);
        }
    } else if (obsOutputId.contains(QStringLiteral("ndi"), Qt::CaseInsensitive)) {
        primary = QString::fromUtf8(obs_data_get_string(data, "ndi_name")).trimmed();
    } else {
        const char *candidates[] = {"device_name", "device", "ndi_name", "name"};
        for (const char *key : candidates) {
            const QString v = QString::fromUtf8(obs_data_get_string(data, key)).trimmed();
            if (!v.isEmpty()) {
                primary = v;
                break;
            }
        }
    }

    return primary;
}

void writeSlotConfigToObsData(obs_data_t *item, int idx, const VideoOutputSlotConfig &cfg)
{
    if (!item) {
        return;
    }
    obs_data_set_int(item, "index", idx);
    const QString persistedLabel = isDefaultSlotLabel(idx, cfg.label) ? QString() : cfg.label;
    obs_data_set_string(item, "label", persistedLabel.toUtf8().constData());
    obs_data_set_int(item, "sourceKind", static_cast<long long>(cfg.sourceKind));
    obs_data_set_string(item, "sourceName", cfg.sourceName.toUtf8().constData());
    obs_data_set_int(item, "dskMask", cfg.dskMask);
    obs_data_set_bool(item, "includeVerticalOverlay", cfg.includeVerticalOverlay);
    obs_data_set_int(item, "audioBus", cfg.audioBus);
    obs_data_set_int(item, "targetKind", static_cast<long long>(cfg.targetKind));
    obs_data_set_string(item, "screenName", cfg.screenName.toUtf8().constData());
    obs_data_set_string(item, "obsOutputId", cfg.obsOutputId.toUtf8().constData());
    obs_data_set_string(item, "obsOutputSettingsJson", cfg.obsOutputSettingsJson.toUtf8().constData());
    obs_data_set_bool(item, "autoStart", cfg.autoStart);
}

void readSlotConfigFromObsData(obs_data_t *item, int idx, VideoOutputSlotConfig &cfg)
{
    if (!item) {
        return;
    }
    cfg.index = idx;
    cfg.label = defaultLabelForSlot(idx);
    const char *lbl = obs_data_get_string(item, "label");
    if (lbl && *lbl) {
        const QString cleanLbl = obs_inputswitcher::sanitizeDisplayName(QString::fromUtf8(lbl), 64);
        if (!cleanLbl.isEmpty() && !isDefaultSlotLabel(idx, cleanLbl)) {
            cfg.label = cleanLbl;
        }
    }
    cfg.sourceKind = obs_inputswitcher::safeEnumFromInt(
        obs_data_get_int(item, "sourceKind"),
        VideoOutputSourceKind::Program,
        VideoOutputSourceKind::VerticalProgram,
        cfg.sourceKind);
    cfg.sourceName = QString::fromUtf8(obs_data_get_string(item, "sourceName"));
    if (obs_data_has_user_value(item, "dskMask")) {
        cfg.dskMask = static_cast<uint8_t>(obs_data_get_int(item, "dskMask") & 0x0F);
    } else {
        cfg.dskMask = 0x0F;
    }
    if (obs_data_has_user_value(item, "includeVerticalOverlay")) {
        cfg.includeVerticalOverlay = obs_data_get_bool(item, "includeVerticalOverlay");
    } else {
        cfg.includeVerticalOverlay = true;
    }
    cfg.audioBus = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(item, "audioBus"), 0, VideoOutputManager::kAudioBusCount - 1);
    cfg.targetKind = obs_inputswitcher::safeEnumFromInt(
        obs_data_get_int(item, "targetKind"),
        VideoOutputTargetKind::ScreenFullscreen,
        VideoOutputTargetKind::NetworkSrtNdi,
        cfg.targetKind);
    cfg.screenName = QString::fromUtf8(obs_data_get_string(item, "screenName"));
    bool outputConfigRejected = false;
    const QString loadedOutId = QString::fromUtf8(obs_data_get_string(item, "obsOutputId")).trimmed();
    if (loadedOutId.isEmpty() || !isSafePersistedOutputId(loadedOutId)) {
        if (!loadedOutId.isEmpty()) {
            outputConfigRejected = true;
            blog(LOG_WARNING, "[InputSwitcher] Rejected disallowed saved video output id '%s' on slot %d; autoStart disabled",
                 loadedOutId.toUtf8().constData(), idx + 1);
        }
        cfg.obsOutputId = VideoOutputManager::isVirtualCamSlot(idx)
            ? QStringLiteral("virtualcam_output")
            : QString();
    } else {
        cfg.obsOutputId = loadedOutId;
    }
    const QString loadedSettingsJson = QString::fromUtf8(obs_data_get_string(item, "obsOutputSettingsJson"));
    if (outputConfigRejected) {
        cfg.obsOutputSettingsJson.clear();
    } else if (!loadedSettingsJson.trimmed().isEmpty()) {
        const QByteArray jsonUtf8 = loadedSettingsJson.toUtf8();
        QString parseErr;
        OBSDataAutoRelease validated = obs_inputswitcher::parseObsJsonBounded(
            jsonUtf8, obs_inputswitcher::kMaxOutputSettingsJsonBytes, &parseErr);
        if (!validated) {
            blog(LOG_WARNING, "[InputSwitcher] Dropped invalid obsOutputSettingsJson on slot %d (%s)",
                 idx + 1, parseErr.toUtf8().constData());
            cfg.obsOutputSettingsJson.clear();
        } else {
            cfg.obsOutputSettingsJson = loadedSettingsJson;
        }
    } else {
        cfg.obsOutputSettingsJson.clear();
    }
    cfg.autoStart = outputConfigRejected ? false : obs_data_get_bool(item, "autoStart");
    if (!VideoOutputManager::isVirtualCamSlot(idx) &&
        cfg.targetKind == VideoOutputTargetKind::Hardware &&
        VideoOutputManager::isNetworkOutputId(cfg.obsOutputId)) {
        cfg.targetKind = VideoOutputTargetKind::NetworkSrtNdi;
    }
}

void destroyObsViewSafe(obs_view_t *&view)
{
    if (!view) {
        return;
    }
    for (uint32_t ch = 0; ch < 8; ++ch) {
        obs_view_set_source(view, ch, nullptr);
    }
    obs_view_remove(view);
    obs_view_destroy(view);
    view = nullptr;
}

} // namespace

struct VideoOutputManager::PendingOutputTeardown {
    QPointer<VideoOutputManager> owner;
    obs_output_t *output = nullptr;
    obs_encoder_t *videoEncoder = nullptr;
    obs_encoder_t *audioEncoder = nullptr;
    obs_service_t *service = nullptr;
    obs_view_t *outputView = nullptr;
    obs_canvas_t *outputCanvas = nullptr;
    bool holdsVerticalConsumer = false;
    OBSSignal stopSignal;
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
        destroyObsViewSafe(outputView);
        VerticalProgramManager::destroyFilteredCanvas(outputCanvas);
    }
};

struct VideoOutputManager::RenderSlotState {
    int slotIndex = 0;
    std::mutex viewMutex;
    obs_view_t *view = nullptr;
    obs_canvas_t *canvas = nullptr;
    uint32_t overrideBaseW = 0;
    uint32_t overrideBaseH = 0;
    bool isVertical = false;

    std::atomic<bool> alive{true};
    std::atomic<bool> visible{false};
    std::atomic<bool> framePending{false};

    std::mutex widgetMutex;
    VideoProjectionWindow *window = nullptr;

    std::mutex imageMutex;
    QImage latestFrame;
    QImage renderBuf; // Reutilizado na thread gráfica (triple-buffer swap sem realocação por frame)

    gs_texrender_t *texrender = nullptr;
    gs_stagesurf_t *stages[2] = {nullptr, nullptr};
    bool stageReady[2] = {false, false};
    uint32_t stageW = 0;
    uint32_t stageH = 0;
    int writeIdx = 0;
    uint64_t lastCaptureNs = 0;
};

namespace {

void destroyProjectionGraphics(VideoOutputManager::RenderSlotState &state)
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

class VideoOutputRenderHub {
public:
    static VideoOutputRenderHub &instance()
    {
        static VideoOutputRenderHub hub;
        return hub;
    }

    void addSlot(const std::shared_ptr<VideoOutputManager::RenderSlotState> &state)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (exiting_) {
            return;
        }
        states_.push_back(state);
        if (!callbackRegistered_) {
            obs_add_main_render_callback(&VideoOutputRenderHub::onMainRender, this);
            callbackRegistered_ = true;
        }
    }

    void shutdown()
    {
        std::vector<std::shared_ptr<VideoOutputManager::RenderSlotState>> remaining;
        bool needRemove = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            exiting_ = true;
            remaining.swap(states_);
            needRemove = callbackRegistered_;
            callbackRegistered_ = false;
        }

        if (needRemove) {
            obs_remove_main_render_callback(&VideoOutputRenderHub::onMainRender, this);
        }

        if (!remaining.empty() && obs_get_video() != nullptr) {
            obs_enter_graphics();
            for (const auto &state : remaining) {
                destroyProjectionGraphics(*state);
            }
            obs_leave_graphics();
        }
    }

private:
    VideoOutputRenderHub() = default;
    ~VideoOutputRenderHub() = default; // Desligamento determinístico via VideoOutputManager::shutdownRenderHub()

    static void onMainRender(void *param, uint32_t cx, uint32_t cy);

    std::mutex mutex_;
    std::vector<std::shared_ptr<VideoOutputManager::RenderSlotState>> states_;
    bool callbackRegistered_ = false;
    bool exiting_ = false;
};

QSize computeDefaultWindowSize(const QSize &aspectSize, QScreen *refScreen)
{
    const int srcW = (aspectSize.width() > 0) ? aspectSize.width() : 1920;
    const int srcH = (aspectSize.height() > 0) ? aspectSize.height() : 1080;
    const double aspect = static_cast<double>(srcW) / static_cast<double>(srcH);

    const QRect avail = refScreen ? refScreen->availableGeometry() : QRect(0, 0, 1920, 1080);
    const int maxW = std::max(240, static_cast<int>(std::floor(avail.width() * 0.85)));
    const int maxH = std::max(240, static_cast<int>(std::floor(avail.height() * 0.85)));

    int w = 960;
    int h = 540;
    if (srcH > srcW) {
        h = std::min(720, maxH);
        w = std::max(180, static_cast<int>(std::round(static_cast<double>(h) * aspect)));
        if (w > maxW) {
            w = maxW;
            h = std::max(180, static_cast<int>(std::round(static_cast<double>(w) / aspect)));
        }
    } else {
        w = std::min(960, maxW);
        h = std::max(180, static_cast<int>(std::round(static_cast<double>(w) / aspect)));
        if (h > maxH) {
            h = maxH;
            w = std::max(180, static_cast<int>(std::round(static_cast<double>(h) / aspect)));
        }
    }
    return QSize(w, h);
}

} // namespace

class VideoProjectionWindow final : public QWidget {
public:
    VideoProjectionWindow(VideoOutputManager *manager,
                          int slotIndex,
                          const std::shared_ptr<VideoOutputManager::RenderSlotState> &state,
                          QWidget *parent = nullptr)
        : QWidget(parent),
          manager_(manager),
          slotIndex_(slotIndex),
          state_(state)
    {
        setAttribute(Qt::WA_OpaquePaintEvent);
        ThemeStyle::applyAppIcon(this);
        setFocusPolicy(Qt::StrongFocus);
        setContextMenuPolicy(Qt::CustomContextMenu);
        connect(this, &QWidget::customContextMenuRequested, this, &VideoProjectionWindow::showContextMenu);
    }

    ~VideoProjectionWindow() override
    {
        if (state_) {
            state_->visible.store(false, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(state_->widgetMutex);
                state_->window = nullptr;
            }
            state_->alive.store(false, std::memory_order_release);
        }
    }

    void notifyFrameReady()
    {
        if (!state_) {
            return;
        }
        state_->framePending.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(state_->imageMutex);
            if (!state_->latestFrame.isNull()) {
                displayImage_.swap(state_->latestFrame);
            }
        }
        update();
    }

    QSize sizeHint() const override
    {
        QScreen *refScreen = screen() ? screen() : QGuiApplication::primaryScreen();
        return computeDefaultWindowSize(contentAspectSize_, refScreen);
    }

    void applyPresentationMode(VideoOutputTargetKind targetKind,
                               const QString &screenName,
                               const QString &titleText,
                               const QSize &contentAspectSize = QSize(1920, 1080))
    {
        const bool aspectChanged = (contentAspectSize.isValid() && contentAspectSize_ != contentAspectSize);
        if (contentAspectSize.isValid()) {
            contentAspectSize_ = contentAspectSize;
        }
        targetKind_ = targetKind;
        setWindowTitle(titleText);

        QScreen *targetScreen = nullptr;
        bool useFullscreen = (targetKind == VideoOutputTargetKind::ScreenFullscreen);
        if (useFullscreen) {
            const QList<QScreen *> screens = QGuiApplication::screens();
            const QString trimmedScreen = screenName.trimmed();
            if (!trimmedScreen.isEmpty()) {
                for (QScreen *scr : screens) {
                    if (scr && scr->name() == trimmedScreen) {
                        targetScreen = scr;
                        break;
                    }
                }
                if (!targetScreen) {
                    // Nunca sequestra o monitor principal quando o monitor configurado foi desconectado
                    blog(LOG_WARNING,
                         "[InputSwitcher] Configured fullscreen display '%s' not found; falling back to windowed mode",
                         trimmedScreen.toUtf8().constData());
                    useFullscreen = false;
                }
            } else if (!screens.isEmpty()) {
                targetScreen = QGuiApplication::primaryScreen();
            }
        }

        Qt::WindowFlags flags = Qt::Window;
        if (useFullscreen) {
            flags |= Qt::FramelessWindowHint;
        }

        const bool wasVisible = isVisible();
        const bool wasFullscreen = isFullScreen();
        if (!useFullscreen && (wasFullscreen || isFullScreen() || isMaximized())) {
            showNormal();
        }
        const Qt::WindowFlags flagMask = Qt::WindowType_Mask | Qt::FramelessWindowHint;
        if ((windowFlags() & flagMask) != (flags & flagMask)) {
            setWindowFlags(flags);
        }

        if (useFullscreen && targetScreen) {
            if (!windowHandle()) {
                winId();
            }
            const QRect screenGeom = targetScreen->geometry();
            if (QWindow *wh = windowHandle()) {
                wh->setScreen(targetScreen);
            }
            move(screenGeom.topLeft());
            setGeometry(screenGeom);
            showFullScreen();

            QPointer<VideoProjectionWindow> self(this);
            QPointer<QScreen> scrGuard(targetScreen);
            QTimer::singleShot(40, this, [self, scrGuard]() {
                if (!self || !self->isVisible() ||
                    self->targetKind_ != VideoOutputTargetKind::ScreenFullscreen || !scrGuard) {
                    return;
                }
                const QRect expectedGeom = scrGuard->geometry();
                QWindow *wh = self->windowHandle();
                const bool wrongScreen = (wh && wh->screen() != scrGuard.data());
                if (wrongScreen || self->geometry() != expectedGeom) {
                    if (wh) {
                        wh->setScreen(scrGuard.data());
                    }
                    self->setGeometry(expectedGeom);
                    self->showFullScreen();
                }
            });
        } else {
            QScreen *refScreen = screen() ? screen() : QGuiApplication::primaryScreen();
            const QSize defaultSz = computeDefaultWindowSize(contentAspectSize_, refScreen);
            if (wasFullscreen || isFullScreen() || isMaximized()) {
                showNormal();
                resize(defaultSz);
                if (refScreen) {
                    const QRect avail = refScreen->availableGeometry();
                    move(avail.center() - QRect(0, 0, defaultSz.width(), defaultSz.height()).center());
                }
            } else if (!wasVisible || size().isEmpty() || aspectChanged) {
                resize(defaultSz);
            }
            show();
        }
        raise();
    }

protected:
    void showEvent(QShowEvent *event) override
    {
        QWidget::showEvent(event);
        if (state_) {
            state_->visible.store(true, std::memory_order_release);
        }
    }

    void hideEvent(QHideEvent *event) override
    {
        if (state_) {
            state_->visible.store(false, std::memory_order_relaxed);
        }
        QWidget::hideEvent(event);
    }

    void closeEvent(QCloseEvent *event) override
    {
        if (state_) {
            state_->visible.store(false, std::memory_order_relaxed);
        }
        if (!programmaticClose_ && manager_) {
            VideoOutputManager *mgr = manager_;
            const int idx = slotIndex_;
            QTimer::singleShot(0, mgr, [mgr, idx]() {
                mgr->setSlotActive(idx, false);
            });
        }
        QWidget::closeEvent(event);
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (event->key() == Qt::Key_Escape && manager_) {
            QPointer<VideoOutputManager> mgr = manager_;
            const int idx = slotIndex_;
            QTimer::singleShot(0, mgr, [mgr, idx]() {
                if (mgr) {
                    mgr->setSlotActive(idx, false);
                }
            });
            return;
        }
        QWidget::keyPressEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && manager_) {
            QPointer<VideoOutputManager> mgr = manager_;
            const int idx = slotIndex_;
            QTimer::singleShot(0, mgr, [mgr, idx]() {
                if (!mgr) {
                    return;
                }
                VideoOutputSlotConfig cfg = mgr->slotConfig(idx);
                if (cfg.targetKind == VideoOutputTargetKind::ScreenFullscreen) {
                    cfg.targetKind = VideoOutputTargetKind::Windowed;
                } else if (cfg.targetKind == VideoOutputTargetKind::Windowed) {
                    if (!mgr->isDestinationUsedByOtherSlot(
                            idx, VideoOutputTargetKind::ScreenFullscreen, cfg.screenName)) {
                        cfg.targetKind = VideoOutputTargetKind::ScreenFullscreen;
                    }
                }
                mgr->updateSlotConfig(idx, cfg);
            });
            return;
        }
        QWidget::mouseDoubleClickEvent(event);
    }

    void paintEvent(QPaintEvent *event) override
    {
        Q_UNUSED(event);
        QPainter p(this);
        p.fillRect(rect(), Qt::black);

        if (displayImage_.isNull()) {
            p.setPen(QColor(QStringLiteral("#9aa3b2")));
            p.drawText(rect(), Qt::AlignCenter, i18n::tr("VideoOutputs.WaitingVideoFrame"));
            return;
        }

        const QSize imgSize = displayImage_.size();
        const QSize widgetSize = size();
        if (imgSize.isEmpty() || widgetSize.isEmpty()) {
            return;
        }

        const float imgAspect = static_cast<float>(imgSize.width()) / static_cast<float>(imgSize.height());
        const float winAspect = static_cast<float>(widgetSize.width()) / static_cast<float>(widgetSize.height());

        int drawW = widgetSize.width();
        int drawH = widgetSize.height();
        int drawX = 0;
        int drawY = 0;
        if (winAspect > imgAspect) {
            drawW = std::max(1, static_cast<int>(std::round(static_cast<float>(widgetSize.height()) * imgAspect)));
            drawX = (widgetSize.width() - drawW) / 2;
        } else {
            drawH = std::max(1, static_cast<int>(std::round(static_cast<float>(widgetSize.width()) / imgAspect)));
            drawY = (widgetSize.height() - drawH) / 2;
        }

        const QRect videoRect(drawX, drawY, drawW, drawH);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.drawImage(videoRect, displayImage_);

        if (manager_ && manager_->isMultiViewSlot(slotIndex_)) {
            paintMultiViewOverlays(p, videoRect);
        }
    }

private:
    struct CachedMvOverlay {
        QRect cellRect;
        QRect badgeRect;
        QRect textRect;
        QColor borderColor;
        QString elidedLabel;
        int tallyState = 0;
    };

    void rebuildMultiViewOverlayCache(const QFont &baseFont, const QRect &videoRect)
    {
        cachedMvOverlays_.clear();
        cachedMvRect_ = videoRect;
        cachedMvVersion_ = manager_ ? manager_->multiViewVersion() : 0;

        if (!manager_ || videoRect.width() < 80 || videoRect.height() < 60) {
            return;
        }

        const std::vector<MultiViewOverlayCell> cells = manager_->multiViewOverlayCells();
        if (cells.empty()) {
            return;
        }

        cachedMvFont_ = baseFont;
        cachedMvFont_.setPointSize(std::max(8, std::min(14, videoRect.height() / 56)));
        cachedMvFont_.setBold(true);
        const QFontMetrics fm(cachedMvFont_);

        cachedMvOverlays_.reserve(cells.size());
        for (const auto &cell : cells) {
            CachedMvOverlay ov;
            ov.cellRect = QRect(
                videoRect.left() + static_cast<int>(std::round(cell.normX * videoRect.width())),
                videoRect.top() + static_cast<int>(std::round(cell.normY * videoRect.height())),
                static_cast<int>(std::round(cell.normW * videoRect.width())),
                static_cast<int>(std::round(cell.normH * videoRect.height())));

            ov.borderColor = QColor(QStringLiteral("#3b4252"));
            if (cell.tallyState == 1) {
                ov.borderColor = QColor(QStringLiteral("#22c55e"));
            } else if (cell.tallyState == 2) {
                ov.borderColor = QColor(QStringLiteral("#ef4444"));
            }

            const int badgeH = std::min(24, fm.height() + 6);
            ov.badgeRect = QRect(ov.cellRect.left() + 4,
                                 ov.cellRect.bottom() - badgeH - 4,
                                 std::max(40, ov.cellRect.width() - 8),
                                 badgeH);
            ov.textRect = ov.badgeRect.adjusted(cell.tallyState > 0 ? 18 : 6, 0, -6, 0);
            ov.elidedLabel = fm.elidedText(cell.label, Qt::ElideRight, ov.textRect.width());
            ov.tallyState = cell.tallyState;
            cachedMvOverlays_.push_back(std::move(ov));
        }
    }

    void paintMultiViewOverlays(QPainter &p, const QRect &videoRect)
    {
        if (!manager_ || videoRect.width() < 80 || videoRect.height() < 60) {
            return;
        }

        if (cachedMvVersion_ != manager_->multiViewVersion() || cachedMvRect_ != videoRect) {
            rebuildMultiViewOverlayCache(p.font(), videoRect);
        }
        if (cachedMvOverlays_.empty()) {
            return;
        }

        p.setFont(cachedMvFont_);
        const QColor badgeBg(12, 14, 18, 195);
        const QColor labelFg(QStringLiteral("#f1f5f9"));

        for (const auto &ov : cachedMvOverlays_) {
            p.setPen(QPen(ov.borderColor, ov.tallyState > 0 ? 3.0 : 1.5));
            p.setBrush(Qt::NoBrush);
            p.drawRect(ov.cellRect.adjusted(1, 1, -1, -1));

            p.setPen(Qt::NoPen);
            p.setBrush(badgeBg);
            p.drawRoundedRect(ov.badgeRect, 3.0, 3.0);

            if (ov.tallyState > 0) {
                p.setBrush(ov.borderColor);
                p.drawEllipse(ov.badgeRect.left() + 6, ov.badgeRect.center().y() - 4, 8, 8);
            }

            p.setPen(labelFg);
            p.drawText(ov.textRect, Qt::AlignVCenter | Qt::AlignLeft, ov.elidedLabel);
        }
    }

    void showContextMenu(const QPoint &pos)
    {
        if (!manager_) {
            return;
        }

        QPointer<VideoOutputManager> mgr = manager_;
        const int idx = slotIndex_;
        VideoOutputSlotConfig cfg = mgr->slotConfig(idx);
        QMenu menu(this);

        auto addSourceOpt = [&](const QString &title, VideoOutputSourceKind kind) {
            QAction *act = menu.addAction(title);
            act->setCheckable(true);
            act->setChecked(cfg.sourceKind == kind);
            connect(act, &QAction::triggered, &menu, [mgr, idx, kind]() {
                QTimer::singleShot(0, mgr, [mgr, idx, kind]() {
                    if (!mgr) {
                        return;
                    }
                    VideoOutputSlotConfig next = mgr->slotConfig(idx);
                    next.sourceKind = kind;
                    mgr->updateSlotConfig(idx, next);
                });
            });
        };

        addSourceOpt(i18n::tr("Common.Program"), VideoOutputSourceKind::Program);
        addSourceOpt(i18n::tr("Common.Preview"), VideoOutputSourceKind::Preview);
        addSourceOpt(i18n::tr("Common.MultiViewGrid"), VideoOutputSourceKind::MultiView);
        addSourceOpt(i18n::tr("Common.VerticalProgram"), VideoOutputSourceKind::VerticalProgram);

        if (cfg.sourceKind == VideoOutputSourceKind::Program ||
            cfg.sourceKind == VideoOutputSourceKind::VerticalProgram) {
            const bool isVerticalCleanGated =
                (cfg.sourceKind == VideoOutputSourceKind::VerticalProgram) &&
                !checkVideoOutputEntitlement(LicenseManager::currentGlobalProof());
            QMenu *dskMenu = menu.addMenu(i18n::tr("VideoOutputs.DskInOutput"));
            for (int d = 0; d < VideoOutputManager::kDskCount; ++d) {
                QAction *dAct = dskMenu->addAction(
                    isVerticalCleanGated
                        ? QStringLiteral("%1 (PRO)").arg(i18n::trFmt("Common.DskN", d + 1))
                        : i18n::trFmt("Common.DskN", d + 1));
                dAct->setCheckable(true);
                dAct->setChecked(isVerticalCleanGated ? true : ((cfg.dskMask & (1u << d)) != 0));
                dAct->setEnabled(!isVerticalCleanGated);
                connect(dAct, &QAction::triggered, &menu, [mgr, idx, d](bool checked) {
                    QTimer::singleShot(0, mgr, [mgr, idx, d, checked]() {
                        if (!mgr) {
                            return;
                        }
                        VideoOutputSlotConfig next = mgr->slotConfig(idx);
                        if (checked) {
                            next.dskMask |= static_cast<uint8_t>(1u << d);
                        } else {
                            next.dskMask &= static_cast<uint8_t>(~(1u << d));
                        }
                        mgr->updateSlotConfig(idx, next);
                    });
                });
            }
            if (cfg.sourceKind == VideoOutputSourceKind::VerticalProgram) {
                dskMenu->addSeparator();
                QAction *ovAct = dskMenu->addAction(
                    isVerticalCleanGated
                        ? QStringLiteral("%1 (PRO)").arg(i18n::tr("Vertical.OverlayBtn"))
                        : i18n::tr("Vertical.OverlayBtn"));
                ovAct->setCheckable(true);
                ovAct->setChecked(isVerticalCleanGated ? true : cfg.includeVerticalOverlay);
                ovAct->setEnabled(!isVerticalCleanGated);
                connect(ovAct, &QAction::triggered, &menu, [mgr, idx](bool checked) {
                    QTimer::singleShot(0, mgr, [mgr, idx, checked]() {
                        if (!mgr) {
                            return;
                        }
                        VideoOutputSlotConfig next = mgr->slotConfig(idx);
                        next.includeVerticalOverlay = checked;
                        mgr->updateSlotConfig(idx, next);
                    });
                });
            }
        }

        menu.addSeparator();

        QAction *toggleFsAct = menu.addAction(
            cfg.targetKind == VideoOutputTargetKind::ScreenFullscreen
                ? i18n::tr("VideoOutputs.Menu.ConvertToWindow")
                : i18n::tr("VideoOutputs.Menu.SwitchToFullscreen"));
        if (cfg.targetKind == VideoOutputTargetKind::Windowed &&
            mgr->isDestinationUsedByOtherSlot(
                idx, VideoOutputTargetKind::ScreenFullscreen, cfg.screenName)) {
            toggleFsAct->setEnabled(false);
        }
        connect(toggleFsAct, &QAction::triggered, &menu, [mgr, idx]() {
            QTimer::singleShot(0, mgr, [mgr, idx]() {
                if (!mgr) {
                    return;
                }
                VideoOutputSlotConfig next = mgr->slotConfig(idx);
                next.targetKind = (next.targetKind == VideoOutputTargetKind::ScreenFullscreen)
                    ? VideoOutputTargetKind::Windowed
                    : VideoOutputTargetKind::ScreenFullscreen;
                mgr->updateSlotConfig(idx, next);
            });
        });

        menu.addSeparator();
        QAction *closeAct = menu.addAction(i18n::tr("VideoOutputs.Menu.StopOutput"));
        connect(closeAct, &QAction::triggered, &menu, [mgr, idx]() {
            QTimer::singleShot(0, mgr, [mgr, idx]() {
                if (mgr) {
                    mgr->setSlotActive(idx, false);
                }
            });
        });

        menu.exec(mapToGlobal(pos));
    }

public:
    bool programmaticClose_ = false;

private:
    QPointer<VideoOutputManager> manager_;
    int slotIndex_ = 0;
    std::shared_ptr<VideoOutputManager::RenderSlotState> state_;
    VideoOutputTargetKind targetKind_ = VideoOutputTargetKind::ScreenFullscreen;
    QSize contentAspectSize_{1920, 1080};
    QImage displayImage_;
    uint64_t cachedMvVersion_ = 0;
    QRect cachedMvRect_;
    QFont cachedMvFont_;
    std::vector<CachedMvOverlay> cachedMvOverlays_;
};

namespace {

void VideoOutputRenderHub::onMainRender(void *param, uint32_t cx, uint32_t cy)
{
    obs_inputswitcher::safeInvoke("VideoOutputRenderHub::onMainRender", [&]() {
        Q_UNUSED(cx);
        Q_UNUSED(cy);

        auto *hub = static_cast<VideoOutputRenderHub *>(param);
        if (!hub) {
            return;
        }

        std::vector<std::shared_ptr<VideoOutputManager::RenderSlotState>> snapshot;
        {
            std::lock_guard<std::mutex> lock(hub->mutex_);
            if (hub->exiting_ || hub->states_.empty()) {
                return;
            }
            snapshot = hub->states_;
        }

        obs_video_info mainOvi = {};
        if (!obs_get_video_info(&mainOvi) || mainOvi.base_width == 0 || mainOvi.base_height == 0) {
            return;
        }

        const uint64_t now = os_gettime_ns();
        bool hasDead = false;

        for (const auto &state : snapshot) {
            if (!state->alive.load(std::memory_order_acquire)) {
                destroyProjectionGraphics(*state);
                hasDead = true;
                continue;
            }

            if (!state->visible.load(std::memory_order_relaxed)) {
                continue;
            }

            if (now - state->lastCaptureNs < kProjIntervalNs) {
                continue;
            }

            std::lock_guard<std::mutex> vLock(state->viewMutex);
            obs_canvas_t *slotCanvas = state->canvas ? obs_canvas_get_ref(state->canvas) : nullptr;
            obs_view_t *slotView = state->view;
            if (!slotCanvas && !slotView) {
                continue;
            }

            obs_video_info ovi = mainOvi;
            if (slotCanvas) {
                obs_video_info cOvi = {};
                if (!obs_canvas_get_video_info(slotCanvas, &cOvi) || cOvi.base_width == 0 || cOvi.base_height == 0) {
                    obs_canvas_release(slotCanvas);
                    continue;
                }
                ovi = cOvi;
            } else if (state->overrideBaseW > 0 && state->overrideBaseH > 0) {
                ovi.base_width = state->overrideBaseW;
                ovi.base_height = state->overrideBaseH;
            }

            const bool isPortrait = (ovi.base_height > ovi.base_width);
            const uint32_t maxW = isPortrait ? kProjMaxHeight : kProjMaxWidth;
            const uint32_t maxH = isPortrait ? kProjMaxWidth : kProjMaxHeight;
            uint32_t renderW = std::min<uint32_t>(ovi.base_width, maxW);
            uint32_t renderH = static_cast<uint32_t>(std::round(
                static_cast<double>(renderW) * static_cast<double>(ovi.base_height) / static_cast<double>(ovi.base_width)));
            if (renderH > maxH) {
                renderH = maxH;
                renderW = static_cast<uint32_t>(std::round(
                    static_cast<double>(renderH) * static_cast<double>(ovi.base_width) / static_cast<double>(ovi.base_height)));
            }
            renderW = std::max<uint32_t>(64, renderW);
            renderH = std::max<uint32_t>(64, renderH);

            if (state->stageW != renderW || state->stageH != renderH) {
                destroyProjectionGraphics(*state);
            }

            if (!state->texrender) {
                state->texrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
                state->stages[0] = gs_stagesurface_create(renderW, renderH, GS_BGRA);
                state->stages[1] = gs_stagesurface_create(renderW, renderH, GS_BGRA);
                state->stageW = renderW;
                state->stageH = renderH;
                if (!state->texrender || !state->stages[0] || !state->stages[1]) {
                    destroyProjectionGraphics(*state);
                    if (slotCanvas) {
                        obs_canvas_release(slotCanvas);
                    }
                    continue;
                }
            }

            const int readIdx = 1 - state->writeIdx;
            if (state->stageReady[readIdx]) {
                uint8_t *data = nullptr;
                uint32_t linesize = 0;
                if (gs_stagesurface_map(state->stages[readIdx], &data, &linesize)) {
                    bool copied = false;
                    if (data != nullptr && linesize > 0) {
                        if (state->renderBuf.isNull() ||
                            state->renderBuf.width() != static_cast<int>(renderW) ||
                            state->renderBuf.height() != static_cast<int>(renderH) ||
                            state->renderBuf.format() != QImage::Format_RGB32) {
                            state->renderBuf = QImage(static_cast<int>(renderW),
                                                      static_cast<int>(renderH),
                                                      QImage::Format_RGB32);
                        }
                        if (!state->renderBuf.isNull()) {
                            const size_t dstStride = static_cast<size_t>(state->renderBuf.bytesPerLine());
                            const size_t copyBytes = std::min<size_t>(static_cast<size_t>(linesize),
                                                                      std::min<size_t>(dstStride, static_cast<size_t>(renderW) * 4u));
                            for (uint32_t y = 0; y < renderH; ++y) {
                                std::memcpy(state->renderBuf.scanLine(static_cast<int>(y)),
                                            data + static_cast<size_t>(y) * static_cast<size_t>(linesize),
                                            copyBytes);
                            }
                            copied = true;
                        }
                    }
                    gs_stagesurface_unmap(state->stages[readIdx]);

                    if (copied) {
                        {
                            std::lock_guard<std::mutex> imgLock(state->imageMutex);
                            state->latestFrame.swap(state->renderBuf);
                        }

                        std::lock_guard<std::mutex> wLock(state->widgetMutex);
                        if (state->window && !state->framePending.exchange(true, std::memory_order_acq_rel)) {
                            QPointer<VideoProjectionWindow> weakWin(state->window);
                            QMetaObject::invokeMethod(
                                state->window,
                                [weakWin]() {
                                    if (weakWin) {
                                        weakWin->notifyFrameReady();
                                    }
                                },
                                Qt::QueuedConnection);
                        }
                    }
                }
                state->stageReady[readIdx] = false;
            }

            gs_texrender_reset(state->texrender);
            if (gs_texrender_begin(state->texrender, renderW, renderH)) {
                struct vec4 clearColor;
                if (slotCanvas || state->isVertical) {
                    vec4_set(&clearColor, 0.0f, 0.0f, 0.0f, 1.0f);
                } else {
                    vec4_set(&clearColor, 0.03f, 0.035f, 0.045f, 1.0f);
                }
                gs_clear(GS_CLEAR_COLOR, &clearColor, 0.0f, 0);

                gs_viewport_push();
                gs_projection_push();
                gs_matrix_push();
                gs_blend_state_push();

                gs_reset_blend_state();
                gs_matrix_identity();
                gs_ortho(0.0f, static_cast<float>(ovi.base_width), 0.0f, static_cast<float>(ovi.base_height), -100.0f, 100.0f);
                gs_set_viewport(0, 0, static_cast<int>(renderW), static_cast<int>(renderH));

                if (slotCanvas) {
                    obs_canvas_render(slotCanvas);
                } else {
                    obs_view_render(slotView);
                }

                gs_blend_state_pop();
                gs_matrix_pop();
                gs_projection_pop();
                gs_viewport_pop();
                gs_texrender_end(state->texrender);

                if (gs_texture_t *tex = gs_texrender_get_texture(state->texrender)) {
                    gs_stage_texture(state->stages[state->writeIdx], tex);
                    state->stageReady[state->writeIdx] = true;
                    state->writeIdx = 1 - state->writeIdx;
                    state->lastCaptureNs = now;
                }
            }

            if (slotCanvas) {
                obs_canvas_release(slotCanvas);
            }
        }

        if (hasDead) {
            bool unregisterNow = false;
            {
                std::lock_guard<std::mutex> lock(hub->mutex_);
                std::erase_if(hub->states_, [](const std::shared_ptr<VideoOutputManager::RenderSlotState> &s) {
                    return !s->alive.load(std::memory_order_acquire);
                });
                if (hub->states_.empty() && hub->callbackRegistered_) {
                    hub->callbackRegistered_ = false;
                    unregisterNow = true;
                }
            }
            if (unregisterNow) {
                obs_remove_main_render_callback(&VideoOutputRenderHub::onMainRender, hub);
            }
        }
    });
}

} // namespace

VideoOutputManager::VideoOutputManager(QObject *parent)
    : QObject(parent)
{
    configurableSlotCount_ = kDefaultConfigurableSlotCount;
    for (int i = 0; i < kSlotCount; ++i) {
        auto &cfg = slotConfigs_[static_cast<size_t>(i)];
        cfg.index = i;
        cfg.label = defaultLabelForSlot(i);
        if (isVirtualCamSlot(i)) {
            cfg.targetKind = VideoOutputTargetKind::VirtualCamera;
            cfg.obsOutputId = QStringLiteral("virtualcam_output");
        } else {
            cfg.targetKind = VideoOutputTargetKind::Windowed;
            cfg.obsOutputId.clear();
        }
    }
    loadPreferences();
    normalizeInitialSlots();
}

VideoOutputManager::~VideoOutputManager()
{
    shutdown();
}

void VideoOutputManager::setDskEngine(DskEngine *dskEngine)
{
    if (dskEngine_ == dskEngine) {
        return;
    }
    if (dskEngine_) {
        disconnect(dskEngine_, nullptr, this, nullptr);
    }
    dskEngine_ = dskEngine;
    if (dskEngine_) {
        connect(dskEngine_, &DskEngine::slotsChanged, this, [this]() {
            scheduleRefreshActiveViews();
        });
    }
}

void VideoOutputManager::setInputManager(InputManager *inputManager)
{
    if (inputManager_ == inputManager) {
        return;
    }
    if (inputManager_) {
        disconnect(inputManager_, nullptr, this, nullptr);
    }
    inputManager_ = inputManager;
    if (inputManager_) {
        connect(inputManager_, &InputManager::inputsChanged, this, [this]() {
            scheduleRefreshActiveViews();
        });
        connect(inputManager_, &InputManager::tallyChanged, this, [this]() {
            scheduleRefreshActiveViews();
        });
    }
}

void VideoOutputManager::setVerticalProgramManager(VerticalProgramManager *verticalProgramManager)
{
    verticalProgramManager_ = verticalProgramManager;
}

void VideoOutputManager::setAudioBusManager(AudioBusManager *audioBusManager)
{
    if (audioBusManager_ == audioBusManager) {
        return;
    }
    if (audioBusManager_) {
        disconnect(audioBusManager_, nullptr, this, nullptr);
    }
    audioBusManager_ = audioBusManager;
    if (audioBusManager_) {
        connect(audioBusManager_, &AudioBusManager::outputDevicesChanged, this, [this]() {
            for (int i = 0; i < configurableSlotCount_; ++i) {
                if (slotConfigs_[static_cast<size_t>(i)].active) {
                    applySlotAudioRouting(i);
                }
            }
        });
    }
}

void VideoOutputManager::initialize()
{
    if (initialized_) {
        return;
    }
    shutDown_.store(false, std::memory_order_release);
    initialized_ = true;

    obs_frontend_add_event_callback(&VideoOutputManager::onFrontendEvent, this);
    obs_frontend_add_save_callback(&VideoOutputManager::onSaveCallback, this);
    if (qGuiApp) {
        connect(qGuiApp, &QGuiApplication::screenRemoved,
                this, &VideoOutputManager::handleScreenRemoved, Qt::UniqueConnection);
    }
    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this,
                &VideoOutputManager::onLicenseStateChanged, Qt::UniqueConnection);
    }
    scheduleAutoStart();
}

void VideoOutputManager::shutdownRenderHub()
{
    VideoOutputRenderHub::instance().shutdown();
}

void VideoOutputManager::shutdown()
{
    if (shutDown_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (initialized_) {
        obs_frontend_remove_save_callback(&VideoOutputManager::onSaveCallback, this);
        obs_frontend_remove_event_callback(&VideoOutputManager::onFrontendEvent, this);
        initialized_ = false;
    }

    for (int i = 0; i < kSlotCount; ++i) {
        stopSlotInternal(i, false, false, true);
    }
    flushAllPendingTeardowns();
    releaseMultiViewScene();
    shutdownRenderHub();
}

bool VideoOutputManager::isValidSlotIndex(int slotIndex) const
{
    return (slotIndex >= 0 && slotIndex < configurableSlotCount_) ||
           (slotIndex == kVirtualCamSlotIndex);
}

int VideoOutputManager::resolveSlotIndex(int requestedSlot) const
{
    if (requestedSlot == kVirtualCamSlotIndex) {
        return kVirtualCamSlotIndex;
    }
    if (requestedSlot == 4 && configurableSlotCount_ <= 4) {
        return kVirtualCamSlotIndex;
    }
    return std::clamp(requestedSlot, 0, std::max(0, configurableSlotCount_ - 1));
}

bool VideoOutputManager::canRemoveConfigurableSlot(int slotIndex) const
{
    return slotIndex >= 0 &&
           slotIndex < configurableSlotCount_ &&
           configurableSlotCount_ > 1;
}

VideoOutputSlotConfig VideoOutputManager::slotConfig(int slotIndex) const
{
    if (!isValidSlotIndex(slotIndex)) {
        return {};
    }
    return slotConfigs_[static_cast<size_t>(slotIndex)];
}

std::vector<VideoOutputSlotConfig> VideoOutputManager::allConfiguredSlots() const
{
    std::vector<VideoOutputSlotConfig> result;
    result.reserve(static_cast<size_t>(configurableSlotCount_ + 1));
    for (int i = 0; i < configurableSlotCount_; ++i) {
        result.push_back(slotConfigs_[static_cast<size_t>(i)]);
    }
    result.push_back(slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)]);
    return result;
}

QString VideoOutputManager::slotDisplayLabel(int slotIndex) const
{
    if (slotIndex == kVirtualCamSlotIndex) {
        const QString lbl = slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].label.trimmed();
        return lbl.isEmpty() ? i18n::tr("VideoOutputs.VirtualCamera") : lbl;
    }
    if (slotIndex < 0 || slotIndex >= configurableSlotCount_) {
        return i18n::trFmt("Common.OutputN", std::max(0, slotIndex) + 1);
    }
    const QString def = i18n::trFmt("Common.OutputN", slotIndex + 1);
    const QString custom = slotConfigs_[static_cast<size_t>(slotIndex)].label.trimmed();
    if (custom.isEmpty() || isDefaultSlotLabel(slotIndex, custom)) {
        return def;
    }
    return QStringLiteral("%1 (%2)").arg(def, custom);
}

int VideoOutputManager::activeOutputCount() const
{
    int count = 0;
    for (int i = 0; i < kSlotCount; ++i) {
        if (isValidSlotIndex(i) && slotConfigs_[static_cast<size_t>(i)].active) {
            ++count;
        }
    }
    return count;
}

bool VideoOutputManager::isVirtualCamActive() const
{
    return slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].active;
}

void VideoOutputManager::setVirtualCamActive(bool active)
{
    setSlotActive(kVirtualCamSlotIndex, active);
}

void VideoOutputManager::toggleVirtualCamActive()
{
    toggleSlotActive(kVirtualCamSlotIndex);
}

void VideoOutputManager::onLicenseStateChanged()
{
    if (!shutDown_.load(std::memory_order_acquire)) {
        emit slotsUpdated();
    }
}

void VideoOutputManager::handleScreenRemoved(QScreen *removedScreen)
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    const QList<QScreen *> screens = QGuiApplication::screens();
    std::vector<int> affected;
    for (int i = 0; i < kSlotCount; ++i) {
        if (!isValidSlotIndex(i)) {
            continue;
        }
        const auto &cfg = slotConfigs_[static_cast<size_t>(i)];
        if (!cfg.active || cfg.targetKind != VideoOutputTargetKind::ScreenFullscreen) {
            continue;
        }
        const QString targetName = cfg.screenName.trimmed();
        bool stillPresent = false;
        if (!targetName.isEmpty()) {
            for (QScreen *scr : screens) {
                if (scr && scr != removedScreen && scr->name() == targetName) {
                    stillPresent = true;
                    break;
                }
            }
        }
        if (!stillPresent) {
            affected.push_back(i);
        }
    }

    if (affected.empty()) {
        return;
    }

    QPointer<VideoOutputManager> guard(this);
    QTimer::singleShot(150, this, [guard, affected = std::move(affected)]() {
        if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        const QList<QScreen *> currentScreens = QGuiApplication::screens();
        for (int i : affected) {
            if (!guard->isValidSlotIndex(i)) {
                continue;
            }
            auto &cfg = guard->slotConfigs_[static_cast<size_t>(i)];
            if (!cfg.active || cfg.targetKind != VideoOutputTargetKind::ScreenFullscreen) {
                continue;
            }
            const QString targetName = cfg.screenName.trimmed();
            const bool stillPresent = !targetName.isEmpty() && std::any_of(
                currentScreens.cbegin(), currentScreens.cend(),
                [&](QScreen *scr) { return scr && scr->name() == targetName; });
            if (stillPresent) {
                continue;
            }
            blog(LOG_WARNING,
                 "[InputSwitcher] Display '%s' removed; switching output slot %d to safe window mode",
                 targetName.toUtf8().constData(), i + 1);
            cfg.targetKind = VideoOutputTargetKind::Windowed;
            guard->stopSlotInternal(i, false);
            guard->startSlotInternal(i);
        }
    });
}

std::vector<ScreenDisplayInfo> VideoOutputManager::availableScreens() const
{
    std::vector<ScreenDisplayInfo> result;
    const QList<QScreen *> screens = QGuiApplication::screens();
    result.reserve(static_cast<size_t>(screens.size()));

    for (int i = 0; i < screens.size(); ++i) {
        QScreen *scr = screens.at(i);
        if (!scr) {
            continue;
        }
        ScreenDisplayInfo info;
        info.index = i;
        info.name = scr->name();
        const QSize sz = scr->size();
        info.width = sz.width();
        info.height = sz.height();
        info.description = i18n::trFmt(
            "VideoOutputs.MonitorDisplay", i + 1, info.name, info.width, info.height);
        result.push_back(std::move(info));
    }
    return result;
}

std::vector<VideoOutputDeviceInfo> VideoOutputManager::availableVirtualCameraDevices() const
{
    std::vector<VideoOutputDeviceInfo> result;
    size_t idx = 0;
    const char *rawId = nullptr;
    while (obs_enum_output_types(idx++, &rawId)) {
        if (!rawId || !*rawId) {
            continue;
        }
        const QString id = QString::fromUtf8(rawId);
        const uint32_t flags = obs_get_output_flags(rawId);
        if (!isVirtualOrHardwareVideoOutput(id, flags)) {
            continue;
        }
        const char *disp = obs_output_get_display_name(rawId);
        VideoOutputDeviceInfo info;
        info.id = id;
        if (id == QLatin1String("virtualcam_output")) {
            info.displayName = i18n::tr("VideoOutputs.VirtualCamera");
        } else {
            info.displayName = (disp && *disp) ? QString::fromUtf8(disp) : id;
        }
        info.flags = flags;
        info.hasVideo = (flags & OBS_OUTPUT_VIDEO) != 0;
        info.hasAudio = (flags & OBS_OUTPUT_AUDIO) != 0;
        if (id == QLatin1String("virtualcam_output")) {
            result.insert(result.begin(), std::move(info));
        } else {
            result.push_back(std::move(info));
        }
    }
    return result;
}

bool VideoOutputManager::isNetworkOutputId(const QString &obsOutputId)
{
    const QString id = obsOutputId.trimmed();
    if (id.isEmpty()) {
        return false;
    }
    return id == QLatin1String(kSrtOutputId) ||
           id.contains(QStringLiteral("ndi"), Qt::CaseInsensitive) ||
           id.contains(QStringLiteral("teleport"), Qt::CaseInsensitive);
}

SrtOutputSettings VideoOutputManager::parseSrtSettings(const QString &json, int slotIndex)
{
    SrtOutputSettings s;
    s.port = 9000 + std::clamp(slotIndex, 0, kMaxConfigurableSlots - 1);

    if (!json.trimmed().isEmpty()) {
        const QByteArray utf8 = json.toUtf8();
        QJsonParseError err;
        const QJsonDocument doc = obs_inputswitcher::parseQtJsonBounded(
            utf8, kMaxOutputSettingsJsonBytes, &err);
        if (doc.isObject()) {
            const QJsonObject obj = doc.object();
            const QString rawMode = obj.value(QStringLiteral("mode")).toString().trimmed().toLower();
            if (rawMode == QLatin1String("listener") ||
                rawMode == QLatin1String("caller") ||
                rawMode == QLatin1String("rendezvous")) {
                s.mode = rawMode;
            }
            if (obj.contains(QStringLiteral("host"))) {
                s.host = obj.value(QStringLiteral("host")).toString().trimmed();
            } else if (s.mode == QLatin1String("listener")) {
                s.host = QStringLiteral("0.0.0.0");
            }
            s.port = obs_inputswitcher::safeClampInt64ToInt(
                obj.value(QStringLiteral("port")).toInteger(s.port), 1, 65535);
            s.latencyMs = obs_inputswitcher::safeClampInt64ToInt(
                obj.value(QStringLiteral("latencyMs")).toInteger(120), 20, 8000);
            s.passphrase = obj.value(QStringLiteral("passphrase")).toString();
            const int rawKeyLen = obs_inputswitcher::safeClampInt64ToInt(
                obj.value(QStringLiteral("pbkeylen")).toInteger(16), 16, 32);
            s.pbkeylen = (rawKeyLen == 24 || rawKeyLen == 32) ? rawKeyLen : 16;
            s.streamId = obj.value(QStringLiteral("streamId")).toString().trimmed();
            const QString enc = obj.value(QStringLiteral("videoEncoderId")).toString().trimmed();
            s.videoEncoderId = enc.isEmpty() ? QStringLiteral("auto") : enc;
            s.videoBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
                obj.value(QStringLiteral("videoBitrateKbps")).toInteger(6000), 500, 50000);
            s.keyintSec = obs_inputswitcher::safeClampInt64ToInt(
                obj.value(QStringLiteral("keyintSec")).toInteger(2), 1, 10);
            s.audioBitrateKbps = obs_inputswitcher::safeClampInt64ToInt(
                obj.value(QStringLiteral("audioBitrateKbps")).toInteger(192), 64, 320);
            const QString rawEncJson = obj.value(QStringLiteral("videoEncoderSettingsJson")).toString().trimmed();
            if (s.videoEncoderId != QLatin1String("auto") && rawEncJson.toUtf8().size() <= 32768) {
                s.videoEncoderSettingsJson = rawEncJson;
            }
        }
    }

    if (s.mode == QLatin1String("listener") && s.host.isEmpty()) {
        s.host = QStringLiteral("0.0.0.0");
    }
    return s;
}

QString VideoOutputManager::serializeSrtSettings(const SrtOutputSettings &s)
{
    QJsonObject obj;
    const QString mode = (s.mode == QLatin1String("caller") || s.mode == QLatin1String("rendezvous"))
        ? s.mode
        : QStringLiteral("listener");
    obj.insert(QStringLiteral("mode"), mode);
    obj.insert(QStringLiteral("host"), s.host.trimmed());
    obj.insert(QStringLiteral("port"), std::clamp(s.port, 1, 65535));
    obj.insert(QStringLiteral("latencyMs"), std::clamp(s.latencyMs, 20, 8000));
    obj.insert(QStringLiteral("passphrase"), s.passphrase);
    obj.insert(QStringLiteral("pbkeylen"), (s.pbkeylen == 24 || s.pbkeylen == 32) ? s.pbkeylen : 16);
    obj.insert(QStringLiteral("streamId"), s.streamId.trimmed());
    obj.insert(QStringLiteral("videoEncoderId"),
               s.videoEncoderId.trimmed().isEmpty() ? QStringLiteral("auto") : s.videoEncoderId.trimmed());
    obj.insert(QStringLiteral("videoBitrateKbps"), std::clamp(s.videoBitrateKbps, 500, 50000));
    obj.insert(QStringLiteral("keyintSec"), std::clamp(s.keyintSec, 1, 10));
    obj.insert(QStringLiteral("audioBitrateKbps"), std::clamp(s.audioBitrateKbps, 64, 320));
    const QString cleanEncJson = s.videoEncoderSettingsJson.trimmed();
    if (s.videoEncoderId.trimmed() != QLatin1String("auto") &&
        !cleanEncJson.isEmpty() &&
        cleanEncJson.toUtf8().size() <= 32768) {
        obj.insert(QStringLiteral("videoEncoderSettingsJson"), cleanEncJson);
    }
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

QString VideoOutputManager::buildSrtUrl(const SrtOutputSettings &s, bool maskPassphrase)
{
    QString hostPart = s.host.trimmed();
    if (s.mode == QLatin1String("listener") && hostPart.isEmpty()) {
        hostPart = QStringLiteral("0.0.0.0");
    } else if (hostPart.isEmpty()) {
        hostPart = QStringLiteral("<host>");
    }
    if (hostPart.contains(QLatin1Char(':')) && !hostPart.startsWith(QLatin1Char('['))) {
        hostPart = QStringLiteral("[%1]").arg(hostPart);
    }

    auto escapeAmp = [](QString val) {
        return val.replace(QLatin1Char('&'), QStringLiteral("%26"));
    };

    const qint64 latencyUs = static_cast<qint64>(std::clamp(s.latencyMs, 20, 8000)) * 1000LL;
    QString url = QStringLiteral("srt://%1:%2?mode=%3&latency=%4")
                      .arg(hostPart)
                      .arg(std::clamp(s.port, 1, 65535))
                      .arg(s.mode)
                      .arg(latencyUs);

    if (!maskPassphrase && (s.mode == QLatin1String("listener") || s.mode == QLatin1String("rendezvous"))) {
        // OBS obs-ffmpeg parses listen_timeout (microseconds) for srt_accept() so
        // ffmpeg_mpegts_stop -> pthread_join never deadlocks awaiting a peer.
        url += QStringLiteral("&listen_timeout=2000000");
    }

    if (!s.passphrase.isEmpty()) {
        const int keyLen = (s.pbkeylen == 24 || s.pbkeylen == 32) ? s.pbkeylen : 16;
        const QString passVal = maskPassphrase ? QStringLiteral("***") : escapeAmp(s.passphrase);
        url += QStringLiteral("&passphrase=%1&pbkeylen=%2").arg(passVal).arg(keyLen);
    }

    if (s.mode == QLatin1String("caller") && !s.streamId.trimmed().isEmpty()) {
        url += QStringLiteral("&streamid=%1").arg(escapeAmp(s.streamId.trimmed()));
    }

    return url;
}

std::vector<VideoOutputDeviceInfo> VideoOutputManager::availableHardwareOutputDevices() const
{
    std::vector<VideoOutputDeviceInfo> result;
    const auto all = availableVirtualCameraDevices();
    for (const auto &d : all) {
        if (d.id != QLatin1String("virtualcam_output") && !isNetworkOutputId(d.id)) {
            result.push_back(d);
        }
    }
    return result;
}

std::vector<VideoOutputDeviceInfo> VideoOutputManager::availableNetworkOutputDevices() const
{
    std::vector<VideoOutputDeviceInfo> result;
    if (obs_get_output_flags("ffmpeg_mpegts_muxer") != 0) {
        VideoOutputDeviceInfo srt;
        srt.id = QLatin1String(kSrtOutputId);
        srt.displayName = i18n::tr("VideoOutputs.SrtNativeDevice");
        srt.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_AUDIO | OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE;
        srt.hasVideo = true;
        srt.hasAudio = true;
        result.push_back(std::move(srt));
    }
    const auto all = availableVirtualCameraDevices();
    for (const auto &d : all) {
        if (isNetworkOutputId(d.id)) {
            result.push_back(d);
        }
    }
    return result;
}

std::vector<VideoEncoderOption> VideoOutputManager::availableSrtVideoEncoders() const
{
    QStringList allowedCodecs;
    if (const char *rawSupported = obs_get_output_supported_video_codecs("ffmpeg_mpegts_muxer")) {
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
        VideoEncoderOption opt;
        QString codec;
    };
    std::vector<RankedEncoder> collected;

    size_t idx = 0;
    const char *rawId = nullptr;
    while (obs_enum_encoder_types(idx++, &rawId)) {
        if (!rawId || !*rawId) {
            continue;
        }
        if (obs_get_encoder_type(rawId) != OBS_ENCODER_VIDEO) {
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
        VideoEncoderOption opt;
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
            return e.opt.isHardware ? 13 : 14;
        }
        return e.opt.isHardware ? 15 : 16;
    };
    std::sort(collected.begin(), collected.end(), [&](const RankedEncoder &a, const RankedEncoder &b) {
        const int ra = rankOf(a);
        const int rb = rankOf(b);
        return (ra != rb) ? (ra < rb) : (a.opt.displayName < b.opt.displayName);
    });

    std::vector<VideoEncoderOption> result;
    result.reserve(collected.size());
    for (auto &e : collected) {
        result.push_back(std::move(e.opt));
    }
    return result;
}

QString VideoOutputManager::hardwareChannelSummary(const VideoOutputSlotConfig &cfg)
{
    return formatHardwareChannelSummary(cfg.obsOutputId, cfg.obsOutputSettingsJson);
}

QStringList VideoOutputManager::availableInputNames() const
{
    QStringList names;
    obs_frontend_source_list list = {};
    obs_frontend_get_scenes(&list);
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *src = list.sources.array[i];
        if (!src) {
            continue;
        }
        const char *rawName = obs_source_get_name(src);
        if (rawName && *rawName) {
            names.append(QString::fromUtf8(rawName));
        }
    }
    obs_frontend_source_list_free(&list);
    return names;
}

std::vector<MultiViewOverlayCell> VideoOutputManager::multiViewOverlayCells() const
{
    return multiViewCells_;
}

bool VideoOutputManager::isMultiViewSlot(int slotIndex) const
{
    if (!isValidSlotIndex(slotIndex)) {
        return false;
    }
    return slotConfigs_[static_cast<size_t>(slotIndex)].sourceKind == VideoOutputSourceKind::MultiView;
}

bool VideoOutputManager::isDestinationUsedByOtherSlot(int slotIndex,
                                                      VideoOutputTargetKind targetKind,
                                                      const QString &deviceKey,
                                                      int *ownerSlotOut,
                                                      const QString &settingsJson) const
{
    if (targetKind == VideoOutputTargetKind::Windowed) {
        return false;
    }

    QString resolvedKey = deviceKey.trimmed();
    if (targetKind == VideoOutputTargetKind::ScreenFullscreen && resolvedKey.isEmpty()) {
        if (QScreen *primary = QGuiApplication::primaryScreen()) {
            resolvedKey = primary->name();
        }
    } else if (targetKind == VideoOutputTargetKind::VirtualCamera) {
        if (resolvedKey.isEmpty()) {
            resolvedKey = QStringLiteral("virtualcam_output");
        }
        resolvedKey = extractHardwareConflictKey(resolvedKey, settingsJson);
        if (resolvedKey.isEmpty()) {
            resolvedKey = deviceKey.trimmed();
        }
    } else if (targetKind == VideoOutputTargetKind::Hardware ||
               targetKind == VideoOutputTargetKind::NetworkSrtNdi) {
        resolvedKey = extractHardwareConflictKey(resolvedKey, settingsJson);
    }

    if (resolvedKey.isEmpty()) {
        return false;
    }

    for (int i = 0; i < kSlotCount; ++i) {
        if (i == slotIndex || !isValidSlotIndex(i)) {
            continue;
        }
        const auto &other = slotConfigs_[static_cast<size_t>(i)];
        if (targetKind == VideoOutputTargetKind::ScreenFullscreen) {
            if (other.targetKind != VideoOutputTargetKind::ScreenFullscreen) {
                continue;
            }
            QString otherKey = other.screenName.trimmed();
            if (otherKey.isEmpty()) {
                if (QScreen *primary = QGuiApplication::primaryScreen()) {
                    otherKey = primary->name();
                }
            }
            if (otherKey == resolvedKey) {
                if (ownerSlotOut) {
                    *ownerSlotOut = i;
                }
                return true;
            }
        } else if (isObsOutputTarget(other.targetKind)) {
            QString otherKey = extractHardwareConflictKey(other.obsOutputId, other.obsOutputSettingsJson);
            if (otherKey.isEmpty() && other.targetKind == VideoOutputTargetKind::VirtualCamera) {
                otherKey = other.obsOutputId.trimmed().isEmpty()
                    ? QStringLiteral("virtualcam_output")
                    : other.obsOutputId.trimmed();
            }
            if (!otherKey.isEmpty() && otherKey == resolvedKey) {
                if (ownerSlotOut) {
                    *ownerSlotOut = i;
                }
                return true;
            }
        }
    }
    return false;
}

QString VideoOutputManager::findFirstAvailableScreenName(int excludeSlotIndex) const
{
    const auto screens = availableScreens();
    for (const auto &scr : screens) {
        if (!isDestinationUsedByOtherSlot(excludeSlotIndex, VideoOutputTargetKind::ScreenFullscreen, scr.name)) {
            return scr.name;
        }
    }
    return {};
}

void VideoOutputManager::normalizeInitialSlots()
{
    const auto screens = availableScreens();
    for (int i = 0; i < kSlotCount; ++i) {
        if (!isValidSlotIndex(i)) {
            continue;
        }
        auto &cfg = slotConfigs_[static_cast<size_t>(i)];
        if (isVirtualCamSlot(i)) {
            cfg.targetKind = VideoOutputTargetKind::VirtualCamera;
            if (cfg.obsOutputId.trimmed().isEmpty()) {
                cfg.obsOutputId = QStringLiteral("virtualcam_output");
            }
            continue;
        }
        if (cfg.targetKind == VideoOutputTargetKind::VirtualCamera) {
            cfg.targetKind = isNetworkOutputId(cfg.obsOutputId)
                ? VideoOutputTargetKind::NetworkSrtNdi
                : VideoOutputTargetKind::Hardware;
        } else if (cfg.targetKind == VideoOutputTargetKind::Hardware &&
                   isNetworkOutputId(cfg.obsOutputId)) {
            cfg.targetKind = VideoOutputTargetKind::NetworkSrtNdi;
        }
        if (cfg.targetKind == VideoOutputTargetKind::ScreenFullscreen) {
            if (cfg.screenName.trimmed().isEmpty() && !screens.empty()) {
                cfg.screenName = screens.front().name;
            }
            int owner = -1;
            if (isDestinationUsedByOtherSlot(i, VideoOutputTargetKind::ScreenFullscreen, cfg.screenName, &owner)) {
                const QString alt = findFirstAvailableScreenName(i);
                if (!alt.isEmpty()) {
                    cfg.screenName = alt;
                } else {
                    cfg.targetKind = VideoOutputTargetKind::Windowed;
                }
            }
        }
    }
}

int VideoOutputManager::maxAllowedConfigurableSlots() const
{
    const int allowed = checkVideoOutputEntitlement(LicenseManager::currentGlobalProof())
                            ? obs_inputswitcher::license_gate::kProVideoOutputSlots
                            : obs_inputswitcher::license_gate::kFreeVideoOutputSlots;
    return std::min(kMaxConfigurableSlots, allowed);
}

bool VideoOutputManager::isSlotAllowedByLicense(int slotIndex) const
{
    if (isVirtualCamSlot(slotIndex)) {
        return true;
    }
    return slotIndex >= 0 && slotIndex < maxAllowedConfigurableSlots();
}

bool VideoOutputManager::isTargetKindAllowedByLicense(VideoOutputTargetKind kind) const
{
    if (kind == VideoOutputTargetKind::Hardware ||
        kind == VideoOutputTargetKind::NetworkSrtNdi) {
        return checkVideoOutputEntitlement(LicenseManager::currentGlobalProof());
    }
    return true;
}

int VideoOutputManager::addConfigurableSlot()
{
    if (configurableSlotCount_ >= maxAllowedConfigurableSlots()) {
        return -1;
    }
    const int newIdx = configurableSlotCount_;
    ++configurableSlotCount_;

    auto &cfg = slotConfigs_[static_cast<size_t>(newIdx)];
    cfg = VideoOutputSlotConfig{};
    cfg.index = newIdx;
    cfg.label = defaultLabelForSlot(newIdx);
    cfg.targetKind = VideoOutputTargetKind::Windowed;
    cfg.obsOutputId.clear();

    savePreferences();
    emit slotsUpdated();
    return newIdx;
}

bool VideoOutputManager::removeConfigurableSlot(int slotIndex)
{
    if (!canRemoveConfigurableSlot(slotIndex)) {
        return false;
    }

    stopSlotInternal(slotIndex, false);

    std::vector<bool> shiftedActive;
    shiftedActive.reserve(static_cast<size_t>(configurableSlotCount_ - slotIndex));
    for (int i = slotIndex + 1; i < configurableSlotCount_; ++i) {
        shiftedActive.push_back(slotConfigs_[static_cast<size_t>(i)].active);
        if (slotConfigs_[static_cast<size_t>(i)].active) {
            stopSlotInternal(i, false);
        }
    }

    for (int i = slotIndex; i + 1 < configurableSlotCount_; ++i) {
        const VideoOutputSlotConfig &src = slotConfigs_[static_cast<size_t>(i + 1)];
        const bool wasDefaultLbl = isDefaultSlotLabel(i + 1, src.label);
        VideoOutputSlotConfig moved = src;
        moved.index = i;
        moved.active = false;
        if (wasDefaultLbl) {
            moved.label = defaultLabelForSlot(i);
        }
        slotConfigs_[static_cast<size_t>(i)] = std::move(moved);
    }

    const int tailIdx = configurableSlotCount_ - 1;
    slotConfigs_[static_cast<size_t>(tailIdx)] = VideoOutputSlotConfig{};
    slotConfigs_[static_cast<size_t>(tailIdx)].index = tailIdx;
    slotConfigs_[static_cast<size_t>(tailIdx)].label = defaultLabelForSlot(tailIdx);
    --configurableSlotCount_;

    for (size_t k = 0; k < shiftedActive.size(); ++k) {
        if (shiftedActive[k]) {
            startSlotInternal(slotIndex + static_cast<int>(k));
        }
    }

    savePreferences();
    emit slotsUpdated();
    emit activeCountChanged(activeOutputCount());
    return true;
}

void VideoOutputManager::updateSlotConfig(int slotIndex, const VideoOutputSlotConfig &config)
{
    if (!isValidSlotIndex(slotIndex)) {
        return;
    }

    VideoOutputSlotConfig next = config;
    next.index = slotIndex;
    next.lastError.clear();
    if (next.label.trimmed().isEmpty() || isDefaultSlotLabel(slotIndex, next.label)) {
        next.label = defaultLabelForSlot(slotIndex);
    }
    next.dskMask &= 0x0Fu;
    next.audioBus = std::clamp(next.audioBus, 0, kAudioBusCount - 1);

    if (isVirtualCamSlot(slotIndex)) {
        next.targetKind = VideoOutputTargetKind::VirtualCamera;
    } else if (next.targetKind == VideoOutputTargetKind::VirtualCamera) {
        next.targetKind = isNetworkOutputId(next.obsOutputId)
            ? VideoOutputTargetKind::NetworkSrtNdi
            : VideoOutputTargetKind::Hardware;
    }

    // Impede endereçar dois slots para o mesmo monitor físico ou mesmo canal físico
    if (next.targetKind == VideoOutputTargetKind::ScreenFullscreen) {
        if (next.screenName.trimmed().isEmpty()) {
            next.screenName = findFirstAvailableScreenName(slotIndex);
        }
        int owner = -1;
        if (next.screenName.isEmpty() ||
            isDestinationUsedByOtherSlot(slotIndex, VideoOutputTargetKind::ScreenFullscreen, next.screenName, &owner)) {
            const QString freeScreen = findFirstAvailableScreenName(slotIndex);
            if (!freeScreen.isEmpty()) {
                next.screenName = freeScreen;
            } else {
                next.targetKind = VideoOutputTargetKind::Windowed;
                if (owner >= 0) {
                    next.lastError = i18n::trFmt(
                        "VideoOutputs.Err.MonitorInUse",
                        slotDisplayLabel(owner));
                } else {
                    next.lastError = i18n::tr("VideoOutputs.Err.AllMonitorsInUse");
                }
            }
        }
    } else if (next.targetKind == VideoOutputTargetKind::VirtualCamera) {
        if (next.obsOutputId.trimmed().isEmpty() || !isSafePersistedOutputId(next.obsOutputId)) {
            if (!next.obsOutputId.trimmed().isEmpty()) {
                blog(LOG_WARNING, "[InputSwitcher] Rejected disallowed video output id '%s' in updateSlotConfig",
                     next.obsOutputId.toUtf8().constData());
            }
            const auto devs = availableVirtualCameraDevices();
            next.obsOutputId = !devs.empty() ? devs.front().id : QStringLiteral("virtualcam_output");
        }
        if (static_cast<size_t>(next.obsOutputSettingsJson.toUtf8().size()) > kMaxOutputSettingsJsonBytes) {
            next.obsOutputSettingsJson.clear();
        }
        int owner = -1;
        if (isDestinationUsedByOtherSlot(
                slotIndex, VideoOutputTargetKind::VirtualCamera, next.obsOutputId, &owner, next.obsOutputSettingsJson)) {
            next.lastError = i18n::trFmt(
                "VideoOutputs.Err.VirtualCamInUse",
                slotDisplayLabel(owner));
        }
    } else if (next.targetKind == VideoOutputTargetKind::Hardware) {
        const QString trimmedOut = next.obsOutputId.trimmed();
        if (trimmedOut.isEmpty() || trimmedOut == QLatin1String("virtualcam_output") ||
            isNetworkOutputId(trimmedOut) || !isSafePersistedOutputId(trimmedOut)) {
            const auto hwDevs = availableHardwareOutputDevices();
            next.obsOutputId = !hwDevs.empty() ? hwDevs.front().id : QString();
        }
        if (static_cast<size_t>(next.obsOutputSettingsJson.toUtf8().size()) > kMaxOutputSettingsJsonBytes) {
            blog(LOG_WARNING, "[InputSwitcher] Truncating/clearing oversized obsOutputSettingsJson (>64 KiB) on slot %d",
                 slotIndex + 1);
            next.obsOutputSettingsJson.clear();
        }
        int owner = -1;
        if (!next.obsOutputId.isEmpty() &&
            isDestinationUsedByOtherSlot(
                slotIndex, VideoOutputTargetKind::Hardware, next.obsOutputId, &owner, next.obsOutputSettingsJson)) {
            next.lastError = i18n::trFmt(
                "VideoOutputs.Err.HardwareChannelInUse",
                slotDisplayLabel(owner));
        }
    } else if (next.targetKind == VideoOutputTargetKind::NetworkSrtNdi) {
        const QString trimmedOut = next.obsOutputId.trimmed();
        if (trimmedOut.isEmpty() || !isNetworkOutputId(trimmedOut) || !isSafePersistedOutputId(trimmedOut)) {
            const auto netDevs = availableNetworkOutputDevices();
            next.obsOutputId = !netDevs.empty() ? netDevs.front().id : QString();
            if (next.obsOutputId == QLatin1String(kSrtOutputId)) {
                next.obsOutputSettingsJson = serializeSrtSettings(parseSrtSettings({}, slotIndex));
            } else {
                next.obsOutputSettingsJson.clear();
            }
        } else if (trimmedOut == QLatin1String(kSrtOutputId) && next.obsOutputSettingsJson.trimmed().isEmpty()) {
            next.obsOutputSettingsJson = serializeSrtSettings(parseSrtSettings({}, slotIndex));
        }
        if (static_cast<size_t>(next.obsOutputSettingsJson.toUtf8().size()) > kMaxOutputSettingsJsonBytes) {
            next.obsOutputSettingsJson.clear();
        }
        int owner = -1;
        if (!next.obsOutputId.isEmpty() &&
            isDestinationUsedByOtherSlot(
                slotIndex, VideoOutputTargetKind::NetworkSrtNdi, next.obsOutputId, &owner, next.obsOutputSettingsJson)) {
            const char *errKey = (next.obsOutputId == QLatin1String(kSrtOutputId))
                ? "VideoOutputs.Err.SrtPortInUse"
                : "VideoOutputs.Err.HardwareChannelInUse";
            next.lastError = i18n::trFmt(errKey, slotDisplayLabel(owner));
        }
    }

    auto &dst = slotConfigs_[static_cast<size_t>(slotIndex)];
    const bool wasActive = dst.active;
    const bool targetChanged = (dst.targetKind != next.targetKind) ||
                               (dst.obsOutputId != next.obsOutputId) ||
                               (dst.obsOutputSettingsJson != next.obsOutputSettingsJson);
    const bool verticalModeChanged =
        (dst.sourceKind == VideoOutputSourceKind::VerticalProgram) !=
        (next.sourceKind == VideoOutputSourceKind::VerticalProgram);
    const bool verticalLayerChanged =
        (dst.sourceKind == VideoOutputSourceKind::VerticalProgram) &&
        (next.sourceKind == VideoOutputSourceKind::VerticalProgram) &&
        ((dst.dskMask != next.dskMask) || (dst.includeVerticalOverlay != next.includeVerticalOverlay));
    const bool audioBusChanged = (dst.audioBus != next.audioBus) ||
                                 (dst.screenName != next.screenName);
    const bool presentationChanged = (dst.targetKind != next.targetKind) ||
                                       (dst.screenName != next.screenName) ||
                                       (dst.label != next.label);

    dst = next;
    dst.active = wasActive;

    savePreferences();

    if (wasActive) {
        auto &rt = runtimes_[static_cast<size_t>(slotIndex)];
        const uint8_t newVerticalMask = checkVideoOutputEntitlement(LicenseManager::currentGlobalProof())
            ? VerticalProgramManager::composeLayerMask(dst.dskMask, dst.includeVerticalOverlay)
            : VerticalProgramManager::kAllLayersMask;
        const bool needVerticalCanvasSwitch =
            isObsOutputTarget(dst.targetKind) &&
            verticalLayerChanged &&
            (rt.outputCanvas == nullptr) &&
            (newVerticalMask != VerticalProgramManager::kAllLayersMask);

        if (targetChanged || verticalModeChanged || needVerticalCanvasSwitch ||
            (isObsOutputTarget(dst.targetKind) && audioBusChanged)) {
            stopSlotInternal(slotIndex, false);
            startSlotInternal(slotIndex);
        } else {
            if (isObsOutputTarget(dst.targetKind) && verticalLayerChanged &&
                rt.outputCanvas && verticalProgramManager_) {
                verticalProgramManager_->applyLayerMaskToCanvas(rt.outputCanvas, newVerticalMask);
            }
            refreshActiveViews();
            if (!isObsOutputTarget(dst.targetKind) && audioBusChanged) {
                applySlotAudioRouting(slotIndex);
            }
            if (presentationChanged && rt.window) {
                rt.window->applyPresentationMode(dst.targetKind,
                                                 dst.screenName,
                                                 QStringLiteral("IpS — %1").arg(dst.label),
                                                 slotContentAspectSize(slotIndex));
            }
        }
    }

    emit slotChanged(slotIndex);
    emit slotsUpdated();
    emit activeCountChanged(activeOutputCount());
}

bool VideoOutputManager::setSlotActive(int slotIndex, bool active)
{
    if (!isValidSlotIndex(slotIndex)) {
        return false;
    }
    if (active) {
        return startSlotInternal(slotIndex);
    }
    slotConfigs_[static_cast<size_t>(slotIndex)].lastError.clear();
    stopSlotInternal(slotIndex, true);
    return true;
}

void VideoOutputManager::toggleSlotActive(int slotIndex)
{
    if (!isValidSlotIndex(slotIndex)) {
        return;
    }
    setSlotActive(slotIndex, !slotConfigs_[static_cast<size_t>(slotIndex)].active);
}

void VideoOutputManager::stopAllOutputs()
{
    for (int i = 0; i < kSlotCount; ++i) {
        stopSlotInternal(i, false);
    }
    emit slotsUpdated();
    emit activeCountChanged(0);
    emit virtualCamActiveChanged(false);
}

void VideoOutputManager::scheduleRefreshActiveViews()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (refreshViewsPending_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    QMetaObject::invokeMethod(this, &VideoOutputManager::refreshActiveViews, Qt::QueuedConnection);
}

void VideoOutputManager::refreshActiveViews()
{
    refreshViewsPending_.store(false, std::memory_order_release);
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    bool needMultiView = false;
    for (int i = 0; i < kSlotCount; ++i) {
        if (!isValidSlotIndex(i)) {
            continue;
        }
        const auto &cfg = slotConfigs_[static_cast<size_t>(i)];
        if (cfg.active && cfg.sourceKind == VideoOutputSourceKind::MultiView) {
            needMultiView = true;
            break;
        }
    }

    if (needMultiView) {
        rebuildMultiViewScene();
    }

    for (int i = 0; i < kSlotCount; ++i) {
        if (!isValidSlotIndex(i) || !slotConfigs_[static_cast<size_t>(i)].active) {
            continue;
        }
        auto &rt = runtimes_[static_cast<size_t>(i)];
        if (rt.renderState && rt.view) {
            // obs_view_set_source é thread-safe internamente no libobs; evita travar a thread gráfica no corte
            applySlotSourcesToView(i, rt.view, &rt);
        }
        if (rt.outputView) {
            applySlotSourcesToView(i, rt.outputView, nullptr);
        }
        if (rt.window) {
            rt.window->update();
        }
    }
}

QSize VideoOutputManager::slotContentAspectSize(int slotIndex) const
{
    if (isValidSlotIndex(slotIndex) &&
        slotConfigs_[static_cast<size_t>(slotIndex)].sourceKind == VideoOutputSourceKind::VerticalProgram) {
        if (verticalProgramManager_) {
            const VerticalProgramConfig vCfg = verticalProgramManager_->config();
            if (vCfg.width > 0 && vCfg.height > 0) {
                return QSize(vCfg.width, vCfg.height);
            }
        }
        return QSize(VerticalProgramManager::kDefaultWidth, VerticalProgramManager::kDefaultHeight);
    }

    obs_video_info ovi = {};
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        return QSize(static_cast<int>(ovi.base_width), static_cast<int>(ovi.base_height));
    }
    return QSize(1920, 1080);
}

QString VideoOutputManager::resolveAudioDeviceForSlot(const VideoOutputSlotConfig &cfg) const
{
    if (!audioBusManager_ || cfg.targetKind != VideoOutputTargetKind::ScreenFullscreen) {
        return {};
    }

    const QString scrLower = cfg.screenName.toLower();
    if (scrLower.startsWith(QStringLiteral("edp")) || scrLower.startsWith(QStringLiteral("lvds"))) {
        return {};
    }

    const auto devices = audioBusManager_->availableOutputDevices();
    const bool wantsDp = scrLower.contains(QStringLiteral("dp")) ||
                         scrLower.contains(QStringLiteral("displayport"));

    // Coleta todas as saídas HDMI/DisplayPort físicas disponíveis no sistema
    std::vector<QString> hdmiSinks;
    for (const auto &d : devices) {
        const QString idLow = d.id.toLower();
        const QString descLow = d.description.toLower();
        if (idLow.contains(QStringLiteral("hdmi")) ||
            descLow.contains(QStringLiteral("hdmi")) ||
            descLow.contains(QStringLiteral("displayport"))) {
            if (wantsDp && descLow.contains(QStringLiteral("displayport"))) {
                return d.id;
            }
            hdmiSinks.push_back(d.id);
        }
    }

    if (!hdmiSinks.empty()) {
        // Se houver múltiplas portas HDMI de áudio, tenta casar índice do monitor externo
        const auto screens = availableScreens();
        int extIdx = 0;
        for (const auto &scr : screens) {
            const QString sLow = scr.name.toLower();
            if (sLow.startsWith(QStringLiteral("edp")) || sLow.startsWith(QStringLiteral("lvds"))) {
                continue;
            }
            if (scr.name == cfg.screenName) {
                break;
            }
            ++extIdx;
        }
        if (extIdx >= 0 && static_cast<size_t>(extIdx) < hdmiSinks.size()) {
            return hdmiSinks[static_cast<size_t>(extIdx)];
        }
        return hdmiSinks.front();
    }

    return {};
}

void VideoOutputManager::applySlotAudioRouting(int slotIndex)
{
    if (!audioBusManager_ || slotIndex < 0 || slotIndex >= AudioOutputRouter::kAuxVideoSlotCount) {
        return;
    }

    const auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];
    if (cfg.targetKind != VideoOutputTargetKind::ScreenFullscreen) {
        audioBusManager_->clearVideoOutputAudioMirror(slotIndex);
        return;
    }

    const QString hdmiDeviceId = resolveAudioDeviceForSlot(cfg);
    if (hdmiDeviceId.isEmpty()) {
        audioBusManager_->clearVideoOutputAudioMirror(slotIndex);
        blog(LOG_INFO, "[InputSwitcher] Video slot %d ('%s'): no HDMI audio sink detected; mixer routing unchanged",
             slotIndex + 1, cfg.screenName.toUtf8().constData());
        return;
    }

    const int busIdx = std::clamp(cfg.audioBus, 0, kAudioBusCount - 1);
    audioBusManager_->setVideoOutputAudioMirror(slotIndex, busIdx, hdmiDeviceId);
    blog(LOG_INFO, "[InputSwitcher] Video slot %d parallel audio mirror: Bus %s -> '%s'",
         slotIndex + 1, busLetter(busIdx).toUtf8().constData(), hdmiDeviceId.toUtf8().constData());
}

void VideoOutputManager::restoreSlotAudioRouting(int slotIndex)
{
    if (!audioBusManager_ || slotIndex < 0 || slotIndex >= AudioOutputRouter::kAuxVideoSlotCount) {
        return;
    }
    audioBusManager_->clearVideoOutputAudioMirror(slotIndex);
}

bool VideoOutputManager::startSlotInternal(int slotIndex)
{
    if (shutDown_.load(std::memory_order_acquire) || !isValidSlotIndex(slotIndex)) {
        return false;
    }

    stopSlotInternal(slotIndex, false);

    auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];
    cfg.lastError.clear();

    if (!isSlotAllowedByLicense(slotIndex)) {
        cfg.lastError = i18n::tr("License.ProLock.VideoOutputs");
        emit slotChanged(slotIndex);
        emit slotsUpdated();
        return false;
    }
    if (!isTargetKindAllowedByLicense(cfg.targetKind)) {
        cfg.lastError = i18n::tr("License.ProLock.VideoOutputsProTarget");
        emit slotChanged(slotIndex);
        emit slotsUpdated();
        return false;
    }

    if ((cfg.targetKind == VideoOutputTargetKind::Hardware ||
         cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi) &&
        cfg.obsOutputId.trimmed().isEmpty()) {
        cfg.lastError = i18n::tr("VideoOutputs.Err.NoHardwareDeviceSelected");
        emit slotChanged(slotIndex);
        emit slotsUpdated();
        return false;
    }

    const QString key = (cfg.targetKind == VideoOutputTargetKind::ScreenFullscreen)
        ? cfg.screenName
        : cfg.obsOutputId;
    int owner = -1;
    if (isDestinationUsedByOtherSlot(slotIndex, cfg.targetKind, key, &owner, cfg.obsOutputSettingsJson)) {
        const char *errKey = "VideoOutputs.Err.PhysicalInUse";
        if (cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi &&
            cfg.obsOutputId == QLatin1String(kSrtOutputId)) {
            errKey = "VideoOutputs.Err.SrtPortInUse";
        } else if (cfg.targetKind == VideoOutputTargetKind::Hardware ||
                   cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi) {
            errKey = "VideoOutputs.Err.HardwareChannelInUse";
        }
        cfg.lastError = i18n::trFmt(errKey, slotDisplayLabel(owner));
        emit slotChanged(slotIndex);
        emit slotsUpdated();
        return false;
    }

    if (cfg.sourceKind == VideoOutputSourceKind::MultiView) {
        rebuildMultiViewScene();
    }

    bool ok = false;
    if (cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi &&
        cfg.obsOutputId == QLatin1String(kSrtOutputId)) {
        runtimes_[static_cast<size_t>(slotIndex)].srtRapidFailCount = 0;
        ok = startSrtOutputSlot(slotIndex);
    } else if (isObsOutputTarget(cfg.targetKind)) {
        ok = startObsOutputSlot(slotIndex);
    } else {
        ok = startProjectionWindowSlot(slotIndex);
    }

    cfg.active = ok;
    if (!ok && cfg.lastError.isEmpty()) {
        cfg.lastError = i18n::tr("VideoOutputs.Err.StartFailed");
    }

    emit slotChanged(slotIndex);
    emit slotsUpdated();
    emit activeCountChanged(activeOutputCount());
    if (isVirtualCamSlot(slotIndex)) {
        emit virtualCamActiveChanged(ok);
    }
    return ok;
}

void VideoOutputManager::stopSlotInternal(int slotIndex,
                                          bool emitSignals,
                                          bool outputAlreadyStopped,
                                          bool synchronousShutdown)
{
    if (slotIndex < 0 || slotIndex >= kSlotCount) {
        return;
    }

    auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];
    auto &rt = runtimes_[static_cast<size_t>(slotIndex)];

    ++rt.srtRelistenGen;
    rt.srtRapidFailCount = 0;
    rt.srtStartNs = 0;

    restoreSlotAudioRouting(slotIndex);

    if (rt.window) {
        VideoProjectionWindow *win = rt.window.data();
        rt.window = nullptr;
        win->programmaticClose_ = true;
        win->hide();
        win->close();
        win->deleteLater();
    }

    if (rt.renderState) {
        rt.renderState->visible.store(false, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> wLock(rt.renderState->widgetMutex);
            rt.renderState->window = nullptr;
        }
        {
            std::lock_guard<std::mutex> vLock(rt.renderState->viewMutex);
            rt.renderState->view = nullptr;
            rt.renderState->canvas = nullptr;
        }
        rt.renderState->alive.store(false, std::memory_order_release);
        rt.renderState.reset();
    }

    clearShowingRefs(rt);

    if (rt.view) {
        for (uint32_t ch = 0; ch < 8; ++ch) {
            obs_view_set_source(rt.view, ch, nullptr);
        }
        obs_view_destroy(rt.view);
        rt.view = nullptr;
    }

    const bool hadOutput = (rt.output != nullptr);
    releaseObsOutputRuntime(rt, outputAlreadyStopped, synchronousShutdown);
    if (!hadOutput && rt.holdsVerticalConsumer) {
        rt.holdsVerticalConsumer = false;
        if (verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
    }

    cfg.active = false;

    if (emitSignals) {
        emit slotChanged(slotIndex);
        emit slotsUpdated();
        emit activeCountChanged(activeOutputCount());
        if (isVirtualCamSlot(slotIndex)) {
            emit virtualCamActiveChanged(false);
        }
    }
}

bool VideoOutputManager::startProjectionWindowSlot(int slotIndex)
{
    auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];
    auto &rt = runtimes_[static_cast<size_t>(slotIndex)];

    auto state = std::make_shared<RenderSlotState>();
    state->slotIndex = slotIndex;

    if (cfg.sourceKind == VideoOutputSourceKind::VerticalProgram) {
        if (!verticalProgramManager_ || !verticalProgramManager_->acquireVideoConsumer()) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.VerticalCanvasUnavailable");
            return false;
        }
        obs_canvas_t *vCanvas = verticalProgramManager_->verticalCanvas();
        obs_video_info cOvi = {};
        if (!vCanvas || !obs_canvas_get_video_info(vCanvas, &cOvi) || cOvi.base_width == 0 || cOvi.base_height == 0) {
            verticalProgramManager_->releaseVideoConsumer();
            cfg.lastError = i18n::tr("VideoOutputs.Err.VerticalCanvasUnavailable");
            return false;
        }
        rt.view = obs_view_create();
        if (!rt.view) {
            verticalProgramManager_->releaseVideoConsumer();
            cfg.lastError = i18n::tr("VideoOutputs.Err.CreateViewFailed");
            return false;
        }
        applySlotSourcesToView(slotIndex, rt.view, nullptr);
        rt.holdsVerticalConsumer = true;
        state->view = rt.view;
        state->canvas = nullptr;
        state->overrideBaseW = cOvi.base_width;
        state->overrideBaseH = cOvi.base_height;
        state->isVertical = true;
    } else {
        rt.view = obs_view_create();
        if (!rt.view) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.CreateViewFailed");
            return false;
        }
        applySlotSourcesToView(slotIndex, rt.view, &rt);
        state->view = rt.view;
        state->canvas = nullptr;
        state->overrideBaseW = 0;
        state->overrideBaseH = 0;
        state->isVertical = false;
    }

    applySlotAudioRouting(slotIndex);

    rt.renderState = state;

    auto *win = new VideoProjectionWindow(this, slotIndex, state, nullptr);
    {
        std::lock_guard<std::mutex> wLock(state->widgetMutex);
        state->window = win;
    }
    rt.window = win;

    VideoOutputRenderHub::instance().addSlot(state);
    win->applyPresentationMode(cfg.targetKind,
                               cfg.screenName,
                               QStringLiteral("IpS — %1").arg(cfg.label),
                               slotContentAspectSize(slotIndex));
    return true;
}

bool VideoOutputManager::startObsOutputSlot(int slotIndex)
{
    auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];
    auto &rt = runtimes_[static_cast<size_t>(slotIndex)];

    if (cfg.obsOutputId.trimmed().isEmpty()) {
        if (cfg.targetKind == VideoOutputTargetKind::VirtualCamera) {
            cfg.obsOutputId = QStringLiteral("virtualcam_output");
        } else {
            cfg.lastError = i18n::tr("VideoOutputs.Err.NoHardwareDeviceSelected");
            return false;
        }
    }

    const QByteArray outIdUtf8 = cfg.obsOutputId.toUtf8();
    const uint32_t registeredFlags = obs_get_output_flags(outIdUtf8.constData());
    if (!isVirtualOrHardwareVideoOutput(cfg.obsOutputId, registeredFlags)) {
        blog(LOG_WARNING, "[InputSwitcher] Blocked non-allowlisted OBS output '%s' (flags=0x%x)",
             outIdUtf8.constData(), registeredFlags);
        cfg.lastError = i18n::trFmt("VideoOutputs.Err.DisallowedOutput", cfg.obsOutputId);
        return false;
    }

    if (cfg.obsOutputId == QLatin1String("virtualcam_output") && obs_frontend_virtualcam_active()) {
        obs_frontend_stop_virtualcam();
    }

    OBSDataAutoRelease settings = nullptr;
    if (!cfg.obsOutputSettingsJson.trimmed().isEmpty()) {
        const QByteArray jsonUtf8 = cfg.obsOutputSettingsJson.toUtf8();
        if (static_cast<size_t>(jsonUtf8.size()) > obs_inputswitcher::kMaxOutputSettingsJsonBytes) {
            blog(LOG_WARNING, "[InputSwitcher] Blocked oversized output settings JSON (%d bytes) for slot %d",
                 static_cast<int>(jsonUtf8.size()), slotIndex + 1);
            cfg.lastError = i18n::tr("VideoOutputs.Err.SettingsJsonTooLarge");
            return false;
        }
        QString parseErr;
        settings = obs_inputswitcher::parseObsJsonBounded(
            jsonUtf8, obs_inputswitcher::kMaxOutputSettingsJsonBytes, &parseErr);
        if (!settings) {
            blog(LOG_WARNING, "[InputSwitcher] Malformed obsOutputSettingsJson on video output slot %d (%s); using default settings",
                 slotIndex + 1, parseErr.toUtf8().constData());
        }
    }
    if (!settings) {
        settings = obs_data_create();
    }

    // DistroAV 6.x sets both ndi_name and ndi_groups defaults to "DistroAV output (changeme)",
    // which places streams into a hidden custom NDI group instead of public discovery.
    if (cfg.obsOutputId.compare(QLatin1String("ndi_output"), Qt::CaseInsensitive) == 0) {
        static constexpr const char kDistroAvPlaceholder[] = "DistroAV output (changeme)";
        const QString curGroup = QString::fromUtf8(obs_data_get_string(settings, "ndi_groups")).trimmed();
        if (!obs_data_has_user_value(settings, "ndi_groups") ||
            curGroup == QLatin1String(kDistroAvPlaceholder)) {
            obs_data_set_string(settings, "ndi_groups", "");
        }
        const QString curName = QString::fromUtf8(obs_data_get_string(settings, "ndi_name")).trimmed();
        if (!obs_data_has_user_value(settings, "ndi_name") ||
            curName.isEmpty() ||
            curName == QLatin1String(kDistroAvPlaceholder)) {
            const QString fallbackName = !cfg.label.trimmed().isEmpty()
                ? cfg.label.trimmed()
                : defaultLabelForSlot(slotIndex);
            obs_data_set_string(settings, "ndi_name", fallbackName.toUtf8().constData());
        }
    }

    video_t *viewVideo = nullptr;
    if (cfg.sourceKind == VideoOutputSourceKind::VerticalProgram) {
        if (!verticalProgramManager_ || !verticalProgramManager_->acquireVideoConsumer()) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.VerticalCanvasUnavailable");
            return false;
        }
        const uint8_t vMask = checkVideoOutputEntitlement(LicenseManager::currentGlobalProof())
            ? VerticalProgramManager::composeLayerMask(cfg.dskMask, cfg.includeVerticalOverlay)
            : VerticalProgramManager::kAllLayersMask;
        if (vMask == VerticalProgramManager::kAllLayersMask) {
            viewVideo = verticalProgramManager_->verticalVideo();
        } else {
            const QByteArray canvasName =
                QStringLiteral("InputSwitcher Vertical Out %1").arg(slotIndex + 1).toUtf8();
            rt.outputCanvas = verticalProgramManager_->createFilteredCanvas(canvasName.constData(), vMask);
            viewVideo = rt.outputCanvas ? obs_canvas_get_video(rt.outputCanvas) : nullptr;
        }
        if (!viewVideo) {
            VerticalProgramManager::destroyFilteredCanvas(rt.outputCanvas);
            verticalProgramManager_->releaseVideoConsumer();
            cfg.lastError = i18n::tr("VideoOutputs.Err.VerticalCanvasUnavailable");
            return false;
        }
        rt.holdsVerticalConsumer = true;
    } else {
        rt.outputView = obs_view_create();
        if (!rt.outputView) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.CreateVirtualCamViewFailed");
            return false;
        }

        applySlotSourcesToView(slotIndex, rt.outputView, nullptr);
        viewVideo = obs_view_add(rt.outputView);
        if (!viewVideo) {
            obs_view_destroy(rt.outputView);
            rt.outputView = nullptr;
            cfg.lastError = i18n::tr("VideoOutputs.Err.InitPipelineFailed");
            return false;
        }
    }

    const QByteArray outNameUtf8 = QStringLiteral("inputswitcher_out_%1").arg(slotIndex + 1).toUtf8();
    obs_output_t *out = obs_output_create(outIdUtf8.constData(), outNameUtf8.constData(), settings, nullptr);
    if (!out) {
        if (rt.outputView) {
            obs_view_remove(rt.outputView);
            obs_view_destroy(rt.outputView);
            rt.outputView = nullptr;
        }
        VerticalProgramManager::destroyFilteredCanvas(rt.outputCanvas);
        if (rt.holdsVerticalConsumer) {
            rt.holdsVerticalConsumer = false;
            if (verticalProgramManager_) {
                verticalProgramManager_->releaseVideoConsumer();
            }
        }
        cfg.lastError = i18n::trFmt("VideoOutputs.Err.CreateOutputFailed", cfg.obsOutputId);
        return false;
    }

    obs_output_set_media(out, viewVideo, obs_get_audio());
    const uint32_t outFlags = obs_output_get_flags(out);
    const size_t busIdx = static_cast<size_t>(std::clamp(cfg.audioBus, 0, kAudioBusCount - 1));
    if ((outFlags & OBS_OUTPUT_MULTI_TRACK) != 0) {
        obs_output_set_mixers(out, size_t(1) << busIdx);
    } else {
        obs_output_set_mixer(out, busIdx);
    }

    rt.output = out;
    if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
        rt.outputStopSignal.Connect(sh, "stop", &VideoOutputManager::onObsOutputStopped, this);
    }

    rt.starting = true;
    const bool started = obs_output_start(out);
    rt.starting = false;

    if (!started) {
        const char *rawErr = obs_output_get_last_error(out);
        cfg.lastError = (rawErr && *rawErr)
            ? QString::fromUtf8(rawErr)
            : i18n::trFmt("VideoOutputs.Err.VirtualCamStartRefused", cfg.obsOutputId);
        releaseObsOutputRuntime(rt, true, false);
        return false;
    }

    if (audioBusManager_) {
        audioBusManager_->refreshAudioCallbackPriority();
        audioBusManager_->scheduleReprioritizeCallbacks();
    }

    blog(LOG_INFO, "[InputSwitcher] Started OBS output slot %d (%s, target=%d) bus=%s",
         slotIndex + 1, outIdUtf8.constData(), static_cast<int>(cfg.targetKind),
         busLetter(static_cast<int>(busIdx)).toUtf8().constData());
    return true;
}

bool VideoOutputManager::startSrtOutputSlot(int slotIndex, bool quietRelisten)
{
    auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];
    auto &rt = runtimes_[static_cast<size_t>(slotIndex)];

    if (obs_get_output_flags("ffmpeg_mpegts_muxer") == 0) {
        cfg.lastError = i18n::tr("VideoOutputs.Err.SrtUnavailable");
        return false;
    }

    const SrtOutputSettings srt = parseSrtSettings(cfg.obsOutputSettingsJson, slotIndex);
    if (srt.mode != QLatin1String("listener") && srt.host.trimmed().isEmpty()) {
        cfg.lastError = i18n::tr("VideoOutputs.Err.SrtHostRequired");
        return false;
    }
    if (!srt.passphrase.isEmpty()) {
        const qsizetype len = srt.passphrase.toUtf8().size();
        if (len < 10 || len > 79) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.SrtPassphraseLength");
            return false;
        }
    }

    video_t *viewVideo = nullptr;
    if (cfg.sourceKind == VideoOutputSourceKind::VerticalProgram) {
        if (!verticalProgramManager_ || !verticalProgramManager_->acquireVideoConsumer()) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.VerticalCanvasUnavailable");
            return false;
        }
        const uint8_t vMask = checkVideoOutputEntitlement(LicenseManager::currentGlobalProof())
            ? VerticalProgramManager::composeLayerMask(cfg.dskMask, cfg.includeVerticalOverlay)
            : VerticalProgramManager::kAllLayersMask;
        if (vMask == VerticalProgramManager::kAllLayersMask) {
            viewVideo = verticalProgramManager_->verticalVideo();
        } else {
            const QByteArray canvasName =
                QStringLiteral("InputSwitcher Vertical SRT %1").arg(slotIndex + 1).toUtf8();
            rt.outputCanvas = verticalProgramManager_->createFilteredCanvas(canvasName.constData(), vMask);
            viewVideo = rt.outputCanvas ? obs_canvas_get_video(rt.outputCanvas) : nullptr;
        }
        if (!viewVideo) {
            VerticalProgramManager::destroyFilteredCanvas(rt.outputCanvas);
            verticalProgramManager_->releaseVideoConsumer();
            cfg.lastError = i18n::tr("VideoOutputs.Err.VerticalCanvasUnavailable");
            return false;
        }
        rt.holdsVerticalConsumer = true;
    } else {
        rt.outputView = obs_view_create();
        if (!rt.outputView) {
            cfg.lastError = i18n::tr("VideoOutputs.Err.CreateViewFailed");
            return false;
        }

        applySlotSourcesToView(slotIndex, rt.outputView, nullptr);
        viewVideo = obs_view_add(rt.outputView);
        if (!viewVideo) {
            obs_view_destroy(rt.outputView);
            rt.outputView = nullptr;
            cfg.lastError = i18n::tr("VideoOutputs.Err.InitPipelineFailed");
            return false;
        }
    }

    QStringList candidateEncoders;
    const auto encOpts = availableSrtVideoEncoders();
    if (srt.videoEncoderId != QLatin1String("auto")) {
        for (const auto &opt : encOpts) {
            if (opt.id == srt.videoEncoderId) {
                candidateEncoders << opt.id;
                break;
            }
        }
    }
    for (const auto &opt : encOpts) {
        if (!candidateEncoders.contains(opt.id)) {
            candidateEncoders << opt.id;
        }
    }
    if (candidateEncoders.isEmpty()) {
        candidateEncoders << QStringLiteral("obs_x264");
    }

    // Determine audio encoder id once
    QString audioEncId;
    if (obs_get_encoder_type("ffmpeg_aac") == OBS_ENCODER_AUDIO) {
        audioEncId = QStringLiteral("ffmpeg_aac");
    } else {
        size_t eIdx = 0;
        const char *eid = nullptr;
        while (obs_enum_encoder_types(eIdx++, &eid)) {
            if (eid && obs_get_encoder_type(eid) == OBS_ENCODER_AUDIO) {
                const char *codec = obs_get_encoder_codec(eid);
                if (codec && QString::fromUtf8(codec).toLower() == QLatin1String("aac")) {
                    audioEncId = QString::fromUtf8(eid);
                    break;
                }
            }
        }
    }
    if (audioEncId.isEmpty()) {
        if (rt.outputView) {
            obs_view_remove(rt.outputView);
            obs_view_destroy(rt.outputView);
            rt.outputView = nullptr;
        }
        VerticalProgramManager::destroyFilteredCanvas(rt.outputCanvas);
        if (rt.holdsVerticalConsumer) {
            rt.holdsVerticalConsumer = false;
            if (verticalProgramManager_) {
                verticalProgramManager_->releaseVideoConsumer();
            }
        }
        cfg.lastError = i18n::tr("VideoOutputs.Err.SrtEncoderFailed");
        return false;
    }

    const QString srtUrl = buildSrtUrl(srt, false);
    const size_t busIdx = static_cast<size_t>(std::clamp(cfg.audioBus, 0, kAudioBusCount - 1));
    OBSDataAutoRelease svcSettings = obs_data_create();
    obs_data_set_string(svcSettings, "server", srtUrl.toUtf8().constData());
    obs_data_set_string(svcSettings, "key", "");

    const int tryLimit = (srt.videoEncoderId == QLatin1String("auto")) ? candidateEncoders.size() : 1;
    QString lastStartErr;
    QString chosenVideoEnc;

    for (int attempt = 0; attempt < tryLimit; ++attempt) {
        const QString vEncId = candidateEncoders.at(attempt);
        const QByteArray vEncIdUtf8 = vEncId.toUtf8();

        OBSDataAutoRelease vSettings = obs_encoder_defaults(vEncIdUtf8.constData());
        if (!vSettings) {
            vSettings = obs_data_create();
        }
        obs_data_set_string(vSettings, "rate_control", "CBR");
        obs_data_set_int(vSettings, "bitrate", std::clamp(srt.videoBitrateKbps, 500, 50000));
        obs_data_set_int(vSettings, "keyint_sec", std::clamp(srt.keyintSec, 1, 10));
        if (vEncId == QLatin1String("obs_x264")) {
            obs_data_set_string(vSettings, "preset", "veryfast");
            obs_data_set_string(vSettings, "tune", "zerolatency");
        }
        const QByteArray customEncUtf8 = srt.videoEncoderSettingsJson.trimmed().toUtf8();
        if (vEncId == srt.videoEncoderId &&
            !customEncUtf8.isEmpty() &&
            customEncUtf8.size() <= 32768) {
            OBSDataAutoRelease overlay = obs_data_create_from_json(customEncUtf8.constData());
            if (overlay) {
                obs_data_apply(vSettings, overlay);
            }
        }

        const QByteArray vEncName = QStringLiteral("inputswitcher_srt_v_%1_%2").arg(slotIndex + 1).arg(attempt).toUtf8();
        obs_encoder_t *vEnc = obs_video_encoder_create(vEncIdUtf8.constData(), vEncName.constData(), vSettings, nullptr);
        if (!vEnc) {
            continue;
        }
        obs_encoder_set_video(vEnc, viewVideo);

        OBSDataAutoRelease aSettings = obs_encoder_defaults(audioEncId.toUtf8().constData());
        if (!aSettings) {
            aSettings = obs_data_create();
        }
        obs_data_set_int(aSettings, "bitrate", std::clamp(srt.audioBitrateKbps, 64, 320));
        const QByteArray aEncName = QStringLiteral("inputswitcher_srt_a_%1_%2").arg(slotIndex + 1).arg(attempt).toUtf8();
        obs_encoder_t *aEnc = obs_audio_encoder_create(
            audioEncId.toUtf8().constData(), aEncName.constData(), aSettings, busIdx, nullptr);
        if (!aEnc) {
            obs_encoder_release(vEnc);
            continue;
        }
        obs_encoder_set_audio(aEnc, obs_get_audio());

        const QByteArray svcName = QStringLiteral("inputswitcher_srt_svc_%1_%2").arg(slotIndex + 1).arg(attempt).toUtf8();
        obs_service_t *svc = obs_service_create("rtmp_custom", svcName.constData(), svcSettings, nullptr);
        if (!svc) {
            obs_encoder_release(aEnc);
            obs_encoder_release(vEnc);
            continue;
        }

        OBSDataAutoRelease outSettings = obs_output_defaults("ffmpeg_mpegts_muxer");
        if (!outSettings) {
            outSettings = obs_data_create();
        }
        const QByteArray outName = QStringLiteral("inputswitcher_srt_out_%1").arg(slotIndex + 1).toUtf8();
        obs_output_t *out = obs_output_create("ffmpeg_mpegts_muxer", outName.constData(), outSettings, nullptr);
        if (!out) {
            obs_service_release(svc);
            obs_encoder_release(aEnc);
            obs_encoder_release(vEnc);
            continue;
        }

        obs_output_set_video_encoder(out, vEnc);
        obs_output_set_audio_encoder(out, aEnc, 0);
        obs_output_set_service(out, svc);
        if (srt.mode == QLatin1String("listener") || srt.mode == QLatin1String("rendezvous")) {
            // Avoid libobs auto-reconnect fighting our clean bounded re-listen loop.
            obs_output_set_reconnect_settings(out, 0, 0);
        }

        rt.output = out;
        rt.service = svc;
        rt.videoEncoder = vEnc;
        rt.audioEncoder = aEnc;
        if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
            rt.outputStopSignal.Connect(sh, "stop", &VideoOutputManager::onObsOutputStopped, this);
        }

        rt.starting = true;
        const bool started = obs_output_start(out);
        rt.starting = false;

        if (started) {
            rt.srtStartNs = os_gettime_ns();
            chosenVideoEnc = vEncId;
            break;
        }

        const char *rawErr = obs_output_get_last_error(out);
        lastStartErr = (rawErr && *rawErr) ? QString::fromUtf8(rawErr) : QString();
        rt.outputStopSignal.Disconnect();
        obs_output_release(rt.output);
        rt.output = nullptr;
        obs_encoder_release(rt.videoEncoder);
        rt.videoEncoder = nullptr;
        obs_encoder_release(rt.audioEncoder);
        rt.audioEncoder = nullptr;
        obs_service_release(rt.service);
        rt.service = nullptr;
    }

    if (chosenVideoEnc.isEmpty()) {
        releaseObsOutputRuntime(rt, true, false);
        cfg.lastError = !lastStartErr.isEmpty()
            ? lastStartErr
            : i18n::tr("VideoOutputs.Err.SrtEncoderFailed");
        return false;
    }

    if (audioBusManager_) {
        audioBusManager_->refreshAudioCallbackPriority();
        audioBusManager_->scheduleReprioritizeCallbacks();
    }

    if (!quietRelisten) {
        const QString safeUrl = buildSrtUrl(srt, true);
        blog(LOG_INFO, "[InputSwitcher] Started SRT output slot %d (%s, enc=%s, bus=%s)",
             slotIndex + 1,
             safeUrl.toUtf8().constData(),
             chosenVideoEnc.toUtf8().constData(),
             busLetter(static_cast<int>(busIdx)).toUtf8().constData());
    }
    return true;
}

void VideoOutputManager::onPendingTeardownStopped(void *privateData, calldata_t *)
{
    obs_inputswitcher::safeInvoke("VideoOutputManager::onPendingTeardownStopped", [&]() {
        auto *rawTd = static_cast<PendingOutputTeardown *>(privateData);
        if (!rawTd) {
            return;
        }
        rawTd->stopFired.store(true, std::memory_order_release);
        QPointer<VideoOutputManager> guard = rawTd->owner;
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

void VideoOutputManager::finalizePendingTeardown(const std::shared_ptr<PendingOutputTeardown> &td)
{
    if (!td || td->finalized.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    const bool holdsVConsumer = td->holdsVerticalConsumer;
    td->destroyHandles();
    if (holdsVConsumer && verticalProgramManager_) {
        verticalProgramManager_->releaseVideoConsumer();
    }
    std::erase_if(pendingTeardowns_, [&](const std::shared_ptr<PendingOutputTeardown> &item) {
        return item.get() == td.get();
    });
    blog(LOG_INFO, "[InputSwitcher] Finalized async output teardown cleanly");
}

void VideoOutputManager::flushAllPendingTeardowns()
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

void VideoOutputManager::stopVerticalSlotsSynchronously()
{
    bool stoppedAny = false;
    for (int i = 0; i < kSlotCount; ++i) {
        if (!isValidSlotIndex(i)) {
            continue;
        }
        const auto &cfg = slotConfigs_[static_cast<size_t>(i)];
        const auto &rt = runtimes_[static_cast<size_t>(i)];
        if (rt.holdsVerticalConsumer ||
            (cfg.active && cfg.sourceKind == VideoOutputSourceKind::VerticalProgram)) {
            stopSlotInternal(i, false, false, true);
            stoppedAny = true;
        }
    }

    auto remaining = std::move(pendingTeardowns_);
    pendingTeardowns_.clear();
    for (const auto &td : remaining) {
        if (!td || td->finalized.load(std::memory_order_acquire)) {
            continue;
        }
        if (td->holdsVerticalConsumer) {
            if (td->output && !td->stopFired.load(std::memory_order_acquire)) {
                obs_output_set_reconnect_settings(td->output, 0, 0);
                obs_output_force_stop(td->output);
                for (int k = 0; k < 150 && !td->stopFired.load(std::memory_order_acquire); ++k) {
                    os_sleep_ms(20);
                }
            }
            td->finalized.store(true, std::memory_order_release);
            td->destroyHandles();
            if (verticalProgramManager_) {
                verticalProgramManager_->releaseVideoConsumer();
            }
        } else {
            pendingTeardowns_.push_back(td);
        }
    }

    if (stoppedAny) {
        emit slotsUpdated();
        emit activeCountChanged(activeOutputCount());
    }
}

void VideoOutputManager::releaseObsOutputRuntime(SlotRuntime &rt,
                                                 bool outputAlreadyStopped,
                                                 bool synchronousShutdown)
{
    obs_output_t *out = rt.output;
    obs_encoder_t *vEnc = rt.videoEncoder;
    obs_encoder_t *aEnc = rt.audioEncoder;
    obs_service_t *svc = rt.service;
    obs_view_t *view = rt.outputView;
    obs_canvas_t *outCanvas = rt.outputCanvas;
    const bool holdsVConsumer = rt.holdsVerticalConsumer;

    rt.output = nullptr;
    rt.videoEncoder = nullptr;
    rt.audioEncoder = nullptr;
    rt.service = nullptr;
    rt.outputView = nullptr;
    rt.outputCanvas = nullptr;
    rt.holdsVerticalConsumer = false;

    if (!out) {
        rt.outputStopSignal.Disconnect();
        if (vEnc) obs_encoder_release(vEnc);
        if (aEnc) obs_encoder_release(aEnc);
        if (svc) obs_service_release(svc);
        destroyObsViewSafe(view);
        VerticalProgramManager::destroyFilteredCanvas(outCanvas);
        if (holdsVConsumer && verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
        return;
    }

    const bool isEncodedOrAsync = (vEnc != nullptr || aEnc != nullptr || svc != nullptr);

    if (outputAlreadyStopped) {
        rt.outputStopSignal.Disconnect();
        PendingOutputTeardown syncTd;
        syncTd.output = out;
        syncTd.videoEncoder = vEnc;
        syncTd.audioEncoder = aEnc;
        syncTd.service = svc;
        syncTd.outputView = view;
        syncTd.outputCanvas = outCanvas;
        syncTd.holdsVerticalConsumer = holdsVConsumer;
        syncTd.destroyHandles();
        if (holdsVConsumer && verticalProgramManager_) {
            verticalProgramManager_->releaseVideoConsumer();
        }
        return;
    }

    if (synchronousShutdown) {
        PendingOutputTeardown syncTd;
        syncTd.output = out;
        syncTd.videoEncoder = vEnc;
        syncTd.audioEncoder = aEnc;
        syncTd.service = svc;
        syncTd.outputView = view;
        syncTd.outputCanvas = outCanvas;
        syncTd.holdsVerticalConsumer = holdsVConsumer;
        if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
            syncTd.stopSignal.Connect(sh, "stop", &VideoOutputManager::onPendingTeardownStopped, &syncTd);
        }
        rt.outputStopSignal.Disconnect();
        obs_output_set_reconnect_settings(out, 0, 0);
        obs_output_force_stop(out);
        for (int k = 0;
             k < 150 && (!syncTd.stopFired.load(std::memory_order_acquire) ||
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

    auto td = std::make_shared<PendingOutputTeardown>();
    td->owner = this;
    td->output = out;
    td->videoEncoder = vEnc;
    td->audioEncoder = aEnc;
    td->service = svc;
    td->outputView = view;
    td->outputCanvas = outCanvas;
    td->holdsVerticalConsumer = holdsVConsumer;

    pendingTeardowns_.push_back(td);
    if (signal_handler_t *sh = obs_output_get_signal_handler(out)) {
        td->stopSignal.Connect(sh, "stop", &VideoOutputManager::onPendingTeardownStopped, td.get());
    }
    rt.outputStopSignal.Disconnect();

    obs_output_set_reconnect_settings(out, 0, 0);
    obs_output_force_stop(out);

    // Raw/virtualcam outputs only: safety fallback in case a third-party driver never emits "stop".
    if (!isEncodedOrAsync) {
        QPointer<VideoOutputManager> guard(this);
        QTimer::singleShot(2000, this, [guard, td]() {
            if (!guard || td->finalized.load(std::memory_order_acquire)) {
                return;
            }
            if (!td->output || !obs_output_active(td->output)) {
                guard->finalizePendingTeardown(td);
            }
        });
    }
}

void VideoOutputManager::clearShowingRefs(SlotRuntime &rt)
{
    for (const auto &weak : rt.showingRefs) {
        OBSSourceAutoRelease src = OBSGetStrongRef(weak);
        if (src) {
            obs_source_dec_showing(src);
        }
    }
    rt.showingRefs.clear();
}

void VideoOutputManager::applySlotSourcesToView(int slotIndex, obs_view_t *view, SlotRuntime *showingOwner)
{
    if (!view || !isValidSlotIndex(slotIndex)) {
        return;
    }

    const auto &cfg = slotConfigs_[static_cast<size_t>(slotIndex)];

    std::array<OBSSource, 8> targetSources{};
    std::vector<OBSWeakSource> nextShowingRefs;

    auto setChannel = [&](uint32_t ch, obs_source_t *src, bool incShowing) {
        if (ch >= 8) {
            return;
        }
        targetSources[ch] = OBSSource(src);
        if (src && incShowing && showingOwner) {
            obs_source_inc_showing(src);
            nextShowingRefs.push_back(OBSGetWeakRef(src));
        }
    };

    uint32_t nextChannel = 1;

    switch (cfg.sourceKind) {
    case VideoOutputSourceKind::Program: {
        OBSSourceAutoRelease prog = obs_get_output_source(0);
        if (!prog) {
            prog = obs_frontend_get_current_scene();
        }
        setChannel(0, prog.Get(), false);
        if (dskEngine_) {
            for (int d = 0; d < kDskCount && d < DskEngine::kSlotCount; ++d) {
                if ((cfg.dskMask & (1u << d)) != 0 && dskEngine_->isSlotActive(d)) {
                    const uint32_t dskCh = dskEngine_->slotChannel(d);
                    if (dskCh > 0 && nextChannel < 8) {
                        OBSSourceAutoRelease dskSrc = obs_get_output_source(dskCh);
                        if (dskSrc) {
                            setChannel(nextChannel++, dskSrc.Get(), false);
                        }
                    }
                }
            }
        }
        break;
    }

    case VideoOutputSourceKind::Preview: {
        OBSSourceAutoRelease pvw = obs_frontend_preview_program_mode_active()
            ? obs_frontend_get_current_preview_scene()
            : obs_frontend_get_current_scene();
        setChannel(0, pvw.Get(), showingOwner != nullptr);
        break;
    }

    case VideoOutputSourceKind::MultiView: {
        ensureMultiViewScene();
        if (multiViewScene_) {
            setChannel(0, obs_scene_get_source(multiViewScene_), showingOwner != nullptr);
        }
        break;
    }

    case VideoOutputSourceKind::Input: {
        OBSSourceAutoRelease src = findSourceByName(cfg.sourceName);
        setChannel(0, src.Get(), showingOwner != nullptr);
        break;
    }

    case VideoOutputSourceKind::VerticalProgram: {
        if (verticalProgramManager_) {
            const uint8_t mask = checkVideoOutputEntitlement(LicenseManager::currentGlobalProof())
                ? VerticalProgramManager::composeLayerMask(cfg.dskMask, cfg.includeVerticalOverlay)
                : VerticalProgramManager::kAllLayersMask;
            setChannel(0, verticalProgramManager_->verticalLayerSource(0), false);
            for (int d = 0; d < kDskCount; ++d) {
                if ((mask & (1u << d)) != 0) {
                    setChannel(static_cast<uint32_t>(1 + d),
                               verticalProgramManager_->verticalLayerSource(1 + d),
                               false);
                }
            }
            if ((mask & VerticalProgramManager::kOverlayMaskBit) != 0) {
                setChannel(5, verticalProgramManager_->verticalLayerSource(5), false);
            }
        }
        break;
    }
    }

    // Atualiza os canais da view primeiro e só então decrementa showingRefs antigos para evitar flicker de decoder
    for (uint32_t ch = 0; ch < 8; ++ch) {
        obs_view_set_source(view, ch, targetSources[ch].Get());
    }

    if (showingOwner) {
        std::vector<OBSWeakSource> oldRefs;
        oldRefs.swap(showingOwner->showingRefs);
        showingOwner->showingRefs = std::move(nextShowingRefs);
        for (const auto &weak : oldRefs) {
            OBSSourceAutoRelease src = OBSGetStrongRef(weak);
            if (src) {
                obs_source_dec_showing(src);
            }
        }
    }
}

void VideoOutputManager::ensureMultiViewScene()
{
    if (multiViewScene_) {
        return;
    }
    multiViewScene_ = obs_scene_create_private("__inputswitcher_multiview");

    auto makeSolidColor = [](const char *name, int64_t abgr) -> OBSSource {
        OBSDataAutoRelease s = obs_data_create();
        obs_data_set_int(s, "color", abgr);
        obs_data_set_int(s, "width", 64);
        obs_data_set_int(s, "height", 64);
        OBSSourceAutoRelease created = obs_source_create_private("color_source", name, s);
        return OBSSource(created.Get());
    };

    mvBgColor_ = makeSolidColor("__is_mv_bg", 0xFF120E0BLL);
    mvGrayColor_ = makeSolidColor("__is_mv_gray", 0xFF3D312BLL);
    mvGreenColor_ = makeSolidColor("__is_mv_green", 0xFF4AA316LL);
    mvRedColor_ = makeSolidColor("__is_mv_red", 0xFF2626DCLL);

    rebuildMultiViewScene();
}

void VideoOutputManager::clearMultiViewSceneItems()
{
    multiViewCache_ = {};
    multiViewCells_.clear();
    ++multiViewVersion_;
    if (!multiViewScene_) {
        return;
    }
    std::vector<OBSSceneItem> existing;
    obs_scene_enum_items(
        multiViewScene_,
        [](obs_scene_t *, obs_sceneitem_t *item, void *p) -> bool {
            return obs_inputswitcher::safeInvokeRet("VideoOutputManager::clearMultiViewSceneItems", true, [&]() {
                if (item) {
                    static_cast<std::vector<OBSSceneItem> *>(p)->push_back(item);
                }
                return true;
            });
        },
        &existing);
    for (auto &item : existing) {
        obs_sceneitem_remove(item);
    }
}

void VideoOutputManager::rebuildMultiViewScene()
{
    if (rebuildingMultiView_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (!multiViewScene_) {
        ensureMultiViewScene();
        return;
    }
    rebuildingMultiView_ = true;

    obs_video_info ovi = {};
    float cw = 1920.0f;
    float ch = 1080.0f;
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        cw = static_cast<float>(ovi.base_width);
        ch = static_cast<float>(ovi.base_height);
    }

    OBSSourceAutoRelease progSrc = obs_frontend_get_current_scene();
    OBSSourceAutoRelease pvwSrc = obs_frontend_preview_program_mode_active()
        ? obs_frontend_get_current_preview_scene()
        : obs_frontend_get_current_scene();

    std::vector<InputEntry> inputs;
    if (inputManager_) {
        inputs = inputManager_->cachedEntries();
    }
    const size_t maxCells = std::min<size_t>(8, inputs.size());

    const float pad = std::round(cw * 0.008f);
    const float border = std::max(3.0f, std::round(cw * 0.0025f));
    const float topH = std::round(ch * 0.50f);
    const float topW = (cw - pad * 3.0f) * 0.5f;

    auto placeItem = [](obs_scene_t *sc, obs_source_t *src, float x, float y, float w, float h, bool stretch) -> obs_sceneitem_t * {
        if (!sc || !src || src == obs_scene_get_source(sc)) {
            return nullptr;
        }
        obs_sceneitem_t *item = obs_scene_add(sc, src);
        if (!item) {
            return nullptr;
        }
        vec2 pos{x, y};
        vec2 bounds{std::max(8.0f, w), std::max(8.0f, h)};
        obs_sceneitem_set_pos(item, &pos);
        obs_sceneitem_set_bounds_type(item, stretch ? OBS_BOUNDS_STRETCH : OBS_BOUNDS_SCALE_INNER);
        obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
        obs_sceneitem_set_bounds(item, &bounds);
        return item;
    };

    const char *pvwRaw = pvwSrc ? obs_source_get_name(pvwSrc) : nullptr;
    const QString pvwTitle = pvwRaw
        ? QStringLiteral("PVW — %1").arg(QString::fromUtf8(pvwRaw))
        : QStringLiteral("PVW");
    const char *pgmRaw = progSrc ? obs_source_get_name(progSrc) : nullptr;
    const QString pgmTitle = pgmRaw
        ? QStringLiteral("PGM — %1").arg(QString::fromUtf8(pgmRaw))
        : QStringLiteral("PGM");

    // Caminho rápido: se resolução e lista de cenas do grid não mudaram, atualiza bordas de tally e PVW/PGM in-place
    bool gridMatches = multiViewCache_.valid &&
                       std::fabs(multiViewCache_.canvasW - cw) < 0.5f &&
                       std::fabs(multiViewCache_.canvasH - ch) < 0.5f &&
                       multiViewCache_.gridSources.size() == maxCells &&
                       multiViewCells_.size() == (2u + maxCells);
    if (gridMatches) {
        for (size_t i = 0; i < maxCells; ++i) {
            if (multiViewCache_.gridSources[i] != inputs[i].weakSource) {
                gridMatches = false;
                break;
            }
        }
    }

    if (gridMatches) {
        auto updateTopSource = [&](OBSSceneItem &cachedItem, OBSWeakSource &cachedWeak,
                                   obs_source_t *newSrc, float x, float y, float w, float h) {
            OBSSourceAutoRelease oldSrc = OBSGetStrongRef(cachedWeak);
            if (oldSrc.Get() == newSrc && (cachedItem != nullptr || newSrc == nullptr)) {
                return;
            }
            if (cachedItem) {
                obs_sceneitem_remove(cachedItem);
                cachedItem = nullptr;
            }
            cachedWeak = newSrc ? OBSGetWeakRef(newSrc) : OBSWeakSource();
            if (newSrc) {
                obs_sceneitem_t *added = placeItem(multiViewScene_, newSrc,
                                                   x + border + 2.0f, y + border + 2.0f,
                                                   w - (border + 2.0f) * 2.0f, h - (border + 2.0f) * 2.0f, false);
                cachedItem = added;
            }
        };

        updateTopSource(multiViewCache_.pvwSourceItem, multiViewCache_.pvwWeak,
                        pvwSrc.Get(), pad, pad, topW, topH - pad * 1.5f);
        updateTopSource(multiViewCache_.pgmSourceItem, multiViewCache_.pgmWeak,
                        progSrc.Get(), pad * 2.0f + topW, pad, topW, topH - pad * 1.5f);

        multiViewCells_[0].label = pvwTitle;
        multiViewCells_[1].label = pgmTitle;

        for (size_t i = 0; i < maxCells; ++i) {
            OBSSourceAutoRelease inSrc = OBSGetStrongRef(inputs[i].weakSource);
            int tally = 0;
            if (inSrc && progSrc && inSrc.Get() == progSrc.Get()) {
                tally = 2;
            } else if (inSrc && pvwSrc && inSrc.Get() == pvwSrc.Get()) {
                tally = 1;
            }
            auto &borders = multiViewCache_.gridBorderItems[i];
            for (int b = 0; b < 3; ++b) {
                if (borders[static_cast<size_t>(b)]) {
                    obs_sceneitem_set_visible(borders[static_cast<size_t>(b)], b == tally);
                }
            }
            multiViewCells_[2u + i].label = QStringLiteral("%1: %2").arg(inputs[i].index).arg(inputs[i].name);
            multiViewCells_[2u + i].tallyState = tally;
        }

        ++multiViewVersion_;
        rebuildingMultiView_ = false;
        return;
    }

    // Reconstrução completa quando resolução ou lista de cenas do grid mudou
    clearMultiViewSceneItems();

    if (mvBgColor_) {
        placeItem(multiViewScene_, mvBgColor_.Get(), 0.0f, 0.0f, cw, ch, true);
    }

    auto addTopCell = [&](float x, float y, float w, float h, obs_source_t *src,
                          const QString &label, int tallyState,
                          OBSSceneItem &outSrcItem, OBSWeakSource &outWeak) {
        obs_source_t *borderSrc = (tallyState == 1) ? mvGreenColor_.Get()
                                : (tallyState == 2) ? mvRedColor_.Get()
                                                    : mvGrayColor_.Get();
        if (borderSrc) {
            placeItem(multiViewScene_, borderSrc, x, y, w, h, true);
        }
        if (mvBgColor_) {
            placeItem(multiViewScene_, mvBgColor_.Get(),
                      x + border, y + border, w - border * 2.0f, h - border * 2.0f, true);
        }
        outWeak = src ? OBSGetWeakRef(src) : OBSWeakSource();
        outSrcItem = nullptr;
        if (src) {
            outSrcItem = placeItem(multiViewScene_, src,
                                   x + border + 2.0f, y + border + 2.0f,
                                   w - (border + 2.0f) * 2.0f, h - (border + 2.0f) * 2.0f, false);
        }
        MultiViewOverlayCell cell;
        cell.normX = x / cw;
        cell.normY = y / ch;
        cell.normW = w / cw;
        cell.normH = h / ch;
        cell.label = label;
        cell.tallyState = tallyState;
        multiViewCells_.push_back(std::move(cell));
    };

    addTopCell(pad, pad, topW, topH - pad * 1.5f, pvwSrc.Get(), pvwTitle, 1,
               multiViewCache_.pvwSourceItem, multiViewCache_.pvwWeak);
    addTopCell(pad * 2.0f + topW, pad, topW, topH - pad * 1.5f, progSrc.Get(), pgmTitle, 2,
               multiViewCache_.pgmSourceItem, multiViewCache_.pgmWeak);

    const float botTop = topH + pad * 0.5f;
    const float cellW = (cw - pad * 5.0f) / 4.0f;
    const float cellH = (ch - botTop - pad * 2.0f) / 2.0f;

    multiViewCache_.gridSources.reserve(maxCells);
    for (size_t i = 0; i < maxCells; ++i) {
        const int col = static_cast<int>(i % 4);
        const int row = static_cast<int>(i / 4);
        const float x = pad + static_cast<float>(col) * (cellW + pad);
        const float y = botTop + static_cast<float>(row) * (cellH + pad);

        OBSSourceAutoRelease inSrc = OBSGetStrongRef(inputs[i].weakSource);
        int tally = 0;
        if (inSrc && progSrc && inSrc.Get() == progSrc.Get()) {
            tally = 2;
        } else if (inSrc && pvwSrc && inSrc.Get() == pvwSrc.Get()) {
            tally = 1;
        }

        // Pré-cria as 3 bordas (cinza/verde/vermelho) e alterna visibilidade in-place nos cortes ao vivo
        obs_source_t *borderSrcs[3] = {mvGrayColor_.Get(), mvGreenColor_.Get(), mvRedColor_.Get()};
        for (int b = 0; b < 3; ++b) {
            obs_sceneitem_t *bItem = borderSrcs[b] ? placeItem(multiViewScene_, borderSrcs[b], x, y, cellW, cellH, true) : nullptr;
            if (bItem) {
                obs_sceneitem_set_visible(bItem, b == tally);
            }
            multiViewCache_.gridBorderItems[i][static_cast<size_t>(b)] = bItem;
        }
        if (mvBgColor_) {
            placeItem(multiViewScene_, mvBgColor_.Get(),
                      x + border, y + border, cellW - border * 2.0f, cellH - border * 2.0f, true);
        }
        if (inSrc) {
            placeItem(multiViewScene_, inSrc.Get(),
                      x + border + 2.0f, y + border + 2.0f,
                      cellW - (border + 2.0f) * 2.0f, cellH - (border + 2.0f) * 2.0f, false);
        }

        multiViewCache_.gridSources.push_back(inputs[i].weakSource);

        MultiViewOverlayCell cell;
        cell.normX = x / cw;
        cell.normY = y / ch;
        cell.normW = cellW / cw;
        cell.normH = cellH / ch;
        cell.label = QStringLiteral("%1: %2").arg(inputs[i].index).arg(inputs[i].name);
        cell.tallyState = tally;
        multiViewCells_.push_back(std::move(cell));
    }

    multiViewCache_.canvasW = cw;
    multiViewCache_.canvasH = ch;
    multiViewCache_.valid = true;
    ++multiViewVersion_;
    rebuildingMultiView_ = false;
}

void VideoOutputManager::releaseMultiViewScene()
{
    clearMultiViewSceneItems();
    if (multiViewScene_) {
        obs_scene_release(multiViewScene_);
        multiViewScene_ = nullptr;
    }
    mvBgColor_ = nullptr;
    mvGrayColor_ = nullptr;
    mvGreenColor_ = nullptr;
    mvRedColor_ = nullptr;
}

obs_source_t *VideoOutputManager::findSourceByName(const QString &name) const
{
    if (name.trimmed().isEmpty()) {
        return nullptr;
    }
    const QByteArray utf8 = name.toUtf8();
    return obs_get_source_by_name(utf8.constData());
}

void VideoOutputManager::savePreferences() const
{
    OBSDataAutoRelease root = obs_data_create();
    writeSaveData(root);
    const char *json = obs_data_get_json(root);
    if (json) {
        QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
        settings.setValue(QString::fromLatin1(kSettingsKey), QString::fromUtf8(json));
    }
}

void VideoOutputManager::loadPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString json = settings.value(QString::fromLatin1(kSettingsKey)).toString();
    if (json.trimmed().isEmpty()) {
        return;
    }
    const QByteArray utf8 = json.toUtf8();
    QString parseErr;
    OBSDataAutoRelease root = obs_inputswitcher::parseObsJsonBounded(
        utf8, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
    if (root) {
        applySavedData(root);
    } else if (!parseErr.isEmpty()) {
        blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid saved video output preferences JSON: %s",
             parseErr.toUtf8().constData());
    }
}

void VideoOutputManager::writeSaveData(obs_data_t *rootObj) const
{
    if (!rootObj) {
        return;
    }
    obs_data_set_int(rootObj, "schemaVersion", 2);
    obs_data_set_int(rootObj, "configurableCount", configurableSlotCount_);

    OBSDataArrayAutoRelease arr = obs_data_array_create();
    for (int i = 0; i < configurableSlotCount_; ++i) {
        const auto &cfg = slotConfigs_[static_cast<size_t>(i)];
        OBSDataAutoRelease item = obs_data_create();
        writeSlotConfigToObsData(item, i, cfg);
        obs_data_array_push_back(arr, item);
    }
    obs_data_set_array(rootObj, "slots", arr);

    OBSDataAutoRelease vcItem = obs_data_create();
    writeSlotConfigToObsData(vcItem, kVirtualCamSlotIndex, slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)]);
    obs_data_set_obj(rootObj, "virtualCam", vcItem);
}

void VideoOutputManager::applySavedData(obs_data_t *rootObj)
{
    if (!rootObj) {
        return;
    }

    const int schemaVersion = obs_data_has_user_value(rootObj, "schemaVersion")
        ? obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(rootObj, "schemaVersion"), 1, 100)
        : 1;

    int nextCount = kDefaultConfigurableSlotCount;
    if (schemaVersion >= 2 && obs_data_has_user_value(rootObj, "configurableCount")) {
        nextCount = obs_inputswitcher::safeClampInt64ToInt(
            obs_data_get_int(rootObj, "configurableCount"), 1, kMaxConfigurableSlots);
    }

    // Preserve current active flags for slots that survive reload, reset config baseline
    for (int i = 0; i < kMaxConfigurableSlots; ++i) {
        const bool wasActive = slotConfigs_[static_cast<size_t>(i)].active;
        slotConfigs_[static_cast<size_t>(i)] = VideoOutputSlotConfig{};
        slotConfigs_[static_cast<size_t>(i)].index = i;
        slotConfigs_[static_cast<size_t>(i)].label = defaultLabelForSlot(i);
        slotConfigs_[static_cast<size_t>(i)].targetKind = VideoOutputTargetKind::Windowed;
        slotConfigs_[static_cast<size_t>(i)].active = (i < nextCount) ? wasActive : false;
        if (i >= nextCount && wasActive) {
            stopSlotInternal(i, false);
        }
    }
    {
        const bool vcActive = slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].active;
        slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)] = VideoOutputSlotConfig{};
        slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].index = kVirtualCamSlotIndex;
        slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].label = defaultLabelForSlot(kVirtualCamSlotIndex);
        slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].targetKind = VideoOutputTargetKind::VirtualCamera;
        slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].obsOutputId = QStringLiteral("virtualcam_output");
        slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)].active = vcActive;
    }

    configurableSlotCount_ = nextCount;

    OBSDataArrayAutoRelease arr = obs_data_get_array(rootObj, "slots");
    if (arr) {
        const size_t count = obs_inputswitcher::safeClampCount(obs_data_array_count(arr), 32u);
        for (size_t i = 0; i < count; ++i) {
            OBSDataAutoRelease item = obs_data_array_item(arr, i);
            if (!item) {
                continue;
            }
            int idx = obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(item, "index"), -1, kSlotCount);
            if (schemaVersion < 2 && idx == 4) {
                idx = kVirtualCamSlotIndex;
            }
            if (idx != kVirtualCamSlotIndex && (idx < 0 || idx >= configurableSlotCount_)) {
                continue;
            }
            readSlotConfigFromObsData(item, idx, slotConfigs_[static_cast<size_t>(idx)]);
        }
    }

    OBSDataAutoRelease vcItem = obs_data_get_obj(rootObj, "virtualCam");
    if (vcItem) {
        readSlotConfigFromObsData(vcItem, kVirtualCamSlotIndex, slotConfigs_[static_cast<size_t>(kVirtualCamSlotIndex)]);
    }

    normalizeInitialSlots();
    emit slotsUpdated();
    emit activeCountChanged(activeOutputCount());
}

void VideoOutputManager::scheduleAutoStart()
{
    if (!autoStartPending_) {
        return;
    }
    autoStartPending_ = false;
    QPointer<VideoOutputManager> guard(this);
    QTimer::singleShot(450, this, [guard]() {
        if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        for (int i = 0; i < kSlotCount; ++i) {
            if (!guard->isValidSlotIndex(i)) {
                continue;
            }
            if (guard->slotConfigs_[static_cast<size_t>(i)].autoStart &&
                !guard->slotConfigs_[static_cast<size_t>(i)].active) {
                guard->startSlotInternal(i);
            }
        }
    });
}

void VideoOutputManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("VideoOutputManager::onFrontendEvent", [&]() {
        auto *self = static_cast<VideoOutputManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED:
        case OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED:
        case OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED:
        case OBS_FRONTEND_EVENT_TRANSITION_CHANGED:
        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
            self->scheduleRefreshActiveViews();
            break;

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP: {
            auto doCleanup = [](VideoOutputManager *mgr) {
                if (!mgr || mgr->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                mgr->stopVerticalSlotsSynchronously();
                for (int i = 0; i < kSlotCount; ++i) {
                    auto &rt = mgr->runtimes_[static_cast<size_t>(i)];
                    if (rt.view) {
                        for (uint32_t ch = 0; ch < 8; ++ch) {
                            obs_view_set_source(rt.view, ch, nullptr);
                        }
                    }
                    if (rt.outputView) {
                        for (uint32_t ch = 0; ch < 8; ++ch) {
                            obs_view_set_source(rt.outputView, ch, nullptr);
                        }
                    }
                    mgr->clearShowingRefs(rt);
                }
                for (const auto &td : mgr->pendingTeardowns_) {
                    if (td && td->outputView) {
                        for (uint32_t ch = 0; ch < 8; ++ch) {
                            obs_view_set_source(td->outputView, ch, nullptr);
                        }
                    }
                }
                mgr->clearMultiViewSceneItems();
            };
            if (QThread::currentThread() == self->thread()) {
                doCleanup(self);
            } else {
                QPointer<VideoOutputManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard, doCleanup]() { doCleanup(guard.data()); },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED: {
            QPointer<VideoOutputManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire) ||
                        !obs_frontend_virtualcam_active()) {
                        return;
                    }
                    for (int i = 0; i < kSlotCount; ++i) {
                        if (!guard->isValidSlotIndex(i)) {
                            continue;
                        }
                        auto &cfg = guard->slotConfigs_[static_cast<size_t>(i)];
                        auto &rt = guard->runtimes_[static_cast<size_t>(i)];
                        if (cfg.active && !rt.starting &&
                            cfg.targetKind == VideoOutputTargetKind::VirtualCamera &&
                            cfg.obsOutputId == QLatin1String("virtualcam_output")) {
                            blog(LOG_INFO, "[InputSwitcher] Yielding video output slot %d because OBS Virtual Camera started",
                                 i + 1);
                            cfg.lastError = i18n::tr("VideoOutputs.Err.ObsVirtualCamStartedPaused");
                            guard->stopSlotInternal(i, true);
                        }
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_EXIT: {
            if (QThread::currentThread() == self->thread()) {
                self->shutdown();
            } else {
                QPointer<VideoOutputManager> guard(self);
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

void VideoOutputManager::onSaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("VideoOutputManager::onSaveCallback", [&]() {
        auto *self = static_cast<VideoOutputManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire) || !saveData) {
            return;
        }

        if (saving) {
            OBSDataAutoRelease root = obs_data_create();
            self->writeSaveData(root);
            obs_data_set_obj(saveData, kSaveRootKey, root);
            self->savePreferences();
        } else {
            OBSDataAutoRelease root = obs_data_get_obj(saveData, kSaveRootKey);
            if (!root) {
                return;
            }
            if (QThread::currentThread() == self->thread()) {
                self->applySavedData(root);
                emit self->slotsUpdated();
            } else {
                const char *rawJson = obs_data_get_json(root.Get());
                const QByteArray jsonCopy = rawJson ? QByteArray(rawJson) : QByteArray();
                QPointer<VideoOutputManager> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard, jsonCopy]() {
                        if (!guard || guard->shutDown_.load(std::memory_order_acquire) || jsonCopy.isEmpty()) {
                            return;
                        }
                        QString parseErr;
                        OBSDataAutoRelease parsed = obs_inputswitcher::parseObsJsonBounded(
                            jsonCopy, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
                        if (parsed) {
                            guard->applySavedData(parsed.Get());
                            emit guard->slotsUpdated();
                        } else if (!parseErr.isEmpty()) {
                            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid collection video output JSON: %s",
                                 parseErr.toUtf8().constData());
                        }
                    },
                    Qt::QueuedConnection);
            }
        }
    });
}

void VideoOutputManager::onObsOutputStopped(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("VideoOutputManager::onObsOutputStopped", [&]() {
        auto *self = static_cast<VideoOutputManager *>(privateData);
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
            : (code != OBS_OUTPUT_SUCCESS ? i18n::trFmt("VideoOutputs.Err.OutputStoppedCode", code) : QString());

        QPointer<VideoOutputManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, stoppedOutput, code, errMsg]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                for (int i = 0; i < kSlotCount; ++i) {
                    auto &cfg = guard->slotConfigs_[static_cast<size_t>(i)];
                    auto &rt = guard->runtimes_[static_cast<size_t>(i)];
                    if (rt.output == stoppedOutput && !rt.starting) {
                        if (cfg.active &&
                            cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi &&
                            cfg.obsOutputId == QLatin1String(kSrtOutputId) &&
                            code != OBS_OUTPUT_SUCCESS) {
                            const SrtOutputSettings srt =
                                VideoOutputManager::parseSrtSettings(cfg.obsOutputSettingsJson, i);
                            if (srt.mode == QLatin1String("listener") ||
                                srt.mode == QLatin1String("rendezvous")) {
                                const uint64_t elapsedMs = (rt.srtStartNs > 0)
                                    ? ((os_gettime_ns() - rt.srtStartNs) / 1000000ULL)
                                    : 0ULL;
                                if (elapsedMs < 800ULL) {
                                    ++rt.srtRapidFailCount;
                                } else {
                                    rt.srtRapidFailCount = 0;
                                }
                                if (rt.srtRapidFailCount < 3) {
                                    guard->releaseObsOutputRuntime(rt, true, false);
                                    const uint64_t gen = rt.srtRelistenGen;
                                    QTimer::singleShot(150, guard.data(), [guard, i, gen]() {
                                        if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                                            return;
                                        }
                                        if (i < 0 || i >= kSlotCount) {
                                            return;
                                        }
                                        if (!guard->slotConfigs_[static_cast<size_t>(i)].active ||
                                            guard->runtimes_[static_cast<size_t>(i)].srtRelistenGen != gen) {
                                            return;
                                        }
                                        if (!guard->startSrtOutputSlot(i, true)) {
                                            guard->stopSlotInternal(i, true, true, false);
                                        }
                                    });
                                    break;
                                }
                            }
                        }
                        cfg.lastError = errMsg;
                        guard->stopSlotInternal(i, true, true, false);
                        break;
                    }
                }
            },
            Qt::QueuedConnection);
    });
}
