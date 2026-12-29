#pragma once

#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <vector>

#include <obs.hpp>
#include <obs-frontend-api.h>

class AudioBusManager;
class CenterTransitionPanel;
class DskEngine;
class InputManager;
class MultistreamManager;
class PlaylistController;
class QTimer;
class VerticalProgramManager;
class VideoOutputManager;

enum class TriggerEventKind : int {
    OnProgramIn = 0,          // Ao Entrar no PGM (pós-transição)
    OnTransitionIn = 1,       // No Início da Transição p/ PGM
    OnProgramOut = 2,         // Ao Sair do PGM
    OnTransitionOut = 3,      // No Início da Transição de Saída do PGM
    OnPreviewIn = 4,          // Ao Entrar no PVW
    OnPreviewOut = 5,         // Ao Sair do PVW
    OnMediaEnded = 6,         // Ao Terminar a Mídia (ou Item da Playlist)
    OnMediaTimeRemaining = 7, // Faltando X segundos p/ fim da mídia/item
    OnMediaTimestamp = 8,     // Cue Point (ao atingir X segundos da mídia/item)
    OnPlaylistCompleted = 9,  // Ao Concluir a Playlist inteira
    OnProgramDuration = 10,   // Após X segundos contínuos no PGM
    OnAudioAboveDb = 11,      // Nível de áudio acima de X dB sustentado por Y ms
    OnAudioBelowDb = 12,      // Nível de áudio abaixo de X dB sustentado por Y ms
};

enum class PlaylistTriggerScope : int {
    AnyItem = 0,
    SpecificItem = 1,
    LastItemOnly = 2,
};

enum class TriggerActionKind : int {
    // Switcher / Transições
    CutToTarget = 0,
    FadeToTarget = 1,
    MergeToTarget = 2,
    ReturnToPreviousPgmCut = 3,
    ReturnToPreviousPgmFade = 4,
    SendToPreview = 5,
    QuickPlayInput = 6,

    // DSK 1..4
    DskOnAir = 10,
    DskOffAir = 11,
    DskToggle = 12,
    DskClearAll = 13,
    DskAssignInput = 14,

    // Áudio & Buses M..E
    AudioMuteInput = 20,
    AudioUnmuteInput = 21,
    AudioToggleMuteInput = 22,
    AudioVolumeFadeInput = 23,
    AudioBusMute = 24,
    AudioRouteInputToBus = 25,
    AudioSetAfv = 26,

    // Mídia & Playlist
    MediaPlay = 30,
    MediaPause = 31,
    MediaRestart = 32,
    MediaCueFirstFrame = 33,
    MediaSetLoop = 34,
    PlaylistNextItem = 35,
    PlaylistPrevItem = 36,
    PlaylistJumpToItem = 37,

    // Camadas (Layers 1..10)
    LayerSetVisible = 40,
    LayerSetSource = 41,

    // Controle de Triggers
    TriggerSetInputEnabled = 50,
    TriggerResetInputCounts = 51,

    // Saídas de Vídeo (1..4) & OBS Master
    VideoOutputSetSource = 60,
    VideoOutputSetDsk = 61,
    ObsSetRecording = 62,
    ObsSetStreaming = 63,

    // Multistream
    MultistreamStartAll = 64,
    MultistreamStopAll = 65,
    MultistreamSetTarget = 66,

    // PGM Vertical (9:16)
    VerticalSetRecording = 70,
    VerticalSetOverlay = 71,
    VerticalSetFraming = 72,
    VerticalSetSourceMode = 73,
};

enum class TriggerConditionJoin : int {
    And = 0,
    Or = 1,
};

enum class TriggerConditionKind : int {
    None = 0,
    IfInputInPgm = 1,
    IfInputNotInPgm = 2,
    IfInputInPvw = 3,
    IfDskActive = 4,
    IfDskInactive = 5,
    IfPlaylistPlaying = 6,
    IfPlaylistStopped = 7,
    IfInputMuted = 8,
    IfInputUnmuted = 9,
    IfRecordingActive = 10,
    IfRecordingInactive = 11,
    IfStreamingActive = 12,
    IfStreamingInactive = 13,
    IfVerticalRecordingActive = 14,
    IfVerticalRecordingInactive = 15,
    IfVerticalOverlayActive = 16,
    IfVerticalOverlayInactive = 17,
};

struct TriggerConditionItem {
    TriggerConditionJoin joinOp = TriggerConditionJoin::And; // Ignored for index 0
    TriggerConditionKind kind = TriggerConditionKind::IfInputInPgm;
    QString sceneName;
    int slot = 0; // 0..3 (DSK 1..4)
};

