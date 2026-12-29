#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QRectF>
#include <QString>
#include <QStringList>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include <obs.hpp>
#include <obs-frontend-api.h>

class AudioBusManager;
class DskEngine;
class InputManager;
class MultistreamManager;
class QTimer;

enum class VerticalSourceMode : int {
    FollowProgram = 0,
    FixedInput = 1,
};

enum class VerticalFramingMode : int {
    CropFill = 0,
    FitBlur = 1,
    FitSolid = 2,
};

enum class VerticalDskMode : int {
    Disabled = 0,
    MirrorHorizontal = 1,
    LinkedVerticalInput = 2,
};

enum class VerticalSafeZonePreset : int {
    Off = 0,
    InstagramReels = 1,
    TikTok = 2,
    YouTubeShorts = 3,
    GridCenter = 4,
};

enum class VerticalEditTargetKind : int {
    None = 0,
    Main = 1,
    Dsk1 = 2,
    Dsk2 = 3,
    Dsk3 = 4,
    Dsk4 = 5,
    Overlay = 6,
};

enum class VerticalRecordFormat : int {
    HybridMp4 = 0,
    Mkv = 1,
    Mp4 = 2,
};

enum class VerticalRecordEncoderMode : int {
    Dedicated = 0,
    SharedVerticalStreamPool = 1,
};

struct VerticalEncoderOption {
    QString id;
    QString displayName;
    bool isHardware = false;
};

struct VerticalRecordConfig {
    VerticalRecordFormat format = VerticalRecordFormat::HybridMp4;
    QString outputDirectory;
    QString filenamePrefix = QStringLiteral("Vertical_");
    bool syncWithMainRecording = false;
    VerticalRecordEncoderMode encoderMode = VerticalRecordEncoderMode::Dedicated;
    QString videoEncoderId = QStringLiteral("auto");
    int videoBitrateKbps = 8000;
    int keyintSec = 2;
    int scaleWidth = 0;
    int scaleHeight = 0;
    int audioBus = 0; // 0=M, 1=A, 2=B, 3=C, 4=D, 5=E
    int audioBitrateKbps = 192;
    QString videoEncoderSettingsJson;
    uint8_t dskMask = 0x0Fu;     // Bits 0..3 -> Vertical DSK 1..4 included in recording
    bool includeOverlay = true;  // Independent Overlay 9:16 included in recording
};

struct VerticalRecordStats {
    bool active = false;
    bool stopping = false;
    bool paused = false;
    qint64 elapsedSec = 0;
    uint64_t totalBytes = 0;
    QString filePath;
    QString lastRecordedFilePath;
    QString lastError;
};

struct VerticalOverlayTransform {
    bool custom = false;
    float posX = 0.5f;   // normalized canvas center [-1.0 .. 2.0]
    float posY = 0.5f;   // normalized canvas center [-1.0 .. 2.0]
    float scale = 1.0f;  // relative to base fit/fill scale [0.10 .. 4.0]
    float cropLeft = 0.0f;   // [0.0 .. 0.45]
    float cropRight = 0.0f;  // [0.0 .. 0.45]
    float cropTop = 0.0f;    // [0.0 .. 0.45]
    float cropBottom = 0.0f; // [0.0 .. 0.45]

    bool operator==(const VerticalOverlayTransform &other) const
    {
        return custom == other.custom &&
               posX == other.posX &&
               posY == other.posY &&
               scale == other.scale &&
               cropLeft == other.cropLeft &&
               cropRight == other.cropRight &&
               cropTop == other.cropTop &&
               cropBottom == other.cropBottom;
    }
};

struct VerticalItemGeometry {
    VerticalEditTargetKind kind = VerticalEditTargetKind::None;
    QRectF canvasRect;
    float baseScale = 1.0f;
    float srcWidth = 1920.0f;
    float srcHeight = 1080.0f;
    float scale = 1.0f;
    float cropLeft = 0.0f;
    float cropRight = 0.0f;
    float cropTop = 0.0f;
    float cropBottom = 0.0f;
    bool active = false;
};

