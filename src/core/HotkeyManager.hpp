#pragma once

#include "core/MidiController.hpp"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>
#include <cstdint>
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
class QEvent;
class QKeyEvent;
class QTimer;
class TriggerManager;
class VerticalProgramManager;
class VideoOutputManager;
class WorkspaceLayoutManager;

enum class ShortcutScope : int {
    Global = 0,
    Project = 1,
};

enum class ShortcutActionKind : int {
    // Transições / Switcher Master
    Cut = 0,
    Fade = 1,
    Merge = 2,
    ReturnToPreviousPgmCut = 3,
    ReturnToPreviousPgmFade = 4,
    FtbToggle = 5,
    TbarControl = 6,
    TransitionDuration = 7,
    CustomTransition = 8,

    // Inputs (por Posição #1..#20, Nome, PVW ou PGM)
    PreviewInput = 10,
    CutInput = 11,
    FadeInput = 12,
    MergeInput = 13,
    QuickPlayInput = 14,

    // DSK 1..4
    DskToggle = 20,
    DskOnAir = 21,
    DskOffAir = 22,
    DskClearAll = 23,
    DskAssignInput = 24,

    // Áudio & Buses (M..E)
    AudioToggleMuteInput = 30,
    AudioMuteInput = 31,
    AudioUnmuteInput = 32,
    AudioToggleBusRoute = 33,
    AudioToggleAfv = 34,
    AudioToggleSoloInput = 35,
    AudioBusToggleMute = 36,
    AudioBusToggleSolo = 37,
    AudioBusToggleMonitor = 38,
    AudioClearAllSolo = 39,

    // Mídia & Playlist
    MediaTogglePlayPause = 40,
    MediaRestart = 41,
    PlaylistNextItem = 42,
    PlaylistPrevItem = 43,

    // Saídas de Vídeo, Triggers & OBS Master
    VideoOutputToggle = 50,
    TriggersGlobalToggle = 51,
    TriggersResetAll = 52,
    ObsRecordingToggle = 53,
    ObsStreamingToggle = 54,
    ObsReplaySave = 55,
    ObsVirtualCamToggle = 56,

    // Multistream
    MultistreamToggleTarget = 57,
    MultistreamStartAll = 58,
    MultistreamStopAll = 59,

    // Faders & Knobs Contínuos (MIDI CC / Pitch Bend)
    AudioSetVolumeInput = 60,
    AudioBusSetVolume = 61,

    // PGM Vertical (9:16)
    VerticalRecordingToggle = 70,
    VerticalOverlayToggle = 71,
    VerticalPanelToggle = 72,
    VerticalSourceModeToggle = 73,
    VerticalFramingCycle = 74,
    VerticalSafeZoneCycle = 75,
};

enum class ShortcutTargetMode : int {
    ByPosition = 0,
    ByName = 1,
    CurrentProgram = 2,
    CurrentPreview = 3,
};

enum class ShortcutPresetKind : int {
    BroadcastStandard = 0,
    QuickPreview1To9 = 1,
    NumpadDirectCut = 2,
    AudioAndPlaylist = 3,
};

enum class MidiTallyMode : int {
    PvwOnly = 0,
    PgmOnly = 1,
    CombinedPvwPgm = 2,
};

enum class MidiLedPreset : int {
    MonoBlink = 0,
    GenericOnOff = 1,
    AkaiApcMini = 2,
    Launchpad = 3,
    Custom = 4,
    BehringerXTouchMini = 5,
    AkaiApcMiniMk2 = 6,
    LaunchpadClassic = 7,
};

enum class MidiFeedbackProfile : int {
    InputTally = 0,
    BinaryState = 1,
    MomentaryPulse = 2,
};

enum class MidiTriggerEdge : int {
    Press = 0,   // Note On (vel > 0) / CC >= 64
    Release = 1, // Note Off (ou Note On vel == 0) / CC < 64
};

enum class MidiAxisMode : int {
    Absolute = 0,
    SoftTakeover = 1,
    RelativeTwosComp = 2, // 1..63 = +delta, 127..65 = -delta
    RelativeOffset64 = 3, // 65..127 = +delta, 63..1 = -delta
};

struct MidiAxisConfig {
    MidiAxisMode mode = MidiAxisMode::Absolute;
    bool invert = false;
    bool bidirectionalTbar = true; // T-Bar: alterna direção (0->100%, depois 100%->0)
    bool motorFeedback = false;    // Envia posição atual do OBS de volta (fader motorizado / anel LED)
    int minPercent = 0;            // 0..100
    int maxPercent = 100;          // 0..100
    int sensitivity = 100;         // 10..400 (%) para encoders relativos
    QString feedbackPortId;        // Vazio = usa porta de entrada / padrão
};