struct TriggerRule {
    QString id;
    QString sourceSceneName;
    bool enabled = true;

    TriggerEventKind eventKind = TriggerEventKind::OnMediaEnded;
    PlaylistTriggerScope playlistScope = PlaylistTriggerScope::AnyItem;
    QString playlistItemId;
    QString playlistItemName;
    int timeParamMs = 5000;
    double audioThresholdDb = -24.0;
    int audioHoldMs = 350;

    int delayMs = 0;
    bool cancelDelayOnLeavePgm = false;
    int maxActivations = 0; // 0 = ilimitado, 1 = 1x (uso único), N = Nx
    int activationCount = 0;

    TriggerConditionKind conditionKind = TriggerConditionKind::None;
    QString conditionSceneName;
    int conditionSlot = 0; // 0..3 (DSK 1..4)
    std::vector<TriggerConditionItem> conditions;

    TriggerActionKind actionKind = TriggerActionKind::CutToTarget;
    QString targetSceneName;      // "" = Preview Atual (em transições) ou "__SELF__" = este Input
    int actionSlot = 0;           // 0..3 (DSK/Saída), 0..5 (Bus M..E), 0..9 (Layer), item index
    int actionSubSlot = 0;        // 0..3 (DSK na Saída de Vídeo / Tipo fonte Saída Vídeo)
    int actionMode = 1;           // 0 = Desligar, 1 = Ligar, 2 = Alternar
    int actionDurationMs = 500;   // Duração do Fade de vídeo ou Fade de volume
    double actionValueDb = -20.0; // Nível alvo dB para AudioVolumeFadeInput
    QString actionSecondaryName;  // Fonte para LayerSetSource ou Input de Saída Vídeo
    bool allowLoop = false;       // Exige autorização explícita para ciclos contínuos

    bool isExhausted() const { return maxActivations > 0 && activationCount >= maxActivations; }
    bool hasConditions() const { return !conditions.empty() || conditionKind != TriggerConditionKind::None; }
};

struct TriggerCycleInfo {
    bool hasCycle = false;
    bool allAllowed = false;
    QStringList path;
    QStringList ruleIds;
};

struct TriggerLogEntry {
    QString timestampText;
    QString sourceSceneName;
    QString description;
    bool skippedByCondition = false;
};

class TriggerManager : public QObject {
    Q_OBJECT

public:
    static constexpr const char *kSelfSceneToken = "__SELF__";
    static constexpr int kMaxExecutionDepth = 4;
    static constexpr int kMaxCausalChainSteps = 8;
    static constexpr qint64 kAntiLoopWindowMs = 6000;
    static constexpr int kMaxRuleFiresPerWindow = 5;
    static constexpr int kMaxGlobalFiresPerWindow = 24;
    static constexpr qint64 kAntiLoopCooldownMs = 3000;
    static constexpr qint64 kAuthorizedRunawayWindowMs = 1000;
    static constexpr int kMaxAuthorizedFiresPerSec = 10;
    static constexpr int kMaxLogEntries = 40;
    static constexpr int kMaxConditionsPerRule = 16;

    static void registerEarlySaveCallback();
    static void unregisterEarlySaveCallback();

    explicit TriggerManager(QObject *parent = nullptr);
    ~TriggerManager() override;

    void setInputManager(InputManager *inputManager);
    void setDskEngine(DskEngine *dskEngine);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void setVideoOutputManager(VideoOutputManager *videoOutputManager);
    VideoOutputManager *videoOutputManager() const;
    void setMultistreamManager(MultistreamManager *multistreamManager);
    MultistreamManager *multistreamManager() const;
    void setVerticalProgramManager(VerticalProgramManager *verticalProgramManager);
    VerticalProgramManager *verticalProgramManager() const;
    void setCenterTransitionPanel(CenterTransitionPanel *panel);

    void initialize();
    void shutdown();

    bool globalEnabled() const { return globalEnabled_; }
    void setGlobalEnabled(bool enabled);

    bool isInputTriggersEnabled(const QString &sceneName) const;
    void setInputTriggersEnabled(const QString &sceneName, bool enabled);

    const std::vector<TriggerRule> &rules() const { return rules_; }
    int maxAllowedRules() const;
    bool areConditionalsAllowedByLicense() const;
    bool canAddNewRule() const;
    bool isRuleBlockedByLicense(const QString &ruleId) const;
    std::vector<TriggerRule> rulesForScene(const QString &sceneName) const;
    TriggerRule ruleById(const QString &ruleId) const;

