#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QString>

#include <obs.hpp>
#include <obs-frontend-api.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

class AudioBusManager;
class QTimer;
class VerticalProgramManager;

enum class MultistreamVideoOrientation : int {
    Horizontal = 0,
    Vertical = 1,
};

enum class MultistreamEncoderMode : int {
    SharedMainStream = 0,
    SharedMultistreamPool = 1,
    Independent = 2,
};

struct MultistreamPreset {
    QString id;
    QString displayName;
    QString defaultServerUrl;
};

struct MultistreamEncoderOption {
    QString id;
    QString displayName;
    bool isHardware = false;
};

struct MultistreamPoolConfig {
    QString videoEncoderId = QStringLiteral("auto");
    int videoBitrateKbps = 6000;
    int keyintSec = 2;
    int scaleWidth = 0;  // 0 = same as OBS video output
    int scaleHeight = 0; // 0 = same as OBS video output
    int audioBus = 0;    // 0=M, 1=A, 2=B, 3=C, 4=D, 5=E
    int audioBitrateKbps = 192;
    QString videoEncoderSettingsJson;
};

struct MultistreamTargetConfig {
    QString id;
    QString name;
    QString presetId = QStringLiteral("custom_rtmp");
    QString serverUrl;
    QString streamKey;
    bool syncWithMainStream = true;
    MultistreamVideoOrientation orientation = MultistreamVideoOrientation::Horizontal;
    MultistreamEncoderMode encoderMode = MultistreamEncoderMode::SharedMultistreamPool;
    QString videoEncoderId = QStringLiteral("auto");
    int videoBitrateKbps = 6000;
    int keyintSec = 2;
    int scaleWidth = 0;
    int scaleHeight = 0;
    int audioBus = 0; // 0=M, 1=A, 2=B, 3=C, 4=D, 5=E
    int audioBitrateKbps = 192;
    bool autoReconnect = true;
    int retrySec = 5;
    QString videoEncoderSettingsJson;
};

struct MultistreamTargetStats {
    bool active = false;
    bool reconnecting = false;
    qint64 elapsedSec = 0;
    int bitrateKbps = 0;
    int droppedFrames = 0;
    int totalFrames = 0;
    double dropPercent = 0.0;
    float congestion = 0.0f;
    QString lastError;
};

struct MainStreamInfo {
    QString serviceType;
    QString serviceName;
    QString presetId = QStringLiteral("custom_rtmp");
    QString serverUrl;
    QString streamKey;
    bool isCustomRtmp = true;
    bool configured = false;
    bool active = false;
    bool reconnecting = false;
    int bitrateKbps = 0;
    double dropPercent = 0.0;
    qint64 elapsedSec = 0;
};

class MultistreamManager : public QObject {
    Q_OBJECT

public:
    static constexpr int kMaxTargets = 8;
    static constexpr int kAudioBusCount = 6; // M, A, B, C, D, E

    explicit MultistreamManager(QObject *parent = nullptr);
    ~MultistreamManager() override;

    void setVerticalProgramManager(VerticalProgramManager *manager);
    void setAudioBusManager(AudioBusManager *manager);

    void initialize();
    void shutdown();

    static std::vector<MultistreamPreset> availablePresets();
    static std::vector<MultistreamEncoderOption> availableRtmpVideoEncoders();
    static bool isValidRtmpUrl(const QString &url);

    MultistreamPoolConfig poolConfig() const { return poolConfig_; }
    void setPoolConfig(const MultistreamPoolConfig &config);
    bool isPoolActive() const;

    MultistreamPoolConfig verticalPoolConfig() const { return verticalPoolConfig_; }
    void setVerticalPoolConfig(const MultistreamPoolConfig &config);
    bool isVerticalPoolActive() const;
    bool acquireVerticalPoolEncoders(obs_encoder_t **videoEncOut,
                                     obs_encoder_t **audioEncOut,
                                     QString *errOut = nullptr);
    void releaseVerticalPoolEncoders();
    int verticalTargetCount() const;
    int activeVerticalTargetCount() const;

    const std::vector<MultistreamTargetConfig> &targets() const { return targets_; }
    int targetCount() const { return static_cast<int>(targets_.size()); }
    int maxAllowedTargets() const;
    bool isTargetAllowedByLicense(int index) const;
    bool canAddTarget() const { return targetCount() < maxAllowedTargets(); }
    bool isValidTargetIndex(int index) const;
    MultistreamTargetConfig targetConfig(int index) const;
    MultistreamTargetStats targetStats(int index) const;
    QString targetDisplayLabel(int index) const;
    QString targetConfigSummary(int index) const;
    bool isTargetActive(int index) const;
    int activeTargetCount() const;
    bool isAnyTargetActive() const { return activeTargetCount() > 0; }