struct MidiBinding {
    bool enabled = false;
    QString portId; // Vazio = aceita qualquer porta MIDI conectada
    MidiMessageType type = MidiMessageType::Note;
    MidiTriggerEdge triggerEdge = MidiTriggerEdge::Press;
    int channel = 1; // 1..16
    int number = 0;  // 0..127 (0 para PitchBend)

    bool isValid() const
    {
        return enabled && channel >= 1 && channel <= 16 && number >= 0 && number <= 127;
    }
};

struct MidiFeedbackOutput {
    bool enabled = false;
    bool inheritTrigger = true; // true = usa tipo/canal/nota do gatilho MIDI Learn
    QString outputPortId;       // Vazio = usa porta padrão/auto de saída
    MidiMessageType type = MidiMessageType::Note;
    int channel = 1;            // 1..16
    int number = 0;             // 0..127
    MidiTallyMode tallyMode = MidiTallyMode::PgmOnly;
    MidiLedPreset preset = MidiLedPreset::MonoBlink;
    int velocityOff = 0;        // Desligado / Desmutado / Parado / Em espera
    int velocityPvw = 1;        // Preview (PVW)
    int velocityPgm = 2;        // Program (PGM)
    int velocityActive = 1;     // Ativo / Mutado / On-Air / Gravando / Pulso
};

struct ShortcutRule {
    QString id;
    bool enabled = true;
    ShortcutScope scope = ShortcutScope::Global;
    int qtKey = 0;
    int qtModifiers = 0; // Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier | Qt::KeypadModifier

    ShortcutActionKind actionKind = ShortcutActionKind::PreviewInput;
    ShortcutTargetMode targetMode = ShortcutTargetMode::ByPosition;
    int targetIndex = 1; // Posição 1-based (#1 .. #20)
    QString targetSceneName;
    QString transitionName;
    int actionSlot = 0; // 0..3 (DSK / Saída Vídeo), 0..5 (Bus M..E)
    int paramMs = 0;    // 0 = usa duração padrão do painel central; >0 = duração customizada em ms

    bool feedbackOnly = false; // true = apenas indicador LED (não executa ação)
    MidiBinding midi;
    MidiAxisConfig midiAxis;
    std::vector<MidiFeedbackOutput> midiFeedbacks;
};

struct ShortcutLogEntry {
    QString timestampText;
    QString keyText;
    QString actionSummary;
};

class HotkeyManager : public QObject {
    Q_OBJECT

public:
    static constexpr int kMaxPositionTargets = 20;
    static constexpr int kMaxLogEntries = 40;
    static constexpr int kMaxMidiFeedbacksPerRule = 8;

    static void registerEarlySaveCallback();
    static void unregisterEarlySaveCallback();
    static QString currentProjectName();

    explicit HotkeyManager(QObject *parent = nullptr);
    ~HotkeyManager() override;

    void setInputManager(InputManager *inputManager);
    void setDskEngine(DskEngine *dskEngine);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void setVideoOutputManager(VideoOutputManager *videoOutputManager);
    VideoOutputManager *videoOutputManager() const;
    void setVerticalProgramManager(VerticalProgramManager *verticalProgramManager);
    void setMultistreamManager(MultistreamManager *multistreamManager);
    MultistreamManager *multistreamManager() const;
    void setTriggerManager(TriggerManager *triggerManager);
    void setCenterTransitionPanel(CenterTransitionPanel *panel);
    void setLayoutManager(WorkspaceLayoutManager *layoutManager);
    void setMidiController(MidiController *midiController);
    MidiController *midiController() const { return midiController_.data(); }

    void initialize();
    void shutdown();

    bool globalEnabled() const { return globalEnabled_; }
    void setGlobalEnabled(bool enabled);

    bool onlyInSwitcherMode() const { return onlyInSwitcherMode_; }
    void setOnlyInSwitcherMode(bool onlySwitcher);

    void setCapturingKey(bool capturing);
    bool isCapturingKey() const { return capturingKey_; }

    void setCapturingMidi(bool capturing);
    bool isCapturingMidi() const { return capturingMidi_; }

    void setDialogLocateActive(bool active);
    bool isDialogLocateActive() const { return dialogLocateActive_; }