    void countSummaryForScene(const QString &sceneName, int &activeCount, int &exhaustedCount) const;
    void totalSummary(int &activeCount, int &exhaustedCount) const;
    QString previousProgramSceneName() const { return previousProgramSceneName_; }
    QString currentProgramSceneName() const { return currentProgramSceneName_; }

    const std::vector<TriggerLogEntry> &recentLogs() const { return recentLogs_; }
    void clearLogs();

    QString addRule(const TriggerRule &rule);
    void updateRule(const TriggerRule &rule);
    void moveRule(const QString &draggedRuleId, const QString &targetRuleId, bool insertAfter);
    void removeRule(const QString &ruleId);
    void removeRulesForScene(const QString &sceneName);

    TriggerCycleInfo detectCycleForRule(const QString &ruleId) const;
    void setCycleLoopAllowed(const QString &ruleId, bool allowed);

    void resetRuleCount(const QString &ruleId);
    void resetInputCounts(const QString &sceneName);
    void resetAllCounts();

    void testRuleNow(const QString &ruleId);
    std::vector<TriggerEventKind> supportedEventsForScene(const QString &sceneName) const;

    // Helpers descritivos para UI e Log
    static QString eventDisplayName(TriggerEventKind kind);
    static QString actionDisplayName(TriggerActionKind kind);
    static QString conditionDisplayName(TriggerConditionKind kind);
    static bool conditionNeedsScene(TriggerConditionKind kind);
    static bool conditionNeedsDskSlot(TriggerConditionKind kind);
    static QString formatSecondsText(int ms);
    static bool eventUsesPlaylistScope(TriggerEventKind kind);
    static bool eventUsesTimeParam(TriggerEventKind kind);
    static bool eventUsesAudioParams(TriggerEventKind kind);
    static bool actionUsesTargetInput(TriggerActionKind kind, bool *allowPreviewOptionOut = nullptr);
    static bool actionUsesDskSlot(TriggerActionKind kind);
    static bool actionUsesModeToggle(TriggerActionKind kind);

signals:
    void triggersChanged();
    void ruleFired(const TriggerLogEntry &entry);
    void logsChanged();

private slots:
    void onMonitorTick();
    void onAudioTick();
    void onVolumeFadeTick();
    void onPlaylistProgress(const QString &sceneName, qint64 currentMs, qint64 durationMs, bool playing);
    void onPlaylistItemEnded(const QString &sceneName,
                             int itemIndex,
                             const QString &itemId,
                             const QString &itemDisplayName);
    void onPlaylistCompleted(const QString &sceneName);
    void onInputsRefreshed();
    void rebuildAudioMonitors();
    void rebuildMediaEndSignals();
    void onLicenseStateChanged();

private:
    struct PendingDelayEntry {
        QString ruleId;
        QString sourceSceneName;
        TriggerEventKind eventKind = TriggerEventKind::OnProgramIn;
        bool cancelOnLeavePgm = false;
        QTimer *timer = nullptr;
    };

    struct AudioVolmeterBinding {
        OBSWeakSource sourceWeak;
        std::atomic<float> peakDb{-100.0f};
        std::atomic<bool> updated{false};
        std::atomic<bool> muted{false};
        obs_volmeter_t *volmeter = nullptr;
        OBSSignal muteSignal;

        ~AudioVolmeterBinding();
    };

    struct AudioSceneMonitor {
        QString sceneName;
        std::vector<std::unique_ptr<AudioVolmeterBinding>> bindings;
        int silenceHoldTicks = 0;
        QHash<QString, int> holdAccumMsByRule;
        QHash<QString, int> releaseAccumMsByRule;
        QSet<QString> latchedRules;
    };

    struct ActiveVolumeFade {
        QString sceneName;
        std::vector<QString> channelIds;
        float startDb = 0.0f;
        float targetDb = -20.0f;
        int durationMs = 500;
        QElapsedTimer elapsed;
    };

    struct MediaProgressTracker {
        qint64 lastPosMs = -1;
        QSet<QString> firedCueRuleIds;
        OBSWeakSource cachedMediaWeak;
    };

