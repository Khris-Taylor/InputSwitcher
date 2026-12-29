#pragma once

#include "core/AudioOutputRouter.hpp"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QTimer>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <media-io/audio-io.h>
#include <obs-audio-controls.h>
#include <obs.hpp>
#include <obs-frontend-api.h>

class DskEngine;

struct AudioChannelInfo {
    QString id;
    QString label;
    OBSWeakSource audioWeak;
    OBSWeakSource auxAudioWeak;
    OBSWeakSource ownerSceneWeak;
    bool isGlobal = false;
    bool afvEnabled = false;
    bool soloEnabled = false;
    bool monitorEnabled = false;
    bool collapsed = false;
    uint32_t desiredBusMask = 0x01; // Bits 0..5 => M, A, B, C, D, E
};

struct AudioBusState {
    bool muted = false;
    bool routeToMaster = false; // Válido para A..E (índices 1..5)
    bool soloEnabled = false;
    bool monitorEnabled = false;
    bool collapsed = false;
    int filterCount = 0;
    int activeFilterCount = 0;
    float faderDeflection = 1.0f; // 0.0f .. 1.0f
    QString outputDeviceId;
    bool outputActive = false;
};

class AudioBusManager : public QObject {
    Q_OBJECT

public:
    static constexpr int kBusCount = 6; // M, A, B, C, D, E (OBS tracks 1..6 -> mix_idx 0..5)
    static constexpr int kAsioMaxDeviceChannels = 32;
    static constexpr int kAsioMonitoringTrackIndex = MAX_AUDIO_MIXES;

    struct AsioOutputDriverInfo {
        QString name;
        bool loadable = true;
    };

    struct AsioOutputChannelInfo {
        int index = 0;
        QString name;
        int64_t encodedRoute = -1;
    };

    struct AsioOutputState {
        bool moduleAvailable = false;
        bool active = false;
        bool driverError = false;
        QString deviceName;
        int obsTrackChannels = 2;
        std::vector<AsioOutputDriverInfo> drivers;
        std::vector<AsioOutputChannelInfo> channels;
    };

    static int64_t encodeAsioRoute(int trackIdx, int channelIdx);
    static bool decodeAsioRoute(int64_t encoded, int &trackIdxOut, int &channelIdxOut);

    static void registerEarlySaveCallback();
    static void unregisterEarlySaveCallback();
    static void registerOffAirRouterSource();
    static void registerBusFxHostSource();

    explicit AudioBusManager(QObject *parent = nullptr);
    ~AudioBusManager() override;

    void setDskEngine(DskEngine *dskEngine);
    void initialize();
    void shutdown();

    static QString busShortLabel(int busIdx);
    static QString busFullLabel(int busIdx);

    const std::vector<AudioChannelInfo> &channels() const { return channels_; }
    AudioBusState busState(int busIdx) const;
    bool isBusAllowedByLicense(int busIdx) const;
    bool isBusMuted(int busIdx) const;
    bool isChannelCollapsed(const QString &channelId) const;
    bool isBusCollapsed(int busIdx) const;
    bool hasAnySolo() const;
    bool isSceneAfvEnabled(const OBSWeakSource &sceneWeak) const;

    // Roteamento de saídas físicas (Nível 2)
    std::vector<AudioOutputDeviceInfo> availableOutputDevices() const;
    QString outputDeviceDisplayName(const QString &deviceId) const;
    std::vector<std::pair<QString, QString>> availableMonitoringDevices() const;
    QString headphoneDeviceId() const;
    QString headphoneDeviceName() const;

    // Saída ASIO nativa (OBS 33.1+ win-asio / asio_output via libobs)
    bool isAsioOutputAvailable() const;
    AsioOutputState asioOutputState() const;
    bool setAsioOutputDevice(const QString &deviceName);
    bool setAsioOutputChannelRoute(int deviceChannelIdx, int64_t encodedRoute);
    bool setAsioOutputChannelRoutes(const std::vector<std::pair<int, int64_t>> &routes);
    bool openAsioControlPanel();
    bool resetAsioOutputDevice();

    // Chamado a 30fps pelo timer de UI do mixer; consome picos acumulados sem lock
    std::pair<float, float> takeBusPeakLevels(int busIdx, bool preFader = false);