    const std::vector<ShortcutRule> &rules() const { return rules_; }
    ShortcutRule ruleById(const QString &ruleId) const;
    std::vector<QString> findRuleIdsByKey(int qtKey, int qtModifiers) const;
    std::vector<QString> findRuleIdsByMidi(MidiMessageType type,
                                           int channel,
                                           int number,
                                           const QString &portId = QString()) const;
    void scheduleRefreshMidiFeedback(bool forceResend = false);
    void refreshAllMidiFeedback(bool forceResend = false);
    void testRuleLedFeedback(const QString &ruleId, int outputIndex, int previewState);
    void testLedFeedbackPreview(const ShortcutRule &rule, int outputIndex, int previewState);
    int activeEnabledRuleCount() const;
    int countByScope(ShortcutScope scope) const;
    int conflictCount() const;
    std::vector<QString> conflictingRuleIds(const QString &ruleId) const;
    bool isGlobalRuleOverriddenByProject(const QString &ruleId) const;
    bool doesProjectRuleOverrideGlobal(const QString &ruleId) const;

    QString addRule(const ShortcutRule &rule);
    void updateRule(const ShortcutRule &rule);
    void moveRule(const QString &draggedRuleId, const QString &targetRuleId, bool insertAfter);
    void removeRule(const QString &ruleId);
    void clearRules(bool clearGlobal, bool clearProject);
    void clearAllRules();
    void applyPreset(ShortcutPresetKind preset,
                     bool replaceExisting,
                     ShortcutScope targetScope = ShortcutScope::Global);
    void testRuleNow(const QString &ruleId);

    const std::vector<ShortcutLogEntry> &recentLogs() const { return recentLogs_; }
    void clearLogs();

    QString describeRuleAction(const ShortcutRule &rule) const;

    // Helpers estáticos para normalização, validação, exibição e contexto de UI
    static bool normalizeKeyEvent(const QKeyEvent *event, int &outKey, int &outModifiers);
    static bool isForbiddenSystemShortcut(int qtKey, int qtModifiers, QString *reasonOut = nullptr);
    static QString formatKeyCombo(int qtKey, int qtModifiers);
    static QString actionDisplayName(ShortcutActionKind kind);
    static QString actionCategoryId(ShortcutActionKind kind);
    static bool actionUsesTargetInput(ShortcutActionKind kind,
                                      bool *allowPgmOut = nullptr,
                                      bool *allowPvwOut = nullptr);
    static bool actionUsesDskSlot(ShortcutActionKind kind);
    static bool actionUsesBusSlot(ShortcutActionKind kind);
    static bool actionUsesVideoOutputSlot(ShortcutActionKind kind);
    static bool actionUsesMultistreamSlot(ShortcutActionKind kind);
    static bool actionUsesCustomTransition(ShortcutActionKind kind);
    static QStringList availableCustomTransitions();
    static bool actionUsesDurationMs(ShortcutActionKind kind);
    static bool actionIsContinuous(ShortcutActionKind kind);