struct VerticalFramingConfig {
    VerticalFramingMode mode = VerticalFramingMode::CropFill;
    float panX = 0.0f;  // -100.0 .. +100.0
    float panY = 0.0f;  // -100.0 .. +100.0
    float zoom = 1.0f;  // 0.25 .. 3.0
    QString bgColorHex = QStringLiteral("#000000");
    bool freePosition = false;
    float posX = 0.5f;   // normalized canvas center [-1.0 .. 2.0]
    float posY = 0.5f;   // normalized canvas center [-1.0 .. 2.0]
    float cropLeft = 0.0f;
    float cropRight = 0.0f;
    float cropTop = 0.0f;
    float cropBottom = 0.0f;

    bool operator==(const VerticalFramingConfig &other) const
    {
        return mode == other.mode &&
               panX == other.panX &&
               panY == other.panY &&
               zoom == other.zoom &&
               bgColorHex == other.bgColorHex &&
               freePosition == other.freePosition &&
               posX == other.posX &&
               posY == other.posY &&
               cropLeft == other.cropLeft &&
               cropRight == other.cropRight &&
               cropTop == other.cropTop &&
               cropBottom == other.cropBottom;
    }
};

struct VerticalInputOverride {
    bool enabled = false;
    VerticalFramingConfig framing;
    QString alternateSceneName;
};

struct VerticalDskSlotConfig {
    VerticalDskMode mode = VerticalDskMode::Disabled;
    QString linkedSceneName;
    VerticalOverlayTransform transform;
};

struct VerticalProgramConfig {
    int width = 1080;
    int height = 1920;
    VerticalSourceMode sourceMode = VerticalSourceMode::FollowProgram;
    QString fixedInputName;
    VerticalFramingConfig globalFraming;
    QHash<QString, VerticalInputOverride> inputOverrides;
    std::array<VerticalDskSlotConfig, 4> dskSlots{};
    QString independentOverlaySceneName;
    bool independentOverlayActive = false;
    VerticalOverlayTransform independentOverlayTransform;
    VerticalSafeZonePreset safeZone = VerticalSafeZonePreset::Off;
    VerticalRecordConfig recordConfig;
};

class VerticalProgramManager : public QObject {
    Q_OBJECT

public:
    struct PreviewRenderState;

    static constexpr int kDskCount = 4;
    static constexpr int kDefaultWidth = 1080;
    static constexpr int kDefaultHeight = 1920;
    static constexpr int kMinWidth = 360;
    static constexpr int kMaxWidth = 2160;
    static constexpr int kMinHeight = 640;
    static constexpr int kMaxHeight = 3840;
    static constexpr int kPreviewWidth = 360;
    static constexpr int kPreviewHeight = 640;
    static constexpr uint8_t kAllDskMask = 0x0Fu;
    static constexpr uint8_t kOverlayMaskBit = 0x10u;
    static constexpr uint8_t kAllLayersMask = 0x1Fu;

    static constexpr uint8_t composeLayerMask(uint8_t dskMask, bool includeOverlay) noexcept
    {
        return static_cast<uint8_t>((dskMask & kAllDskMask) | (includeOverlay ? kOverlayMaskBit : 0u));
    }

    static void registerEarlySaveCallback();
    static void unregisterEarlySaveCallback();
    static void shutdownRenderHub();
    static std::vector<VerticalEncoderOption> availableRecordVideoEncoders(VerticalRecordFormat format);

    explicit VerticalProgramManager(QObject *parent = nullptr);
    ~VerticalProgramManager() override;

    void setDskEngine(DskEngine *dskEngine);
    void setInputManager(InputManager *inputManager);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void setMultistreamManager(MultistreamManager *multistreamManager);

    void initialize();
    void shutdown();

    void setPreviewVisible(bool visible);
    bool isPreviewVisible() const { return previewVisible_; }
    bool isEngineRunning() const { return canvas_ != nullptr; }
    bool acquireVideoConsumer();
    void releaseVideoConsumer();
    bool hasActiveOutputs() const;
    video_t *verticalVideo() const;
    obs_canvas_t *verticalCanvas() const { return canvas_; }
    obs_source_t *verticalLayerSource(int channel) const;
    obs_canvas_t *createFilteredCanvas(const char *name, uint8_t layerMask) const;
    void applyLayerMaskToCanvas(obs_canvas_t *targetCanvas, uint8_t layerMask) const;
    static void destroyFilteredCanvas(obs_canvas_t *&targetCanvas);