    struct MediaEndSignalCtx {
        TriggerManager *manager = nullptr;
        QString sceneName;
    };

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onSourceRenamed(void *privateData, calldata_t *cd);
    static void onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData);
    static void onObsMediaEndedSignal(void *data, calldata_t *cd);
    static void onAudioMuteSignal(void *param, calldata_t *cd);
    static void onVolmeterUpdated(void *param,
                                  const float magnitude[MAX_AUDIO_CHANNELS],
                                  const float peak[MAX_AUDIO_CHANNELS],
                                  const float inputPeak[MAX_AUDIO_CHANNELS]);

    void handleSceneChangeStart(bool isPreviewChange);
    void handleTransitionStopped();
    void finalizeProgramTransition();

    void fireSceneRules(const QString &sceneName, TriggerEventKind eventKind);
    void scheduleOrExecuteRule(TriggerRule &rule, const QString &reasonSuffix = QString());
    bool evaluateCondition(const TriggerRule &rule) const;
    void executeRuleAction(const TriggerRule &rule, const QString &reasonSuffix);

    void cancelPendingDelaysForScene(const QString &sceneName, bool onlyProgramScoped);
    void cancelAllPendingDelays();
    void cancelAllVolumeFades();

    QString resolveTargetSceneName(const TriggerRule &rule) const;
    OBSWeakSource resolveSceneWeakByName(const QString &sceneName) const;
    void setSceneAudioMuted(const QString &sceneName, int mode);
    void startVolumeFade(const QString &sceneName, double targetDb, int durationMs);
    void appendLog(const QString &sourceScene, const QString &desc, bool skippedByCondition = false);

    void handleInputRenamed(const QString &oldName, const QString &newName);
    void syncMonitorTimers();

    obs_data_t *buildSaveRootObsData() const;
    void applyLoadedRootData(obs_data_t *root);
    void saveCollectionStateToSettings() const;
    void scheduleSaveCollectionState();
    void flushPendingCollectionSave();
    bool loadCollectionStateFromSettings();
    bool checkAndRecordAntiLoop(const TriggerRule &rule);
    void clearCausalChain();

    QPointer<InputManager> inputManager_;
    QPointer<DskEngine> dskEngine_;
    QPointer<AudioBusManager> audioBusManager_;
    QPointer<VideoOutputManager> videoOutputManager_;
    QPointer<MultistreamManager> multistreamManager_;
    QPointer<VerticalProgramManager> verticalProgramManager_;
    QPointer<CenterTransitionPanel> centerTransitionPanel_;

    bool globalEnabled_ = true;
    QSet<QString> disabledInputs_;
    std::vector<TriggerRule> rules_;
    std::vector<TriggerLogEntry> recentLogs_;

    QString currentProgramSceneName_;
    QString previousProgramSceneName_;
    QString currentPreviewSceneName_;
    QString pendingTransitionPrevPgm_;
    QString pendingTransitionNewPgm_;
    bool pendingProgramFinalize_ = false;
    QElapsedTimer programStayTimer_;
    QSet<QString> programDurationFiredRuleIds_;

    std::vector<PendingDelayEntry> pendingDelays_;
    std::vector<ActiveVolumeFade> activeVolumeFades_;
    QHash<QString, MediaProgressTracker> mediaProgressByScene_;
    std::map<QString, std::unique_ptr<AudioSceneMonitor>> audioMonitorsByScene_;

    struct MediaSignalGroup {
        std::unique_ptr<MediaEndSignalCtx> ctx;
        std::vector<OBSSignal> sigList;
    };
    std::vector<std::unique_ptr<MediaSignalGroup>> mediaEndSignals_;

    QTimer *monitorTimer_ = nullptr;
    QTimer *audioTimer_ = nullptr;
    QTimer *volumeFadeTimer_ = nullptr;
    QTimer *pgmFallbackTimer_ = nullptr;
    QTimer *saveDebounceTimer_ = nullptr;

    OBSSignal renameSignal_;
    int executionDepth_ = 0;
    QHash<QString, std::deque<qint64>> recentRuleFiresMs_;
    QHash<QString, qint64> ruleLoopBlockedUntilMs_;
    std::deque<qint64> recentGlobalFiresMs_;
    qint64 globalLoopBlockedUntilMs_ = 0;
    QStringList causalRuleChain_;
    bool awaitingTriggerPgmSwitch_ = false;
    bool awaitingTriggerPvwSwitch_ = false;
    bool inTriggerInducedPgmTransition_ = false;
    qint64 triggerSwitchExpireMs_ = 0;
    bool savePending_ = false;
    bool initialized_ = false;
    bool loadedFromObsDataThisCollection_ = false;
    std::atomic<bool> shutDown_{false};
};