    // Ajusta volume base do canal preservando o ganho relativo do(s) Bus(es) em que está roteado
    float channelBaseVolume(const QString &channelId) const;
    float channelFaderDeflection(const QString &channelId) const;
    bool isApplyingBusVolume() const { return applyingBusVolume_.load(std::memory_order_acquire); }
    std::vector<QString> findChannelIdsForScene(const OBSWeakSource &sceneWeak) const;
    void setChannelBaseLinearVolume(const QString &channelId, float linearVolume);
    void setChannelFaderDeflection(const QString &channelId, float deflection);
    void notifyChannelUserVolumeEdited(const QString &channelId, float newLinearVolume);
    void moveChannel(const QString &sourceChannelId, const QString &targetChannelId, bool insertAfter);
    void openBusFilters(int busIdx);
    bool copyBusFilters(int busIdx) const;
    bool pasteBusFilters(int busIdx);
    int busFilterCount(int busIdx) const;
    int busActiveFilterCount(int busIdx) const;
    void refreshAudioCallbackPriority();
    void scheduleReprioritizeCallbacks();

public slots:
    void refreshChannels();
    void updateAudioStates();
    void setChannelBusEnabled(const QString &channelId, int busIdx, bool enabled);
    void setChannelAfv(const QString &channelId, bool enabled);
    void setSceneAfvEnabled(const OBSWeakSource &sceneWeak, bool enabled);
    void setChannelSolo(const QString &channelId, bool enabled);
    void setChannelMonitor(const QString &channelId, bool enabled);
    void setChannelCollapsed(const QString &channelId, bool collapsed);
    void clearAllSolo();

    void setBusMuted(int busIdx, bool muted);
    void setBusRouteToMaster(int busIdx, bool routeToM);
    void setBusSolo(int busIdx, bool solo);
    void setBusMonitor(int busIdx, bool monitor);
    void setBusCollapsed(int busIdx, bool collapsed);
    void setBusFaderDeflection(int busIdx, float deflection);
    void setBusOutputDevice(int busIdx, const QString &deviceId);
    void setHeadphoneDevice(const QString &deviceId, const QString &deviceName = {});
    void setVideoOutputAudioMirror(int auxSlotIdx, int busIdx, const QString &deviceId);
    void clearVideoOutputAudioMirror(int auxSlotIdx);
    void refreshOutputDevices();

signals:
    void channelsChanged();
    void channelStateChanged(const QString &channelId);
    void channelVolumeChanged(const QString &channelId);
    void busStatesChanged();
    void audioStatesUpdated();
    void soloStateChanged(bool anySolo);
    void outputDevicesChanged();
    void asioOutputChanged();

private:
    struct BusCallbackContext {
        AudioBusManager *manager = nullptr;
        int busIdx = 0;
    };

    struct BusMetric {
        std::atomic<float> peakLeft{0.0f};
        std::atomic<float> peakRight{0.0f};
        float cachedLeft = 0.0f;
        float cachedRight = 0.0f;
        qint64 lastReadMs = 0;
    };

    struct ChannelMeterBinding {
        AudioBusManager *manager = nullptr;
        QString channelId;
        obs_volmeter_t *volmeter = nullptr;
        std::atomic<uint32_t> activeBusMask{0};
        std::atomic<uint32_t> unmutedPreFaderBusMask{0};
    };

    struct ChannelPflBinding {
        AudioBusManager *manager = nullptr;
        int slotIdx = 0;
        OBSWeakSource sourceWeak;
        QString deviceId;
        std::atomic<bool> active{false};
        std::atomic<bool> postFader{false};  // true = Solo (AFL), false = MON (PFL)
        std::atomic<bool> ignoreMute{false}; // true = MON (PFL) hears muted channels
    };

    struct SubBusAudioCache {
        std::array<float, AUDIO_OUTPUT_FRAMES> left{};
        std::array<float, AUDIO_OUTPUT_FRAMES> right{};
        std::atomic<uint32_t> frames{0};
    };

    struct BusFxContext {
        AudioBusManager *manager = nullptr;
        int busIdx = 0;
    };

    struct BusFxCache {
        std::array<float, AUDIO_OUTPUT_FRAMES> left{};
        std::array<float, AUDIO_OUTPUT_FRAMES> right{};
        std::atomic<uint64_t> timestamp{0};
        std::atomic<uint32_t> frames{0};
    };

    static constexpr uint32_t kBusFxRingCap = 4096;

    // Accessed strictly on the single libobs audio-io thread inside onRawBusAudioUnclamped.
    struct BusFxResidualRing {
        std::array<float, kBusFxRingCap> left{};
        std::array<float, kBusFxRingCap> right{};
        uint32_t readPos = 0;
        uint32_t writePos = 0;
    };