    VerticalRecordConfig recordConfig() const { return config_.recordConfig; }
    void setRecordConfig(const VerticalRecordConfig &cfg);
    QString resolvedRecordDirectory() const;
    bool isRecordingActive() const { return recordingActive_; }
    bool isRecordingStopping() const { return recordingStopping_; }
    VerticalRecordStats recordStats() const { return recStats_; }
    bool hasProVerticalCapabilities() const;
    bool startRecording();
    void stopRecording(bool synchronous = false);
    void toggleRecording();

    VerticalProgramConfig config() const { return config_; }
    void setResolution(int width, int height);
    void setSourceMode(VerticalSourceMode mode);
    void setFixedInputName(const QString &sceneName);
    void setGlobalFraming(const VerticalFramingConfig &framing);
    void setSafeZone(VerticalSafeZonePreset preset);

    QString activeProgramSceneName() const;
    bool hasInputOverride(const QString &sceneName) const;
    VerticalInputOverride inputOverride(const QString &sceneName) const;
    void setInputOverride(const QString &sceneName, const VerticalInputOverride &ov);
    void removeInputOverride(const QString &sceneName);

    VerticalFramingConfig effectiveFramingForActiveSource(bool *usingOverrideOut = nullptr) const;
    void setActiveFramingQuick(const VerticalFramingConfig &framing, bool applyToCurrentInputOverride);

    QList<VerticalItemGeometry> interactiveItemGeometries() const;
    VerticalItemGeometry itemGeometry(VerticalEditTargetKind kind) const;
    void setMainDirectTransform(float posX,
                                float posY,
                                float zoom,
                                float cropL,
                                float cropR,
                                float cropT,
                                float cropB,
                                bool applyToCurrentInputOverride,
                                bool persist = true);
    void resetMainTransform(bool applyToCurrentInputOverride);
    void setDskTransform(int slot, const VerticalOverlayTransform &tr, bool persist = true);
    void resetDskTransform(int slot);
    void setIndependentOverlayTransform(const VerticalOverlayTransform &tr, bool persist = true);
    void resetIndependentOverlayTransform();
    void flushPreferences();

    VerticalDskSlotConfig dskSlotConfig(int slot) const;
    void setDskSlotConfig(int slot, const VerticalDskSlotConfig &cfg);
    bool isVerticalDskActive(int slot) const;

    void setIndependentOverlayScene(const QString &sceneName);
    void setIndependentOverlayActive(bool active);
    void toggleIndependentOverlay();

    QStringList availableSceneNames() const;
    bool takeLatestPreviewFrame(QImage &out);
    void notifyPreviewFrameReady();

signals:
    void configChanged();
    void activeSourceChanged(const QString &sceneName);
    void dskStateChanged();
    void previewFrameAvailable();
    void engineStateChanged(bool running);
    void recordingStateChanged(bool active);
    void recordingStatsUpdated();
    void activeOutputsChanged();

private slots:
    void onHorizontalDskSlotChanged(int slot);
    void onHorizontalDskSlotsChanged();
    void pollRecordStats();

private:
    struct PendingRecTeardown;

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onSaveCallback(obs_data_t *saveData, bool saving, void *privateData);
    static void onSourceRenamed(void *privateData, calldata_t *cd);
    static void onRecOutputStopped(void *privateData, calldata_t *cd);
    static void onPendingRecTeardownStopped(void *privateData, calldata_t *cd);

    void finalizePendingRecTeardown(const std::shared_ptr<PendingRecTeardown> &td);
    void flushAllPendingRecTeardowns();
    void releaseRecHandles(bool outputAlreadyStopped, bool synchronous);
    void setRecordingPaused(bool paused);
    void handleMainRecordingEvent(enum obs_frontend_event event);