    static MidiFeedbackProfile feedbackProfileForAction(ShortcutActionKind kind);
    static MidiTallyMode defaultTallyModeForAction(ShortcutActionKind kind);
    static void applyLedPreset(MidiFeedbackOutput &out, MidiLedPreset preset, ShortcutActionKind kind);
    static QString ledPresetLegend(MidiLedPreset preset);
    static QString feedbackOffLabel(ShortcutActionKind kind, MidiTallyMode tallyMode);
    static QString feedbackActiveLabel(ShortcutActionKind kind, MidiTallyMode tallyMode);
    static QString feedbackPvwLabel();
    static QString feedbackPgmLabel();
    static QString formatMidiTrigger(const MidiBinding &binding);
    static QString formatMidiTriggerForRule(const ShortcutRule &rule);
    static QString formatAxisSummaryTag(const ShortcutRule &rule);
    static bool ruleHasAnyLedFeedback(const ShortcutRule &rule);

signals:
    void shortcutsChanged();
    void logsChanged();

private slots:
    void onMidiInputReceived(const MidiMessage &message);
    void onMidiDevicesChanged();
    void onFeedbackStateChanged();
    void onContinuousFeedbackStateChanged();
    void onAllFeedbackStateChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct ObsHotkeyBinding {
        HotkeyManager *manager = nullptr;
        QString ruleId;
        obs_hotkey_id hotkeyId = OBS_INVALID_HOTKEY_ID;
    };

    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onSourceRenamed(void *privateData, calldata_t *cd);
    static void onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData);
    static void onObsHotkeyPressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed);

    static obs_key_combination_t toObsKeyCombination(int qtKey, int qtModifiers);
    static quint64 comboKeyCode(int qtKey, int qtModifiers);
    static void sanitizeRuleKey(ShortcutRule &rule);

    void syncObsHotkeys();
    void unregisterAllObsHotkeys();
    void handleObsHotkeyTriggered(const QString &ruleId);
    bool executeRule(const ShortcutRule &rule,
                     bool bypassDuplicateGuard,
                     const QString &sourceTag,
                     const QString &triggerLabelOverride = QString());

    OBSWeakSource resolveTargetWeak(const ShortcutRule &rule, QString *resolvedNameOut) const;
    void setSceneAudioMuted(const OBSWeakSource &sceneWeak, int mode) const;
    bool isSceneAudioMuted(const OBSWeakSource &sceneWeak) const;
    void connectFeedbackStateSignals();
    int evaluateRuleFeedbackState(const ShortcutRule &rule,
                                  bool &outInPvw,
                                  bool &outInPgm) const;
    void queueSingleLedReassert(const MidiMessage &message);
    void flushSingleLedReasserts();
    bool handleContinuousMidiInput(const MidiMessage &message);
    float readContinuousRuleNormalizedValue(const ShortcutRule &rule) const;
    void scheduleRefreshContinuousFeedback(bool forceResend = false);
    void refreshContinuousMidiFeedback(bool forceResend = false);
    void handleInputRenamed(const QString &oldName, const QString &newName);
    void pruneRemovedCustomTransitionRules();
    void appendLog(const QString &keyText, const QString &actionSummary);

    void saveAllScopes() const;
    void saveGlobalToSettings() const;
    void loadGlobalFromSettings();
    obs_data_t *buildProjectSaveObsData() const;
    void applyLoadedProjectRootData(obs_data_t *root);
    void saveProjectStateToSettings() const;
    bool loadProjectStateFromSettings();
    void clearProjectRulesOnly();

    struct ActiveLedTarget {
        QString portId;
        MidiMessageType type = MidiMessageType::Note;
        int channel = 1;
        int number = 0;
        int lastVelocity = 0;
    };

    struct ReassertLedRequest {
        QString portId;
        MidiMessageType type = MidiMessageType::Note;
        int channel = 1;
        int number = 0;
    };

    struct AxisRuntimeState {
        bool engaged = false;
        bool hasPrev = false;
        float prevMapped = 0.0f;
        float lastApplied = -1.0f;
        qint64 lastPhysicalMoveMs = 0;
        qint64 lastLogMs = 0;
    };

    QPointer<InputManager> inputManager_;
    QPointer<DskEngine> dskEngine_;
    QPointer<AudioBusManager> audioBusManager_;
    QPointer<VideoOutputManager> videoOutputManager_;
    QPointer<VerticalProgramManager> verticalProgramManager_;
    QPointer<MultistreamManager> multistreamManager_;
    QPointer<TriggerManager> triggerManager_;
    QPointer<CenterTransitionPanel> centerTransitionPanel_;
    QPointer<WorkspaceLayoutManager> layoutManager_;
    QPointer<MidiController> midiController_;

    bool globalEnabled_ = true;
    bool onlyInSwitcherMode_ = true;
    bool capturingKey_ = false;
    bool capturingMidi_ = false;
    bool dialogLocateActive_ = false;

    std::vector<ShortcutRule> rules_;
    std::vector<ShortcutLogEntry> recentLogs_;
    std::map<QString, std::unique_ptr<ObsHotkeyBinding>> obsBindings_;
    QHash<QString, qint64> lastFiredMsByRule_;
    QHash<QString, qint64> activePulsesByRule_;
    QHash<QString, ActiveLedTarget> activeLedTargets_;
    std::vector<ReassertLedRequest> pendingReassertLeds_;
    QHash<QString, AxisRuntimeState> axisRuntimeByRule_;

    QTimer *feedbackRefreshTimer_ = nullptr;
    QTimer *pulseTimer_ = nullptr;
    QTimer *midiReassertTimer_ = nullptr;
    QTimer *continuousFeedbackTimer_ = nullptr;
    bool feedbackForcePending_ = false;
    bool continuousFeedbackForcePending_ = false;
    bool feedbackSignalsConnected_ = false;
    bool playlistSignalsConnected_ = false;
    bool centerSignalsConnected_ = false;
    bool multistreamSignalsConnected_ = false;
    bool verticalSignalsConnected_ = false;
    bool layoutSignalsConnected_ = false;

    QString currentProgramSceneName_;
    QString previousProgramSceneName_;

    OBSSignal renameSignal_;
    bool eventFilterInstalled_ = false;
    bool loadedFromObsDataThisCollection_ = false;
    bool inSceneCollectionCleanup_ = false;
    bool initialized_ = false;
    std::atomic<bool> shutDown_{false};
};