    MainStreamInfo mainStreamInfo() const;
    bool isMainStreamActive() const;
    bool isMainStreamConfigured() const;
    bool updateMainStreamConfig(const QString &presetId,
                                const QString &serverUrl,
                                const QString &streamKey,
                                QString *errOut = nullptr);
    int totalActiveStreamCount() const;
    int totalLiveBitrateKbps() const;

public slots:
    int addTarget(const MultistreamTargetConfig &config);
    bool updateTarget(int index, const MultistreamTargetConfig &config);
    bool removeTarget(int index);
    bool setTargetActive(int index, bool active);
    void toggleTargetActive(int index);
    void startAllTargets();
    void stopAllTargets();
    void setMainStreamActive(bool active);
    void startAllIncludingMain();
    void stopAllIncludingMain();

signals:
    void targetsChanged();
    void mainStreamChanged();
    void statsUpdated();
    void activeCountChanged(int count);

private:
    struct PendingStreamTeardown;

    struct TargetRuntime {
        obs_output_t *output = nullptr;
        obs_service_t *service = nullptr;
        obs_encoder_t *videoEncoder = nullptr;
        obs_encoder_t *audioEncoder = nullptr;
        OBSSignal stopSignal;
        QElapsedTimer elapsed;
        uint64_t lastBytes = 0;
        qint64 lastBytesMs = 0;
        MultistreamTargetStats stats;
        MultistreamVideoOrientation activeOrientation = MultistreamVideoOrientation::Horizontal;
        MultistreamEncoderMode activeEncoderMode = MultistreamEncoderMode::SharedMultistreamPool;
        bool usesHorizontalPool = false;
        bool usesVerticalPool = false;
        bool holdsVerticalConsumer = false;
        bool starting = false;
    };

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onObsOutputStopped(void *privateData, calldata_t *cd);
    static void onPendingTeardownStopped(void *privateData, calldata_t *cd);

    bool startTargetInternal(int index);
    void stopTargetInternal(int index,
                            bool emitSignals = true,
                            bool outputAlreadyStopped = false,
                            bool synchronousShutdown = false);
    void releaseTargetRuntime(TargetRuntime &rt,
                              bool outputAlreadyStopped,
                              bool synchronousShutdown);
    bool ensureSharedPoolEncoders(const QString &preferredEncoderId, QString *errOut);
    void maybeReleaseSharedPoolEncoders();
    bool ensureVerticalPoolEncoders(const QString &preferredEncoderId, QString *errOut);
    void maybeReleaseVerticalPoolEncoders();
    void stopVerticalTargetsSynchronously();
    void finalizePendingTeardown(const std::shared_ptr<PendingStreamTeardown> &td);
    void flushAllPendingTeardowns();
    void handleMainStreamStarted();
    void handleMainStreamStopping();
    void pollLiveStats();
    void syncStatsTimer();
    void onLicenseStateChanged();

    void sanitizeTargetConfig(MultistreamTargetConfig &cfg, int indexHint) const;
    void sanitizePoolConfig(MultistreamPoolConfig &cfg) const;
    void savePreferences() const;
    void loadPreferences();

    QPointer<VerticalProgramManager> verticalProgramManager_;
    QPointer<AudioBusManager> audioBusManager_;

    MultistreamPoolConfig poolConfig_;
    MultistreamPoolConfig verticalPoolConfig_;
    std::vector<MultistreamTargetConfig> targets_;
    std::vector<TargetRuntime> runtimes_;
    std::vector<std::shared_ptr<PendingStreamTeardown>> pendingTeardowns_;

    obs_encoder_t *poolVideoEncoder_ = nullptr;
    obs_encoder_t *poolAudioEncoder_ = nullptr;
    obs_encoder_t *verticalPoolVideoEncoder_ = nullptr;
    obs_encoder_t *verticalPoolAudioEncoder_ = nullptr;
    bool verticalPoolConsumerHeld_ = false;
    int verticalPoolExternalRefCount_ = 0;

    QElapsedTimer mainElapsed_;
    uint64_t mainLastBytes_ = 0;
    qint64 mainLastBytesMs_ = 0;
    int mainBitrateKbps_ = 0;
    double mainDropPercent_ = 0.0;
    qint64 mainElapsedSec_ = 0;
    bool mainReconnecting_ = false;
    bool startPendingSharedOnMainStart_ = false;

    QTimer *statsTimer_ = nullptr;
    bool initialized_ = false;
    std::atomic<bool> shutDown_{false};
};
