#pragma once

#include <QObject>
#include <QPointer>
#include <QSize>
#include <QString>
#include <QStringList>

#include <obs.hpp>
#include <obs-frontend-api.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

class AudioBusManager;
class DskEngine;
class InputManager;
class QScreen;
class VerticalProgramManager;
class VideoProjectionWindow;

enum class VideoOutputSourceKind : int {
    Program = 0,
    Preview = 1,
    MultiView = 2,
    Input = 3,
    VerticalProgram = 4,
};

enum class VideoOutputTargetKind : int {
    ScreenFullscreen = 0,
    Windowed = 1,
    VirtualCamera = 2,
    Hardware = 3,
    NetworkSrtNdi = 4,
};

struct SrtOutputSettings {
    QString mode = QStringLiteral("listener"); // "listener", "caller", "rendezvous"
    QString host = QStringLiteral("0.0.0.0");
    int port = 9000;
    int latencyMs = 120;
    QString passphrase;
    int pbkeylen = 16; // 16, 24, 32
    QString streamId;
    QString videoEncoderId = QStringLiteral("auto");
    int videoBitrateKbps = 6000;
    int keyintSec = 2;
    int audioBitrateKbps = 192;
    QString videoEncoderSettingsJson;
};

struct VideoEncoderOption {
    QString id;
    QString displayName;
    bool isHardware = false;
};

struct VideoOutputDeviceInfo {
    QString id;
    QString displayName;
    uint32_t flags = 0;
    bool hasVideo = false;
    bool hasAudio = false;
};

struct ScreenDisplayInfo {
    int index = 0;
    QString name;
    QString description;
    int width = 0;
    int height = 0;
};

struct VideoOutputSlotConfig {
    int index = 0;
    QString label;
    VideoOutputSourceKind sourceKind = VideoOutputSourceKind::Program;
    QString sourceName;
    uint8_t dskMask = 0x0F;        // Bits 0..3 -> DSK 1..4 enabled for Program and VerticalProgram
    bool includeVerticalOverlay = true; // Independent Overlay 9:16 enabled for VerticalProgram
    int audioBus = 0;              // 0=M, 1=A, 2=B, 3=C, 4=D
    VideoOutputTargetKind targetKind = VideoOutputTargetKind::Windowed;
    QString screenName;
    QString obsOutputId = QStringLiteral("virtualcam_output");
    QString obsOutputSettingsJson;
    bool autoStart = false;
    bool active = false;
    QString lastError;
};

struct MultiViewOverlayCell {
    float normX = 0.0f;
    float normY = 0.0f;
    float normW = 0.0f;
    float normH = 0.0f;
    QString label;
    int tallyState = 0; // 0=none, 1=preview(green), 2=program(red)
};

class VideoOutputManager : public QObject {
    Q_OBJECT

public:
    struct RenderSlotState;

    static constexpr int kDefaultConfigurableSlotCount = 4;
    static constexpr int kMaxConfigurableSlots = 16;
    static constexpr int kVirtualCamSlotIndex = kMaxConfigurableSlots; // 16
    static constexpr int kSlotCount = kMaxConfigurableSlots + 1;       // 17 (0..15 configuráveis + 16 Virtual Cam)
    static constexpr int kDskCount = 4;
    static constexpr int kAudioBusCount = 6; // M, A, B, C, D, E
    static constexpr const char *kSrtOutputId = "srt_output";

    static constexpr bool isVirtualCamSlot(int slotIndex) noexcept
    {
        return slotIndex == kVirtualCamSlotIndex;
    }

    static constexpr bool isObsOutputTarget(VideoOutputTargetKind kind) noexcept
    {
        return kind == VideoOutputTargetKind::VirtualCamera ||
               kind == VideoOutputTargetKind::Hardware ||
               kind == VideoOutputTargetKind::NetworkSrtNdi;
    }

    static bool isNetworkOutputId(const QString &obsOutputId);

    explicit VideoOutputManager(QObject *parent = nullptr);
    ~VideoOutputManager() override;

    void setDskEngine(DskEngine *dskEngine);
    void setInputManager(InputManager *inputManager);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void setVerticalProgramManager(VerticalProgramManager *verticalProgramManager);

    void initialize();
    void shutdown();
    static void shutdownRenderHub();

    int configurableSlotCount() const { return configurableSlotCount_; }
    int maxAllowedConfigurableSlots() const;
    bool isSlotAllowedByLicense(int slotIndex) const;
    bool isTargetKindAllowedByLicense(VideoOutputTargetKind kind) const;
    bool isValidSlotIndex(int slotIndex) const;
    int resolveSlotIndex(int requestedSlot) const;
    bool canAddConfigurableSlot() const { return configurableSlotCount_ < maxAllowedConfigurableSlots(); }
    bool canRemoveConfigurableSlot(int slotIndex) const;

    VideoOutputSlotConfig slotConfig(int slotIndex) const;
    std::vector<VideoOutputSlotConfig> allConfiguredSlots() const;
    QString slotDisplayLabel(int slotIndex) const;
    int activeOutputCount() const;
    bool isVirtualCamActive() const;

    std::vector<ScreenDisplayInfo> availableScreens() const;
    std::vector<VideoOutputDeviceInfo> availableVirtualCameraDevices() const;
    std::vector<VideoOutputDeviceInfo> availableHardwareOutputDevices() const;
    std::vector<VideoOutputDeviceInfo> availableNetworkOutputDevices() const;
    std::vector<VideoEncoderOption> availableSrtVideoEncoders() const;
    static SrtOutputSettings parseSrtSettings(const QString &json, int slotIndex = 0);
    static QString serializeSrtSettings(const SrtOutputSettings &settings);
    static QString buildSrtUrl(const SrtOutputSettings &settings, bool maskPassphrase = false);
    static QString hardwareChannelSummary(const VideoOutputSlotConfig &cfg);
    QStringList availableInputNames() const;
    std::vector<MultiViewOverlayCell> multiViewOverlayCells() const;
    uint64_t multiViewVersion() const { return multiViewVersion_; }