    bool shouldEngineRun() const;
    bool ensureEngineStarted();
    void stopEngine();
    void clearCanvasSourceRefs(bool recreateItemsAfter);
    void rebuildStageItems();
    void resolveSourceDims(obs_source_t *src, float &srcW, float &srcH) const;
    void applyFramingTransform(obs_source_t *mainSource);
    void applyOverlayItemTransform(obs_sceneitem_t *item,
                                   obs_source_t *src,
                                   bool fillOuter,
                                   const VerticalOverlayTransform &tr);
    void enforceStageZOrder();
    void removeStageOverlayItem(obs_sceneitem_t *&item, OBSWeakSource &currentWeak);
    void updateSolidBgColor(const QString &colorHex);
    void syncAllVerticalDsks();
    void syncVerticalDskSlot(int slot, bool instant = false);
    void syncIndependentOverlay(bool instant = false);
    void handleSourceRenamed(const QString &oldName, const QString &newName);

    void savePreferences() const;
    void loadPreferences();
    void applySavedData(obs_data_t *root);
    void writeSaveData(obs_data_t *root) const;
    obs_source_t *findSceneOrSourceByName(const QString &name) const;
    obs_source_t *resolveVerticalSourceByName(const QString &name, bool *needsDelayedCheckOut = nullptr) const;
    void scheduleDelayedPortraitRecheck();

    VerticalProgramConfig config_;

    QPointer<DskEngine> dskEngine_;
    QPointer<InputManager> inputManager_;
    QPointer<AudioBusManager> audioBusManager_;
    QPointer<MultistreamManager> multistreamManager_;

    bool previewVisible_ = false;
    int externalConsumerCount_ = 0;
    bool initialized_ = false;
    bool inSceneCollectionCleanup_ = false;
    bool loadedFromObsDataThisCollection_ = false;
    std::atomic<bool> shutDown_{false};

    bool recordingActive_ = false;
    bool recordingStopping_ = false;
    bool recStarting_ = false;
    bool recUsesSharedVerticalPool_ = false;
    obs_canvas_t *recCleanCanvas_ = nullptr;
    obs_output_t *recOutput_ = nullptr;
    obs_encoder_t *recVideoEncoder_ = nullptr;
    obs_encoder_t *recAudioEncoder_ = nullptr;
    OBSSignal recStopSignal_;
    QElapsedTimer recElapsed_;
    qint64 recAccumulatedMs_ = 0;
    bool recPausedState_ = false;
    QTimer *recStatsTimer_ = nullptr;
    VerticalRecordStats recStats_;
    std::vector<std::shared_ptr<PendingRecTeardown>> pendingRecTeardowns_;

    obs_canvas_t *canvas_ = nullptr;
    obs_scene_t *stageScene_ = nullptr;
    std::array<obs_scene_t *, kDskCount> dskLayerScenes_{};
    obs_scene_t *overlayLayerScene_ = nullptr;
    obs_scene_t *blurProxyScene_ = nullptr;
    obs_source_t *blurScaleFilter_ = nullptr;
    obs_source_t *solidBgSource_ = nullptr;
    obs_source_t *blurTintSource_ = nullptr;

    obs_sceneitem_t *solidBgItem_ = nullptr;
    obs_sceneitem_t *blurBgItem_ = nullptr;
    obs_sceneitem_t *blurTintItem_ = nullptr;
    obs_sceneitem_t *mainItem_ = nullptr;
    obs_sceneitem_t *blurProxyItem_ = nullptr;

    OBSWeakSource currentMainWeak_;
    OBSWeakSource currentBlurWeak_;
    QString currentActiveSceneName_;
    QString lastSolidBgColorHex_;

    std::array<obs_sceneitem_t *, kDskCount> vDskItems_{};
    std::array<OBSWeakSource, kDskCount> vDskCurrentWeak_{};
    std::array<bool, kDskCount> vDskActive_{};

    obs_sceneitem_t *vOverlayItem_ = nullptr;
    OBSWeakSource vOverlayCurrentWeak_;

    std::shared_ptr<PreviewRenderState> renderState_;
    OBSSignal renameSignal_;
    bool callbackRegistered_ = false;
    bool saveCallbackRegistered_ = false;
    bool delayedPortraitRecheckScheduled_ = false;
    mutable QHash<QString, QString> loggedBypassMap_;
};