    static constexpr size_t kMaxOffAirRoutedSources = 64;
    static constexpr size_t kOffAirSnapshotSlots = 4;

    struct OffAirSnapshot {
        std::array<OBSSource, kMaxOffAirRoutedSources> sources{};
        size_t count = 0;
        std::atomic<uint32_t> activeReaders{0};
    };

    struct OffAirReaderGuard;

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onGlobalSourceSignal(void *privateData, calldata_t *cd);
    static void onSceneItemChangedSignal(void *privateData, calldata_t *cd);
    static void onSourceMuteSignal(void *privateData, calldata_t *cd);
    static void onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData);
    static void recordBusMetricSamples(BusMetric &metric,
                                       const float *samplesL,
                                       const float *samplesR,
                                       uint32_t frames);
    static void onRawBusAudio(void *param, size_t mixIdx, struct audio_data *data);
    static void onRawBusAudioUnclamped(void *param, size_t mixIdx, struct audio_data *data);
    static void onChannelVolmeterUpdated(void *param,
                                         const float magnitude[MAX_AUDIO_CHANNELS],
                                         const float peak[MAX_AUDIO_CHANNELS],
                                         const float inputPeak[MAX_AUDIO_CHANNELS]);
    static void onChannelPflAudio(void *param,
                                  obs_source_t *source,
                                  const struct audio_data *audioData,
                                  bool muted);
    static void onBusFxCaptured(void *param,
                                obs_source_t *source,
                                const struct audio_data *audioData,
                                bool muted);
    static void onBusFxFiltersChangedSignal(void *privateData, calldata_t *cd);
    static void onOffAirEnumActiveSources(void *data, obs_source_enum_proc_t enumCallback, void *param);
    static bool onOffAirAudioRender(void *data,
                                    uint64_t *tsOut,
                                    struct obs_source_audio_mix *audioOutput,
                                    uint32_t mixers,
                                    size_t channels,
                                    size_t sampleRate);

    void registerAudioCallbacks();
    void unregisterAudioCallbacks();
    void scheduleRefreshChannels();
    void scheduleUpdateAudioStates();
    void scheduleSaveCollectionState();
    void flushPendingCollectionSave();
    void ensureOffAirRouterSource();
    void destroyOffAirRouterSource();
    void ensureBusFxHosts();
    void destroyBusFxHosts();
    void refreshBusFxFilterStates(bool emitSignal = true);
    void clearBusFxFilters(int busIdx);
    bool processBusFxInPlace(int busIdx, float *samplesL, float *samplesR, uint32_t frames, uint64_t timestamp);
    void publishOffAirSnapshot(const std::vector<OBSSource> &sources);
    void clearOffAirRoutedSources();
    void clearChannelMeters();
    void clearChannelPflBindings();
    void rebuildSceneItemSignals();
    bool isChannelOnProgram(const AudioChannelInfo &ch, obs_source_t *programScene) const;
    uint32_t effectiveChannelMixers(const AudioChannelInfo &ch, bool pflOnly) const;
    void applyChannelVolumeWithBusGain(const AudioChannelInfo &ch);
    void syncBusLinearGains();
    void setPflActiveHold(const QString &holdKey, obs_source_t *src, bool hold);
    void releaseAllPflHolds();
    AudioChannelInfo *findChannel(const QString &channelId);
    uint32_t mutedBusBitmask() const;
    void loadAudioRoutingPreferences();
    void saveAudioRoutingPreferences() const;
    OBSOutputAutoRelease findExistingAsioOutput() const;
    OBSOutputAutoRelease acquireAsioOutput(bool createIfMissing);
    bool stopAsioOutputAndWait(obs_output_t *out) const;
    void loadAsioRoutingPreferences();
    void saveAsioRoutingPreferences(const QString &deviceName,
                                    const std::array<int64_t, kAsioMaxDeviceChannels> &routes) const;
    void restoreSavedAsioOutput();
    void enforceAsioLicenseGating();
    void releaseOwnedAsioOutput();
    void buildSaveRootObsData(obs_data_t *root) const;
    void applyLoadedRootData(obs_data_t *root);
    void saveCollectionStateToSettings() const;
    bool loadCollectionStateFromSettings();
    void syncRouterStates();

    QPointer<DskEngine> dskEngine_;
    AudioOutputRouter *outputRouter_ = nullptr;
    std::atomic<AudioOutputRouter *> activeOutputRouter_{nullptr};
    std::vector<AudioChannelInfo> channels_;
    std::vector<std::unique_ptr<ChannelMeterBinding>> channelMeters_;
    std::array<ChannelPflBinding, AudioOutputRouter::kChannelMonSlotCount> channelPflBindings_{};
    std::array<BusCallbackContext, kBusCount> busCallbackContexts_{};
    std::array<BusMetric, kBusCount> busMetrics_{};
    std::array<BusMetric, kBusCount> busPreFaderMetrics_{};
    std::array<AudioBusState, kBusCount> busStates_{};
    std::array<std::atomic<float>, kBusCount> busLinearGains_{};
    std::array<std::atomic<float>, kBusCount> busGainDb_{};
    std::array<std::atomic<bool>, kBusCount> busRouteToMasterFlags_{};
    std::array<std::atomic<bool>, kBusCount> busMonitorPreFader_{};
    std::array<std::atomic<bool>, kBusCount> busMutedFlags_{};
    std::array<SubBusAudioCache, kBusCount> subBusClampedCache_{};
    std::array<SubBusAudioCache, kBusCount> subBusUnclampedCache_{};
    std::array<QString, kBusCount> lastHeadphoneMonitorDev_{};
    QString savedHeadphoneId_;
    QString savedHeadphoneName_;
    obs_output_t *ownedAsioOutput_ = nullptr;
    bool savedAsioManaged_ = false;
    QString savedAsioDeviceName_;
    std::array<int64_t, kAsioMaxDeviceChannels> savedAsioRoutes_{};

    // Estado persistido por canal
    QHash<QString, bool> savedAfvById_;
    QHash<QString, bool> savedMonitorById_;
    QHash<QString, bool> savedCollapsedById_;
    QHash<QString, uint32_t> savedDesiredMaskById_;
    QHash<QString, float> baseChannelVolumeById_;
    QStringList channelOrder_;

    // Per-bus private filter hosts enabling native OBS audio filters (incl. VST2/VST3) on Master & Buses
    std::array<obs_source_t *, kBusCount> busFxHosts_{};
    std::array<std::atomic<obs_source_t *>, kBusCount> busFxHostsRaw_{};
    std::array<BusFxContext, kBusCount> busFxContexts_{};
    std::array<std::atomic<bool>, kBusCount> busHasActiveFilters_{};
    std::array<BusFxCache, kBusCount> busFxCache_{};
    std::array<BusFxResidualRing, kBusCount> busFxResidual_{};
    std::array<OBSSignal, kBusCount> busFxFilterAddSig_{};
    std::array<OBSSignal, kBusCount> busFxFilterRemoveSig_{};
    std::array<OBSSignal, kBusCount> busFxFilterReorderSig_{};
    std::vector<OBSSignal> busFxFilterEnableSigs_;
    std::atomic<uint32_t> audioSampleRate_{48000};

    // Controle balanceado de obs_source_inc_active / obs_source_dec_active para pré-escuta fora do PGM
    QHash<QString, OBSWeakSource> activePflHolds_;
    std::array<OffAirSnapshot, kOffAirSnapshotSlots> offAirSnapshots_{};
    std::atomic<uint32_t> publishedOffAirSlot_{0};
    obs_source_t *offAirRouterSourceA_ = nullptr;
    obs_source_t *offAirRouterSourceB_ = nullptr;
    std::atomic<obs_source_t *> offAirRouterRawA_{nullptr};
    std::atomic<obs_source_t *> offAirRouterRawB_{nullptr};
    uint32_t offAirChannelA_ = 31;
    uint32_t offAirChannelB_ = 32;
    QString lastLoggedOffAirSummary_;
    bool soloActive_ = false;
    std::atomic<uint32_t> allowedBusMask_{0x3Fu};
    std::atomic<bool> applyingBusVolume_{false};
    std::atomic<bool> applyingAfvMute_{false};

    OBSSignal sourceCreateSignal_;
    OBSSignal sourceRemoveSignal_;
    OBSSignal sourceRenameSignal_;
    std::vector<OBSSignal> sceneItemSignals_;

    QTimer *saveDebounceTimer_ = nullptr;
    QTimer *reprioritizeTimer_ = nullptr;
    bool savePending_ = false;
    std::atomic<bool> refreshChannelsPending_{false};
    std::atomic<bool> updateAudioStatesPending_{false};

    bool initialized_ = false;
    bool callbacksRegistered_ = false;
    bool loadedFromObsDataThisCollection_ = false;
    std::atomic<bool> shutDown_{false};
    std::atomic<bool> exiting_{false};
};