    bool isMultiViewSlot(int slotIndex) const;
    bool isDestinationUsedByOtherSlot(int slotIndex,
                                      VideoOutputTargetKind targetKind,
                                      const QString &deviceKey,
                                      int *ownerSlotOut = nullptr,
                                      const QString &settingsJson = QString()) const;

public slots:
    int addConfigurableSlot();
    bool removeConfigurableSlot(int slotIndex);
    void updateSlotConfig(int slotIndex, const VideoOutputSlotConfig &config);
    bool setSlotActive(int slotIndex, bool active);
    void toggleSlotActive(int slotIndex);
    void setVirtualCamActive(bool active);
    void toggleVirtualCamActive();
    void stopAllOutputs();
    void refreshActiveViews();

signals:
    void slotChanged(int slotIndex);
    void slotsUpdated();
    void activeCountChanged(int count);
    void virtualCamActiveChanged(bool active);

private:
    struct SlotRuntime {
        std::shared_ptr<RenderSlotState> renderState;
        QPointer<VideoProjectionWindow> window;
        obs_view_t *view = nullptr;
        obs_output_t *output = nullptr;
        obs_service_t *service = nullptr;
        obs_encoder_t *videoEncoder = nullptr;
        obs_encoder_t *audioEncoder = nullptr;
        obs_view_t *outputView = nullptr;
        obs_canvas_t *outputCanvas = nullptr;
        OBSSignal outputStopSignal;
        std::vector<OBSWeakSource> showingRefs;
        bool holdsVerticalConsumer = false;
        bool starting = false;
        uint64_t srtStartNs = 0;
        int srtRapidFailCount = 0;
        uint64_t srtRelistenGen = 0;
    };
    struct PendingOutputTeardown;

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onSaveCallback(obs_data_t *saveData, bool saving, void *privateData);
    static void onObsOutputStopped(void *privateData, calldata_t *cd);
    static void onPendingTeardownStopped(void *privateData, calldata_t *cd);

    bool startSlotInternal(int slotIndex);
    void stopSlotInternal(int slotIndex,
                          bool emitSignals = true,
                          bool outputAlreadyStopped = false,
                          bool synchronousShutdown = false);
    bool startProjectionWindowSlot(int slotIndex);
    bool startObsOutputSlot(int slotIndex);
    bool startSrtOutputSlot(int slotIndex, bool quietRelisten = false);
    void releaseObsOutputRuntime(SlotRuntime &rt,
                                 bool outputAlreadyStopped = false,
                                 bool synchronousShutdown = false);
    void stopVerticalSlotsSynchronously();
    void finalizePendingTeardown(const std::shared_ptr<PendingOutputTeardown> &td);
    void flushAllPendingTeardowns();
    void clearShowingRefs(SlotRuntime &rt);
    void applySlotSourcesToView(int slotIndex, obs_view_t *view, SlotRuntime *showingOwner);
    void applySlotAudioRouting(int slotIndex);
    void restoreSlotAudioRouting(int slotIndex);
    QString resolveAudioDeviceForSlot(const VideoOutputSlotConfig &cfg) const;
    QSize slotContentAspectSize(int slotIndex) const;
    QString findFirstAvailableScreenName(int excludeSlotIndex) const;
    void normalizeInitialSlots();
    void handleScreenRemoved(QScreen *removedScreen);
    void onLicenseStateChanged();

    void ensureMultiViewScene();
    void rebuildMultiViewScene();
    void releaseMultiViewScene();
    void clearMultiViewSceneItems();
    void scheduleRefreshActiveViews();

    obs_source_t *findSourceByName(const QString &name) const;
    void savePreferences() const;
    void loadPreferences();
    void applySavedData(obs_data_t *rootObj);
    void writeSaveData(obs_data_t *rootObj) const;
    void scheduleAutoStart();

    struct MultiViewSceneCache {
        bool valid = false;
        float canvasW = 0.0f;
        float canvasH = 0.0f;
        OBSSceneItem pvwSourceItem;
        OBSWeakSource pvwWeak;
        OBSSceneItem pgmSourceItem;
        OBSWeakSource pgmWeak;
        std::vector<OBSWeakSource> gridSources;
        std::array<std::array<OBSSceneItem, 3>, 8> gridBorderItems{};
    };

    std::array<VideoOutputSlotConfig, kSlotCount> slotConfigs_{};
    std::array<SlotRuntime, kSlotCount> runtimes_{};
    std::vector<std::shared_ptr<PendingOutputTeardown>> pendingTeardowns_;
    int configurableSlotCount_ = kDefaultConfigurableSlotCount;

    QPointer<DskEngine> dskEngine_;
    QPointer<InputManager> inputManager_;
    QPointer<AudioBusManager> audioBusManager_;
    QPointer<VerticalProgramManager> verticalProgramManager_;

    obs_scene_t *multiViewScene_ = nullptr;
    OBSSource mvBgColor_;
    OBSSource mvGrayColor_;
    OBSSource mvGreenColor_;
    OBSSource mvRedColor_;
    std::vector<MultiViewOverlayCell> multiViewCells_;
    MultiViewSceneCache multiViewCache_;
    uint64_t multiViewVersion_ = 1;
    bool rebuildingMultiView_ = false;

    bool initialized_ = false;
    std::atomic<bool> shutDown_{false};
    std::atomic<bool> refreshViewsPending_{false};
    bool autoStartPending_ = true;
};
