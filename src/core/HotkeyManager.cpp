#include "core/HotkeyManager.hpp"

#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/MultistreamManager.hpp"
#include "core/PlaylistController.hpp"
#include "core/SafeCallback.hpp"
#include "core/TriggerManager.hpp"
#include "core/Validation.hpp"
#include "core/VerticalProgramManager.hpp"
#include "core/VideoOutputManager.hpp"
#include "core/WorkspaceLayoutManager.hpp"
#include "ui/CenterTransitionPanel.hpp"

#include <QAbstractSpinBox>
#include <QApplication>
#include <QByteArray>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDialog>
#include <QEvent>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QKeySequence>
#include <QKeySequenceEdit>
#include <QLineEdit>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QSet>
#include <QSettings>
#include <QTextEdit>
#include <QThread>
#include <QTimer>
#include <QUuid>
#include <QWidget>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <util/base.h>

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kKeyGlobalEnabled = "shortcuts/globalEnabled";
constexpr const char *kKeyOnlySwitcher = "shortcuts/onlyInSwitcherMode";
constexpr const char *kKeyGlobalRulesJson = "shortcuts/rulesJson";
constexpr const char *kSaveRootKey = "inputswitcher_shortcuts_v1";
constexpr int kAllowedModifierMask =
    Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier | Qt::KeypadModifier;
constexpr qint64 kDuplicateFireGuardMs = 80;

bool checkHotkeyMidiEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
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

HotkeyManager *s_activeHotkeyManager = nullptr;
bool s_earlySaveRegistered = false;
QByteArray s_pendingProjectShortcutsJson;

namespace i18n = obs_inputswitcher::i18n;

QString currentObsCollectionRawName(const QString &fallback)
{
    char *raw = obs_frontend_get_current_scene_collection();
    QString name = (raw && *raw) ? QString::fromUtf8(raw) : fallback;
    if (raw) {
        bfree(raw);
    }
    return name;
}

QString currentObsCollectionKey()
{
    // Locale-independent fallback ("default") so saved project shortcuts never split across languages
    return obs_inputswitcher::hashCollectionKeySha256(currentObsCollectionRawName(QStringLiteral("default")));
}

QString legacyObsCollectionKeySha1()
{
    // Legacy pre-i18n fallback used "Padrão" when collection name was empty
    const QString name = currentObsCollectionRawName(QStringLiteral("Padrão"));
    const QByteArray digest = QCryptographicHash::hash(name.toUtf8(), QCryptographicHash::Sha1).toHex();
    return QString::fromLatin1(digest);
}

bool isValidShortcutActionKind(int64_t raw) noexcept
{
    switch (static_cast<ShortcutActionKind>(raw)) {
    case ShortcutActionKind::Cut:
    case ShortcutActionKind::Fade:
    case ShortcutActionKind::Merge:
    case ShortcutActionKind::ReturnToPreviousPgmCut:
    case ShortcutActionKind::ReturnToPreviousPgmFade:
    case ShortcutActionKind::FtbToggle:
    case ShortcutActionKind::TbarControl:
    case ShortcutActionKind::TransitionDuration:
    case ShortcutActionKind::CustomTransition:
    case ShortcutActionKind::PreviewInput:
    case ShortcutActionKind::CutInput:
    case ShortcutActionKind::FadeInput:
    case ShortcutActionKind::MergeInput:
    case ShortcutActionKind::QuickPlayInput:
    case ShortcutActionKind::DskToggle:
    case ShortcutActionKind::DskOnAir:
    case ShortcutActionKind::DskOffAir:
    case ShortcutActionKind::DskClearAll:
    case ShortcutActionKind::DskAssignInput:
    case ShortcutActionKind::AudioToggleMuteInput:
    case ShortcutActionKind::AudioMuteInput:
    case ShortcutActionKind::AudioUnmuteInput:
    case ShortcutActionKind::AudioToggleBusRoute:
    case ShortcutActionKind::AudioToggleAfv:
    case ShortcutActionKind::AudioToggleSoloInput:
    case ShortcutActionKind::AudioBusToggleMute:
    case ShortcutActionKind::AudioBusToggleSolo:
    case ShortcutActionKind::AudioBusToggleMonitor:
    case ShortcutActionKind::AudioClearAllSolo:
    case ShortcutActionKind::MediaTogglePlayPause:
    case ShortcutActionKind::MediaRestart:
    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem:
    case ShortcutActionKind::VideoOutputToggle:
    case ShortcutActionKind::TriggersGlobalToggle:
    case ShortcutActionKind::TriggersResetAll:
    case ShortcutActionKind::ObsRecordingToggle:
    case ShortcutActionKind::ObsStreamingToggle:
    case ShortcutActionKind::ObsReplaySave:
    case ShortcutActionKind::ObsVirtualCamToggle:
    case ShortcutActionKind::MultistreamToggleTarget:
    case ShortcutActionKind::MultistreamStartAll:
    case ShortcutActionKind::MultistreamStopAll:
    case ShortcutActionKind::AudioSetVolumeInput:
    case ShortcutActionKind::AudioBusSetVolume:
    case ShortcutActionKind::VerticalRecordingToggle:
    case ShortcutActionKind::VerticalOverlayToggle:
    case ShortcutActionKind::VerticalPanelToggle:
    case ShortcutActionKind::VerticalSourceModeToggle:
    case ShortcutActionKind::VerticalFramingCycle:
    case ShortcutActionKind::VerticalSafeZoneCycle:
        return true;
    default:
        return false;
    }
}

bool isSensitiveBroadcastAction(ShortcutActionKind kind) noexcept
{
    return kind == ShortcutActionKind::ObsStreamingToggle ||
           kind == ShortcutActionKind::ObsRecordingToggle ||
           kind == ShortcutActionKind::MultistreamToggleTarget ||
           kind == ShortcutActionKind::MultistreamStartAll ||
           kind == ShortcutActionKind::MultistreamStopAll ||
           kind == ShortcutActionKind::VerticalRecordingToggle;
}

QSet<QString> loadLocallyKnownProjectRuleIds()
{
    QSet<QString> known;
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString keyV2 = QStringLiteral("shortcutsProjectStateV2/%1").arg(currentObsCollectionKey());
    QByteArray rawJson = settings.value(keyV2).toByteArray();
    if (rawJson.isEmpty()) {
        const QString legacyKey = QStringLiteral("shortcutsProjectState/%1").arg(legacyObsCollectionKeySha1());
        rawJson = settings.value(legacyKey).toByteArray();
    }
    if (rawJson.isEmpty()) {
        return known;
    }
    OBSDataAutoRelease root = obs_inputswitcher::parseObsJsonBounded(rawJson);
    if (!root) {
        return known;
    }
    OBSDataArrayAutoRelease arr = obs_data_get_array(root.Get(), "project_rules");
    if (!arr) {
        return known;
    }
    const size_t count = obs_inputswitcher::safeClampCount(
        obs_data_array_count(arr.Get()), static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems));
    for (size_t i = 0; i < count; ++i) {
        OBSDataAutoRelease item = obs_data_array_item(arr.Get(), i);
        if (!item) {
            continue;
        }
        const char *rawId = obs_data_get_string(item.Get(), "id");
        if (rawId && *rawId) {
            known.insert(QString::fromUtf8(rawId));
        }
    }
    return known;
}

QString resolveObsSourceName(obs_source_t *src)
{
    if (!src) {
        return {};
    }
    const char *raw = obs_source_get_name(src);
    return (raw && *raw) ? QString::fromUtf8(raw) : QString();
}

void collectMediaSourcesRecursive(obs_scene_t *scene, std::vector<OBSSource> &out, int depth = 0)
{
    if (!scene || depth > 3) {
        return;
    }
    struct Ctx {
        std::vector<OBSSource> *out;
        int depth;
    } ctx{&out, depth};

    auto cb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("HotkeyManager::collectMediaSourcesRecursive", true, [&]() {
            auto *c = static_cast<Ctx *>(param);
            if (!item || !obs_sceneitem_visible(item)) {
                return true;
            }
            if (obs_sceneitem_is_group(item)) {
                if (obs_scene_t *grp = obs_sceneitem_group_get_scene(item)) {
                    collectMediaSourcesRecursive(grp, *c->out, c->depth + 1);
                }
                return true;
            }
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            if (obs_scene_t *nested = obs_scene_from_source(src)) {
                collectMediaSourcesRecursive(nested, *c->out, c->depth + 1);
                return true;
            }
            if ((obs_source_get_output_flags(src) & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0) {
                const bool exists = std::any_of(c->out->cbegin(), c->out->cend(),
                                                [src](const OBSSource &s) { return s.Get() == src; });
                if (!exists) {
                    c->out->emplace_back(src);
                }
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, cb, &ctx);
}

void collectAudioSourcesRecursive(obs_scene_t *scene, std::vector<OBSSource> &out, int depth = 0)
{
    if (!scene || depth > 3) {
        return;
    }
    struct Ctx {
        std::vector<OBSSource> *out;
        int depth;
    } ctx{&out, depth};

    auto cb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("HotkeyManager::collectAudioSourcesRecursive", true, [&]() {
            auto *c = static_cast<Ctx *>(param);
            if (!item || !obs_sceneitem_visible(item)) {
                return true;
            }
            if (obs_sceneitem_is_group(item)) {
                if (obs_scene_t *grp = obs_sceneitem_group_get_scene(item)) {
                    collectAudioSourcesRecursive(grp, *c->out, c->depth + 1);
                }
                return true;
            }
            obs_source_t *src = obs_sceneitem_get_source(item);
            if (!src) {
                return true;
            }
            if (obs_scene_t *nested = obs_scene_from_source(src)) {
                collectAudioSourcesRecursive(nested, *c->out, c->depth + 1);
                return true;
            }
            if ((obs_source_get_output_flags(src) & OBS_SOURCE_AUDIO) != 0) {
                const bool exists = std::any_of(c->out->cbegin(), c->out->cend(),
                                                [src](const OBSSource &s) { return s.Get() == src; });
                if (!exists) {
                    c->out->emplace_back(src);
                }
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, cb, &ctx);
}

bool isPureModifierKey(int qtKey)
{
    switch (qtKey) {
    case Qt::Key_unknown:
    case 0:
    case Qt::Key_Shift:
    case Qt::Key_Control:
    case Qt::Key_Meta:
    case Qt::Key_Alt:
    case Qt::Key_AltGr:
    case Qt::Key_CapsLock:
    case Qt::Key_NumLock:
    case Qt::Key_ScrollLock:
    case Qt::Key_Super_L:
    case Qt::Key_Super_R:
    case Qt::Key_Hyper_L:
    case Qt::Key_Hyper_R:
    case Qt::Key_Mode_switch:
        return true;
    default:
        return false;
    }
}

int normalizeShiftedDigitFallback(int qtKey)
{
    switch (qtKey) {
    case Qt::Key_Exclam:
        return Qt::Key_1;
    case Qt::Key_At:
        return Qt::Key_2;
    case Qt::Key_NumberSign:
        return Qt::Key_3;
    case Qt::Key_Dollar:
        return Qt::Key_4;
    case Qt::Key_Percent:
        return Qt::Key_5;
    case Qt::Key_AsciiCircum:
    case Qt::Key_diaeresis:
    case Qt::Key_Dead_Diaeresis:
    case Qt::Key_Dead_Circumflex:
        return Qt::Key_6;
    case Qt::Key_Ampersand:
        return Qt::Key_7;
    case Qt::Key_Asterisk:
        return Qt::Key_8;
    case Qt::Key_ParenLeft:
        return Qt::Key_9;
    case Qt::Key_ParenRight:
        return Qt::Key_0;
    default:
        return qtKey;
    }
}

obs_key_t qtKeyToObsKey(int qtKey, int qtModifiers)
{
    const bool isNumpad = (qtModifiers & Qt::KeypadModifier) != 0;

    if (isNumpad) {
        switch (qtKey) {
        case Qt::Key_0:
            return OBS_KEY_NUM0;
        case Qt::Key_1:
            return OBS_KEY_NUM1;
        case Qt::Key_2:
            return OBS_KEY_NUM2;
        case Qt::Key_3:
            return OBS_KEY_NUM3;
        case Qt::Key_4:
            return OBS_KEY_NUM4;
        case Qt::Key_5:
            return OBS_KEY_NUM5;
        case Qt::Key_6:
            return OBS_KEY_NUM6;
        case Qt::Key_7:
            return OBS_KEY_NUM7;
        case Qt::Key_8:
            return OBS_KEY_NUM8;
        case Qt::Key_9:
            return OBS_KEY_NUM9;
        case Qt::Key_Plus:
            return OBS_KEY_NUMPLUS;
        case Qt::Key_Minus:
            return OBS_KEY_NUMMINUS;
        case Qt::Key_Asterisk:
            return OBS_KEY_NUMASTERISK;
        case Qt::Key_Slash:
            return OBS_KEY_NUMSLASH;
        case Qt::Key_Period:
            return OBS_KEY_NUMPERIOD;
        case Qt::Key_Comma:
            return OBS_KEY_NUMCOMMA;
        case Qt::Key_Equal:
            return OBS_KEY_NUMEQUAL;
        case Qt::Key_Enter:
        case Qt::Key_Return:
            return OBS_KEY_ENTER;
        default:
            break;
        }
    }

    if (qtKey >= Qt::Key_0 && qtKey <= Qt::Key_9) {
        return static_cast<obs_key_t>(OBS_KEY_0 + (qtKey - Qt::Key_0));
    }
    if (qtKey >= Qt::Key_A && qtKey <= Qt::Key_Z) {
        return static_cast<obs_key_t>(OBS_KEY_A + (qtKey - Qt::Key_A));
    }
    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F24) {
        return static_cast<obs_key_t>(OBS_KEY_F1 + (qtKey - Qt::Key_F1));
    }

    switch (qtKey) {
    case Qt::Key_Space:
        return OBS_KEY_SPACE;
    case Qt::Key_Return:
        return OBS_KEY_RETURN;
    case Qt::Key_Enter:
        return OBS_KEY_ENTER;
    case Qt::Key_Escape:
        return OBS_KEY_ESCAPE;
    case Qt::Key_Tab:
        return OBS_KEY_TAB;
    case Qt::Key_Backtab:
        return OBS_KEY_BACKTAB;
    case Qt::Key_Backspace:
        return OBS_KEY_BACKSPACE;
    case Qt::Key_Insert:
        return OBS_KEY_INSERT;
    case Qt::Key_Delete:
        return OBS_KEY_DELETE;
    case Qt::Key_Pause:
        return OBS_KEY_PAUSE;
    case Qt::Key_Print:
        return OBS_KEY_PRINT;
    case Qt::Key_Home:
        return OBS_KEY_HOME;
    case Qt::Key_End:
        return OBS_KEY_END;
    case Qt::Key_Left:
        return OBS_KEY_LEFT;
    case Qt::Key_Up:
        return OBS_KEY_UP;
    case Qt::Key_Right:
        return OBS_KEY_RIGHT;
    case Qt::Key_Down:
        return OBS_KEY_DOWN;
    case Qt::Key_PageUp:
        return OBS_KEY_PAGEUP;
    case Qt::Key_PageDown:
        return OBS_KEY_PAGEDOWN;
    case Qt::Key_Comma:
        return OBS_KEY_COMMA;
    case Qt::Key_Period:
        return OBS_KEY_PERIOD;
    case Qt::Key_Minus:
        return OBS_KEY_MINUS;
    case Qt::Key_Plus:
        return OBS_KEY_PLUS;
    case Qt::Key_Equal:
        return OBS_KEY_EQUAL;
    case Qt::Key_Slash:
        return OBS_KEY_SLASH;
    case Qt::Key_Backslash:
        return OBS_KEY_BACKSLASH;
    case Qt::Key_Semicolon:
        return OBS_KEY_SEMICOLON;
    case Qt::Key_Apostrophe:
        return OBS_KEY_APOSTROPHE;
    case Qt::Key_BracketLeft:
        return OBS_KEY_BRACKETLEFT;
    case Qt::Key_BracketRight:
        return OBS_KEY_BRACKETRIGHT;
    case Qt::Key_QuoteLeft:
        return OBS_KEY_QUOTELEFT;
    case Qt::Key_AsciiTilde:
        return OBS_KEY_ASCIITILDE;
    case Qt::Key_Menu:
        return OBS_KEY_MENU;
    default:
        return OBS_KEY_NONE;
    }
}

bool isTextEditingWidgetFocused()
{
    if (QApplication::activePopupWidget() != nullptr || QApplication::activeModalWidget() != nullptr) {
        return true;
    }
    if (qobject_cast<QDialog *>(QApplication::activeWindow()) != nullptr) {
        return true;
    }
    QWidget *focus = QApplication::focusWidget();
    while (focus) {
        if (qobject_cast<QLineEdit *>(focus) ||
            qobject_cast<QTextEdit *>(focus) ||
            qobject_cast<QPlainTextEdit *>(focus) ||
            qobject_cast<QAbstractSpinBox *>(focus) ||
            qobject_cast<QKeySequenceEdit *>(focus)) {
            return true;
        }
        if (auto *combo = qobject_cast<QComboBox *>(focus)) {
            if (combo->isEditable()) {
                return true;
            }
        }
        focus = focus->parentWidget();
    }
    return false;
}

ShortcutRule makePresetRule(int qtKey,
                            int qtModifiers,
                            ShortcutActionKind action,
                            ShortcutScope scope,
                            ShortcutTargetMode targetMode = ShortcutTargetMode::ByPosition,
                            int targetIndex = 1,
                            int actionSlot = 0)
{
    ShortcutRule r;
    r.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    r.enabled = true;
    r.scope = scope;
    r.qtKey = qtKey;
    r.qtModifiers = qtModifiers;
    r.actionKind = action;
    r.targetMode = targetMode;
    r.targetIndex = targetIndex;
    r.actionSlot = actionSlot;
    return r;
}

bool isAlertFeedbackAction(ShortcutActionKind kind) noexcept
{
    return kind == ShortcutActionKind::ObsRecordingToggle ||
           kind == ShortcutActionKind::ObsStreamingToggle ||
           kind == ShortcutActionKind::MultistreamToggleTarget ||
           kind == ShortcutActionKind::MultistreamStartAll ||
           kind == ShortcutActionKind::VerticalRecordingToggle ||
           kind == ShortcutActionKind::FtbToggle;
}

bool midiPortsOverlap(const QString &a, const QString &b)
{
    return a.isEmpty() || b.isEmpty() || a == b;
}

bool midiBindingsOverlap(const MidiBinding &a, const MidiBinding &b)
{
    if (!a.isValid() || !b.isValid() || a.type != b.type || a.channel != b.channel ||
        !midiPortsOverlap(a.portId, b.portId)) {
        return false;
    }
    if (a.type == MidiMessageType::PitchBend) {
        return a.triggerEdge == b.triggerEdge;
    }
    return a.triggerEdge == b.triggerEdge && a.number == b.number;
}

QString midiBindingConflictKey(const MidiBinding &m)
{
    const int num = (m.type == MidiMessageType::PitchBend) ? 0 : m.number;
    return QStringLiteral("%1|%2|%3|%4")
        .arg(static_cast<int>(m.type))
        .arg(static_cast<int>(m.triggerEdge))
        .arg(m.channel)
        .arg(num);
}

QString resolvedFeedbackOutputKey(const QString &portId, MidiMessageType type, int channel, int number)
{
    const int num = (type == MidiMessageType::PitchBend) ? 0 : number;
    return QStringLiteral("%1|%2|%3|%4").arg(portId).arg(static_cast<int>(type)).arg(channel).arg(num);
}

void sanitizeMidiFields(ShortcutRule &rule)
{
    rule.midi.portId = obs_inputswitcher::sanitizeDisplayName(rule.midi.portId, 160);
    rule.midi.type = obs_inputswitcher::safeEnumFromInt(
        static_cast<int64_t>(rule.midi.type),
        MidiMessageType::Note,
        MidiMessageType::PitchBend,
        MidiMessageType::Note);
    rule.midi.triggerEdge = obs_inputswitcher::safeEnumFromInt(
        static_cast<int64_t>(rule.midi.triggerEdge),
        MidiTriggerEdge::Press,
        MidiTriggerEdge::Release,
        MidiTriggerEdge::Press);
    rule.midi.channel = std::clamp(rule.midi.channel, 1, 16);
    rule.midi.number = (rule.midi.type == MidiMessageType::PitchBend)
        ? 0
        : std::clamp(rule.midi.number, 0, 127);

    rule.midiAxis.mode = obs_inputswitcher::safeEnumFromInt(
        static_cast<int64_t>(rule.midiAxis.mode),
        MidiAxisMode::Absolute,
        MidiAxisMode::RelativeOffset64,
        MidiAxisMode::Absolute);
    rule.midiAxis.minPercent = std::clamp(rule.midiAxis.minPercent, 0, 100);
    rule.midiAxis.maxPercent = std::clamp(rule.midiAxis.maxPercent, 0, 100);
    if (rule.midiAxis.minPercent > rule.midiAxis.maxPercent) {
        std::swap(rule.midiAxis.minPercent, rule.midiAxis.maxPercent);
    }
    rule.midiAxis.sensitivity = std::clamp(rule.midiAxis.sensitivity, 10, 400);
    rule.midiAxis.feedbackPortId = obs_inputswitcher::sanitizeDisplayName(rule.midiAxis.feedbackPortId, 160);

    if (HotkeyManager::actionIsContinuous(rule.actionKind)) {
        rule.qtKey = 0;
        rule.qtModifiers = 0;
        rule.feedbackOnly = false;
        rule.midi.triggerEdge = MidiTriggerEdge::Press;
        if (rule.midi.type == MidiMessageType::Note) {
            rule.midi.enabled = false;
        }
        if (rule.actionKind == ShortcutActionKind::TbarControl) {
            rule.midiAxis.mode = MidiAxisMode::Absolute;
        } else if (rule.midi.type == MidiMessageType::PitchBend &&
                   (rule.midiAxis.mode == MidiAxisMode::RelativeTwosComp ||
                    rule.midiAxis.mode == MidiAxisMode::RelativeOffset64)) {
            rule.midiAxis.mode = MidiAxisMode::Absolute;
        }
        rule.midiFeedbacks.clear();
        return;
    }

    if (static_cast<int>(rule.midiFeedbacks.size()) > HotkeyManager::kMaxMidiFeedbacksPerRule) {
        rule.midiFeedbacks.resize(HotkeyManager::kMaxMidiFeedbacksPerRule);
    }
    for (MidiFeedbackOutput &out : rule.midiFeedbacks) {
        out.outputPortId = obs_inputswitcher::sanitizeDisplayName(out.outputPortId, 160);
        out.type = obs_inputswitcher::safeEnumFromInt(
            static_cast<int64_t>(out.type),
            MidiMessageType::Note,
            MidiMessageType::ControlChange,
            MidiMessageType::Note);
        out.channel = std::clamp(out.channel, 1, 16);
        out.number = std::clamp(out.number, 0, 127);
        out.tallyMode = obs_inputswitcher::safeEnumFromInt(
            static_cast<int64_t>(out.tallyMode),
            MidiTallyMode::PvwOnly,
            MidiTallyMode::CombinedPvwPgm,
            HotkeyManager::defaultTallyModeForAction(rule.actionKind));
        out.preset = obs_inputswitcher::safeEnumFromInt(
            static_cast<int64_t>(out.preset),
            MidiLedPreset::MonoBlink,
            MidiLedPreset::LaunchpadClassic,
            MidiLedPreset::MonoBlink);
        out.velocityOff = std::clamp(out.velocityOff, 0, 127);
        out.velocityPvw = std::clamp(out.velocityPvw, 0, 127);
        out.velocityPgm = std::clamp(out.velocityPgm, 0, 127);
        out.velocityActive = std::clamp(out.velocityActive, 0, 127);
    }
}

QJsonObject ruleToJson(const ShortcutRule &r)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("id"), r.id);
    obj.insert(QStringLiteral("enabled"), r.enabled);
    obj.insert(QStringLiteral("scope"), static_cast<int>(r.scope));
    obj.insert(QStringLiteral("qtKey"), r.qtKey);
    obj.insert(QStringLiteral("qtModifiers"), r.qtModifiers);
    obj.insert(QStringLiteral("actionKind"), static_cast<int>(r.actionKind));
    obj.insert(QStringLiteral("targetMode"), static_cast<int>(r.targetMode));
    obj.insert(QStringLiteral("targetIndex"), r.targetIndex);
    obj.insert(QStringLiteral("targetSceneName"), r.targetSceneName);
    if (!r.transitionName.isEmpty()) {
        obj.insert(QStringLiteral("transitionName"), r.transitionName);
    }
    obj.insert(QStringLiteral("actionSlot"), r.actionSlot);
    obj.insert(QStringLiteral("paramMs"), r.paramMs);
    if (r.feedbackOnly) {
        obj.insert(QStringLiteral("feedbackOnly"), true);
    }
    if (r.midi.enabled || !r.midi.portId.isEmpty()) {
        QJsonObject midiObj;
        midiObj.insert(QStringLiteral("enabled"), r.midi.enabled);
        midiObj.insert(QStringLiteral("portId"), r.midi.portId);
        midiObj.insert(QStringLiteral("type"), static_cast<int>(r.midi.type));
        midiObj.insert(QStringLiteral("triggerEdge"), static_cast<int>(r.midi.triggerEdge));
        midiObj.insert(QStringLiteral("channel"), r.midi.channel);
        midiObj.insert(QStringLiteral("number"), r.midi.number);
        obj.insert(QStringLiteral("midi"), midiObj);
    }
    if (HotkeyManager::actionIsContinuous(r.actionKind)) {
        QJsonObject axisObj;
        axisObj.insert(QStringLiteral("mode"), static_cast<int>(r.midiAxis.mode));
        axisObj.insert(QStringLiteral("invert"), r.midiAxis.invert);
        axisObj.insert(QStringLiteral("bidirectionalTbar"), r.midiAxis.bidirectionalTbar);
        axisObj.insert(QStringLiteral("motorFeedback"), r.midiAxis.motorFeedback);
        axisObj.insert(QStringLiteral("minPercent"), r.midiAxis.minPercent);
        axisObj.insert(QStringLiteral("maxPercent"), r.midiAxis.maxPercent);
        axisObj.insert(QStringLiteral("sensitivity"), r.midiAxis.sensitivity);
        if (!r.midiAxis.feedbackPortId.isEmpty()) {
            axisObj.insert(QStringLiteral("feedbackPortId"), r.midiAxis.feedbackPortId);
        }
        obj.insert(QStringLiteral("midiAxis"), axisObj);
    }
    if (!r.midiFeedbacks.empty()) {
        QJsonArray fbArr;
        for (const MidiFeedbackOutput &out : r.midiFeedbacks) {
            QJsonObject fbObj;
            fbObj.insert(QStringLiteral("enabled"), out.enabled);
            fbObj.insert(QStringLiteral("inheritTrigger"), out.inheritTrigger);
            fbObj.insert(QStringLiteral("outputPortId"), out.outputPortId);
            fbObj.insert(QStringLiteral("type"), static_cast<int>(out.type));
            fbObj.insert(QStringLiteral("channel"), out.channel);
            fbObj.insert(QStringLiteral("number"), out.number);
            fbObj.insert(QStringLiteral("tallyMode"), static_cast<int>(out.tallyMode));
            fbObj.insert(QStringLiteral("preset"), static_cast<int>(out.preset));
            fbObj.insert(QStringLiteral("velocityOff"), out.velocityOff);
            fbObj.insert(QStringLiteral("velocityPvw"), out.velocityPvw);
            fbObj.insert(QStringLiteral("velocityPgm"), out.velocityPgm);
            fbObj.insert(QStringLiteral("velocityActive"), out.velocityActive);
            fbArr.append(fbObj);
        }
        obj.insert(QStringLiteral("midiFeedbacks"), fbArr);
    }
    return obj;
}

ShortcutRule ruleFromJson(const QJsonObject &obj, ShortcutScope defaultScope)
{
    ShortcutRule r;
    r.id = obs_inputswitcher::sanitizeDisplayName(obj.value(QStringLiteral("id")).toString(), 64);
    if (r.id.isEmpty()) {
        r.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    r.enabled = obj.value(QStringLiteral("enabled")).toBool(true);
    const int64_t rawScope = obj.contains(QStringLiteral("scope"))
        ? obj.value(QStringLiteral("scope")).toInteger(static_cast<qint64>(defaultScope))
        : static_cast<int64_t>(defaultScope);
    r.scope = obs_inputswitcher::safeEnumFromInt(
        rawScope, ShortcutScope::Global, ShortcutScope::Project, defaultScope);
    r.qtKey = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("qtKey")).toInteger(0), 0, 0x1FFFFFFF);
    r.qtModifiers = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("qtModifiers")).toInteger(0), 0, 0x7FFFFFFF) & kAllowedModifierMask;
    const int64_t rawAction = obj.value(QStringLiteral("actionKind")).toInteger(
        static_cast<qint64>(ShortcutActionKind::PreviewInput));
    r.actionKind = isValidShortcutActionKind(rawAction)
        ? static_cast<ShortcutActionKind>(rawAction)
        : ShortcutActionKind::PreviewInput;
    const int64_t rawTargetMode = obj.value(QStringLiteral("targetMode")).toInteger(
        static_cast<qint64>(ShortcutTargetMode::ByPosition));
    r.targetMode = obs_inputswitcher::safeEnumFromInt(
        rawTargetMode,
        ShortcutTargetMode::ByPosition,
        ShortcutTargetMode::CurrentPreview,
        ShortcutTargetMode::ByPosition);
    r.targetIndex = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("targetIndex")).toInteger(1),
        1,
        HotkeyManager::kMaxPositionTargets);
    r.targetSceneName = obj.value(QStringLiteral("targetSceneName")).toString();
    r.transitionName = obj.value(QStringLiteral("transitionName")).toString();
    r.actionSlot = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("actionSlot")).toInteger(0),
        0,
        std::max<int>(VideoOutputManager::kSlotCount, MultistreamManager::kMaxTargets) - 1);
    r.paramMs = obs_inputswitcher::safeClampInt64ToInt(
        obj.value(QStringLiteral("paramMs")).toInteger(0), 0, 10000);
    r.feedbackOnly = obj.value(QStringLiteral("feedbackOnly")).toBool(false);

    if (obj.value(QStringLiteral("midi")).isObject()) {
        const QJsonObject midiObj = obj.value(QStringLiteral("midi")).toObject();
        r.midi.enabled = midiObj.value(QStringLiteral("enabled")).toBool(false);
        r.midi.portId = midiObj.value(QStringLiteral("portId")).toString();
        r.midi.type = obs_inputswitcher::safeEnumFromInt(
            midiObj.value(QStringLiteral("type")).toInteger(0),
            MidiMessageType::Note,
            MidiMessageType::PitchBend,
            MidiMessageType::Note);
        r.midi.triggerEdge = obs_inputswitcher::safeEnumFromInt(
            midiObj.value(QStringLiteral("triggerEdge")).toInteger(0),
            MidiTriggerEdge::Press,
            MidiTriggerEdge::Release,
            MidiTriggerEdge::Press);
        r.midi.channel = obs_inputswitcher::safeClampInt64ToInt(
            midiObj.value(QStringLiteral("channel")).toInteger(1), 1, 16);
        r.midi.number = obs_inputswitcher::safeClampInt64ToInt(
            midiObj.value(QStringLiteral("number")).toInteger(0), 0, 127);
    }

    if (obj.value(QStringLiteral("midiAxis")).isObject()) {
        const QJsonObject axisObj = obj.value(QStringLiteral("midiAxis")).toObject();
        r.midiAxis.mode = obs_inputswitcher::safeEnumFromInt(
            axisObj.value(QStringLiteral("mode")).toInteger(0),
            MidiAxisMode::Absolute,
            MidiAxisMode::RelativeOffset64,
            MidiAxisMode::Absolute);
        r.midiAxis.invert = axisObj.value(QStringLiteral("invert")).toBool(false);
        r.midiAxis.bidirectionalTbar = axisObj.value(QStringLiteral("bidirectionalTbar")).toBool(true);
        r.midiAxis.motorFeedback = axisObj.value(QStringLiteral("motorFeedback")).toBool(false);
        r.midiAxis.minPercent = obs_inputswitcher::safeClampInt64ToInt(
            axisObj.value(QStringLiteral("minPercent")).toInteger(0), 0, 100);
        r.midiAxis.maxPercent = obs_inputswitcher::safeClampInt64ToInt(
            axisObj.value(QStringLiteral("maxPercent")).toInteger(100), 0, 100);
        r.midiAxis.sensitivity = obs_inputswitcher::safeClampInt64ToInt(
            axisObj.value(QStringLiteral("sensitivity")).toInteger(100), 10, 400);
        r.midiAxis.feedbackPortId = axisObj.value(QStringLiteral("feedbackPortId")).toString();
    }

    if (obj.value(QStringLiteral("midiFeedbacks")).isArray()) {
        const QJsonArray fbArr = obj.value(QStringLiteral("midiFeedbacks")).toArray();
        const qsizetype count = std::min<qsizetype>(fbArr.size(), HotkeyManager::kMaxMidiFeedbacksPerRule);
        for (qsizetype i = 0; i < count; ++i) {
            if (!fbArr.at(i).isObject()) {
                continue;
            }
            const QJsonObject fbObj = fbArr.at(i).toObject();
            MidiFeedbackOutput out;
            out.enabled = fbObj.value(QStringLiteral("enabled")).toBool(false);
            out.inheritTrigger = fbObj.value(QStringLiteral("inheritTrigger")).toBool(true);
            out.outputPortId = fbObj.value(QStringLiteral("outputPortId")).toString();
            out.type = obs_inputswitcher::safeEnumFromInt(
                fbObj.value(QStringLiteral("type")).toInteger(0),
                MidiMessageType::Note,
                MidiMessageType::ControlChange,
                MidiMessageType::Note);
            out.channel = obs_inputswitcher::safeClampInt64ToInt(
                fbObj.value(QStringLiteral("channel")).toInteger(1), 1, 16);
            out.number = obs_inputswitcher::safeClampInt64ToInt(
                fbObj.value(QStringLiteral("number")).toInteger(0), 0, 127);
            out.tallyMode = obs_inputswitcher::safeEnumFromInt(
                fbObj.value(QStringLiteral("tallyMode")).toInteger(
                    static_cast<qint64>(HotkeyManager::defaultTallyModeForAction(r.actionKind))),
                MidiTallyMode::PvwOnly,
                MidiTallyMode::CombinedPvwPgm,
                HotkeyManager::defaultTallyModeForAction(r.actionKind));
            out.preset = obs_inputswitcher::safeEnumFromInt(
                fbObj.value(QStringLiteral("preset")).toInteger(static_cast<qint64>(MidiLedPreset::MonoBlink)),
                MidiLedPreset::MonoBlink,
                MidiLedPreset::LaunchpadClassic,
                MidiLedPreset::MonoBlink);
            out.velocityOff = obs_inputswitcher::safeClampInt64ToInt(
                fbObj.value(QStringLiteral("velocityOff")).toInteger(0), 0, 127);
            out.velocityPvw = obs_inputswitcher::safeClampInt64ToInt(
                fbObj.value(QStringLiteral("velocityPvw")).toInteger(1), 0, 127);
            out.velocityPgm = obs_inputswitcher::safeClampInt64ToInt(
                fbObj.value(QStringLiteral("velocityPgm")).toInteger(2), 0, 127);
            out.velocityActive = obs_inputswitcher::safeClampInt64ToInt(
                fbObj.value(QStringLiteral("velocityActive")).toInteger(1), 0, 127);
            r.midiFeedbacks.push_back(std::move(out));
        }
    }

    sanitizeMidiFields(r);
    return r;
}

void writeRuleToObsData(obs_data_t *obj, const ShortcutRule &r)
{
    if (!obj) {
        return;
    }
    const QByteArray idUtf8 = r.id.toUtf8();
    const QByteArray sceneUtf8 = r.targetSceneName.toUtf8();
    const QByteArray transUtf8 = r.transitionName.toUtf8();

    obs_data_set_string(obj, "id", idUtf8.constData());
    obs_data_set_bool(obj, "enabled", r.enabled);
    obs_data_set_int(obj, "scope", static_cast<int>(r.scope));
    obs_data_set_int(obj, "qt_key", r.qtKey);
    obs_data_set_int(obj, "qt_modifiers", r.qtModifiers);
    obs_data_set_int(obj, "action_kind", static_cast<int>(r.actionKind));
    obs_data_set_int(obj, "target_mode", static_cast<int>(r.targetMode));
    obs_data_set_int(obj, "target_index", r.targetIndex);
    obs_data_set_string(obj, "target_scene", sceneUtf8.constData());
    if (!r.transitionName.isEmpty()) {
        obs_data_set_string(obj, "transition_name", transUtf8.constData());
    }
    obs_data_set_int(obj, "action_slot", r.actionSlot);
    obs_data_set_int(obj, "param_ms", r.paramMs);
    obs_data_set_bool(obj, "feedback_only", r.feedbackOnly);

    if (r.midi.enabled || !r.midi.portId.isEmpty()) {
        OBSDataAutoRelease midiObj = obs_data_create();
        const QByteArray midiPortUtf8 = r.midi.portId.toUtf8();
        obs_data_set_bool(midiObj.Get(), "enabled", r.midi.enabled);
        obs_data_set_string(midiObj.Get(), "port_id", midiPortUtf8.constData());
        obs_data_set_int(midiObj.Get(), "type", static_cast<int>(r.midi.type));
        obs_data_set_int(midiObj.Get(), "trigger_edge", static_cast<int>(r.midi.triggerEdge));
        obs_data_set_int(midiObj.Get(), "channel", r.midi.channel);
        obs_data_set_int(midiObj.Get(), "number", r.midi.number);
        obs_data_set_obj(obj, "midi", midiObj.Get());
    }

    if (HotkeyManager::actionIsContinuous(r.actionKind)) {
        OBSDataAutoRelease axisObj = obs_data_create();
        const QByteArray fbPortUtf8 = r.midiAxis.feedbackPortId.toUtf8();
        obs_data_set_int(axisObj.Get(), "mode", static_cast<int>(r.midiAxis.mode));
        obs_data_set_bool(axisObj.Get(), "invert", r.midiAxis.invert);
        obs_data_set_bool(axisObj.Get(), "bidirectional_tbar", r.midiAxis.bidirectionalTbar);
        obs_data_set_bool(axisObj.Get(), "motor_feedback", r.midiAxis.motorFeedback);
        obs_data_set_int(axisObj.Get(), "min_percent", r.midiAxis.minPercent);
        obs_data_set_int(axisObj.Get(), "max_percent", r.midiAxis.maxPercent);
        obs_data_set_int(axisObj.Get(), "sensitivity", r.midiAxis.sensitivity);
        obs_data_set_string(axisObj.Get(), "feedback_port_id", fbPortUtf8.constData());
        obs_data_set_obj(obj, "midi_axis", axisObj.Get());
    }

    if (!r.midiFeedbacks.empty()) {
        OBSDataArrayAutoRelease fbArr = obs_data_array_create();
        for (const MidiFeedbackOutput &out : r.midiFeedbacks) {
            OBSDataAutoRelease fbObj = obs_data_create();
            const QByteArray outPortUtf8 = out.outputPortId.toUtf8();
            obs_data_set_bool(fbObj.Get(), "enabled", out.enabled);
            obs_data_set_bool(fbObj.Get(), "inherit_trigger", out.inheritTrigger);
            obs_data_set_string(fbObj.Get(), "output_port_id", outPortUtf8.constData());
            obs_data_set_int(fbObj.Get(), "type", static_cast<int>(out.type));
            obs_data_set_int(fbObj.Get(), "channel", out.channel);
            obs_data_set_int(fbObj.Get(), "number", out.number);
            obs_data_set_int(fbObj.Get(), "tally_mode", static_cast<int>(out.tallyMode));
            obs_data_set_int(fbObj.Get(), "preset", static_cast<int>(out.preset));
            obs_data_set_int(fbObj.Get(), "vel_off", out.velocityOff);
            obs_data_set_int(fbObj.Get(), "vel_pvw", out.velocityPvw);
            obs_data_set_int(fbObj.Get(), "vel_pgm", out.velocityPgm);
            obs_data_set_int(fbObj.Get(), "vel_active", out.velocityActive);
            obs_data_array_push_back(fbArr.Get(), fbObj.Get());
        }
        obs_data_set_array(obj, "midi_feedbacks", fbArr.Get());
    }
}

ShortcutRule readRuleFromObsData(obs_data_t *obj)
{
    ShortcutRule r;
    if (!obj) {
        return r;
    }
    r.id = obs_inputswitcher::sanitizeDisplayName(QString::fromUtf8(obs_data_get_string(obj, "id")), 64);
    if (r.id.isEmpty()) {
        r.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    r.enabled = obs_data_has_user_value(obj, "enabled") ? obs_data_get_bool(obj, "enabled") : true;
    r.scope = ShortcutScope::Project;
    r.qtKey = obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(obj, "qt_key"), 0, 0x1FFFFFFF);
    r.qtModifiers = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "qt_modifiers"), 0, 0x7FFFFFFF) & kAllowedModifierMask;
    const int64_t rawAction = obs_data_get_int(obj, "action_kind");
    r.actionKind = isValidShortcutActionKind(rawAction)
        ? static_cast<ShortcutActionKind>(rawAction)
        : ShortcutActionKind::PreviewInput;
    r.targetMode = obs_inputswitcher::safeEnumFromInt(
        obs_data_get_int(obj, "target_mode"),
        ShortcutTargetMode::ByPosition,
        ShortcutTargetMode::CurrentPreview,
        ShortcutTargetMode::ByPosition);
    r.targetIndex = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "target_index"),
        1,
        HotkeyManager::kMaxPositionTargets);
    r.targetSceneName = QString::fromUtf8(obs_data_get_string(obj, "target_scene"));
    r.transitionName = QString::fromUtf8(obs_data_get_string(obj, "transition_name"));
    r.actionSlot = obs_inputswitcher::safeClampInt64ToInt(
        obs_data_get_int(obj, "action_slot"),
        0,
        std::max<int>(VideoOutputManager::kSlotCount, MultistreamManager::kMaxTargets) - 1);
    r.paramMs = obs_inputswitcher::safeClampInt64ToInt(obs_data_get_int(obj, "param_ms"), 0, 10000);
    r.feedbackOnly = obs_data_get_bool(obj, "feedback_only");

    if (OBSDataAutoRelease midiObj = obs_data_get_obj(obj, "midi")) {
        r.midi.enabled = obs_data_get_bool(midiObj.Get(), "enabled");
        r.midi.portId = QString::fromUtf8(obs_data_get_string(midiObj.Get(), "port_id"));
        r.midi.type = obs_inputswitcher::safeEnumFromInt(
            obs_data_get_int(midiObj.Get(), "type"),
            MidiMessageType::Note,
            MidiMessageType::PitchBend,
            MidiMessageType::Note);
        r.midi.triggerEdge = obs_inputswitcher::safeEnumFromInt(
            obs_data_get_int(midiObj.Get(), "trigger_edge"),
            MidiTriggerEdge::Press,
            MidiTriggerEdge::Release,
            MidiTriggerEdge::Press);
        r.midi.channel = obs_inputswitcher::safeClampInt64ToInt(
            obs_data_get_int(midiObj.Get(), "channel"), 1, 16);
        r.midi.number = obs_inputswitcher::safeClampInt64ToInt(
            obs_data_get_int(midiObj.Get(), "number"), 0, 127);
    }

    if (OBSDataAutoRelease axisObj = obs_data_get_obj(obj, "midi_axis")) {
        r.midiAxis.mode = obs_inputswitcher::safeEnumFromInt(
            obs_data_get_int(axisObj.Get(), "mode"),
            MidiAxisMode::Absolute,
            MidiAxisMode::RelativeOffset64,
            MidiAxisMode::Absolute);
        r.midiAxis.invert = obs_data_get_bool(axisObj.Get(), "invert");
        r.midiAxis.bidirectionalTbar = obs_data_has_user_value(axisObj.Get(), "bidirectional_tbar")
            ? obs_data_get_bool(axisObj.Get(), "bidirectional_tbar")
            : true;
        r.midiAxis.motorFeedback = obs_data_get_bool(axisObj.Get(), "motor_feedback");
        r.midiAxis.minPercent = obs_data_get_int(axisObj.Get(), "min_percent");
        r.midiAxis.maxPercent = obs_data_has_user_value(axisObj.Get(), "max_percent")
            ? obs_data_get_int(axisObj.Get(), "max_percent")
            : 100;
        r.midiAxis.sensitivity = obs_data_has_user_value(axisObj.Get(), "sensitivity")
            ? obs_data_get_int(axisObj.Get(), "sensitivity")
            : 100;
        r.midiAxis.feedbackPortId = QString::fromUtf8(obs_data_get_string(axisObj.Get(), "feedback_port_id"));
    }

    if (OBSDataArrayAutoRelease fbArr = obs_data_get_array(obj, "midi_feedbacks")) {
        const size_t count = obs_inputswitcher::safeClampCount(
            obs_data_array_count(fbArr.Get()), static_cast<size_t>(HotkeyManager::kMaxMidiFeedbacksPerRule));
        for (size_t i = 0; i < count; ++i) {
            OBSDataAutoRelease fbObj = obs_data_array_item(fbArr.Get(), i);
            if (!fbObj) {
                continue;
            }
            MidiFeedbackOutput out;
            out.enabled = obs_data_get_bool(fbObj.Get(), "enabled");
            out.inheritTrigger = obs_data_has_user_value(fbObj.Get(), "inherit_trigger")
                ? obs_data_get_bool(fbObj.Get(), "inherit_trigger")
                : true;
            out.outputPortId = QString::fromUtf8(obs_data_get_string(fbObj.Get(), "output_port_id"));
            out.type = obs_inputswitcher::safeEnumFromInt(
                obs_data_get_int(fbObj.Get(), "type"),
                MidiMessageType::Note,
                MidiMessageType::ControlChange,
                MidiMessageType::Note);
            out.channel = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_get_int(fbObj.Get(), "channel"), 1, 16);
            out.number = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_get_int(fbObj.Get(), "number"), 0, 127);
            out.tallyMode = obs_data_has_user_value(fbObj.Get(), "tally_mode")
                ? obs_inputswitcher::safeEnumFromInt(
                      obs_data_get_int(fbObj.Get(), "tally_mode"),
                      MidiTallyMode::PvwOnly,
                      MidiTallyMode::CombinedPvwPgm,
                      HotkeyManager::defaultTallyModeForAction(r.actionKind))
                : HotkeyManager::defaultTallyModeForAction(r.actionKind);
            out.preset = obs_inputswitcher::safeEnumFromInt(
                obs_data_get_int(fbObj.Get(), "preset"),
                MidiLedPreset::MonoBlink,
                MidiLedPreset::LaunchpadClassic,
                MidiLedPreset::MonoBlink);
            out.velocityOff = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_get_int(fbObj.Get(), "vel_off"), 0, 127);
            out.velocityPvw = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_get_int(fbObj.Get(), "vel_pvw"), 0, 127);
            out.velocityPgm = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_get_int(fbObj.Get(), "vel_pgm"), 0, 127);
            out.velocityActive = obs_inputswitcher::safeClampInt64ToInt(
                obs_data_get_int(fbObj.Get(), "vel_active"), 0, 127);
            r.midiFeedbacks.push_back(std::move(out));
        }
    }

    sanitizeMidiFields(r);
    return r;
}

bool rulesLogicallyMatch(const ShortcutRule &a, const ShortcutRule &b)
{
    if (a.scope != b.scope || a.qtKey != b.qtKey || a.qtModifiers != b.qtModifiers) {
        return false;
    }
    if (a.midi.enabled != b.midi.enabled ||
        a.midi.type != b.midi.type ||
        a.midi.triggerEdge != b.midi.triggerEdge ||
        a.midi.channel != b.midi.channel ||
        a.midi.number != b.midi.number ||
        a.midi.portId != b.midi.portId) {
        return false;
    }
    if (a.actionKind != b.actionKind || a.actionSlot != b.actionSlot) {
        return false;
    }
    if (HotkeyManager::actionUsesCustomTransition(a.actionKind)) {
        return a.transitionName == b.transitionName;
    }
    if (a.targetMode != b.targetMode) {
        return false;
    }
    if (a.targetMode == ShortcutTargetMode::ByPosition) {
        return a.targetIndex == b.targetIndex;
    }
    if (a.targetMode == ShortcutTargetMode::ByName) {
        return a.targetSceneName == b.targetSceneName;
    }
    return true;
}

} // namespace

void HotkeyManager::registerEarlySaveCallback()
{
    if (s_earlySaveRegistered) {
        return;
    }
    obs_frontend_add_save_callback(&HotkeyManager::onEarlySaveCallback, nullptr);
    s_earlySaveRegistered = true;
}

void HotkeyManager::unregisterEarlySaveCallback()
{
    if (s_earlySaveRegistered) {
        obs_frontend_remove_save_callback(&HotkeyManager::onEarlySaveCallback, nullptr);
        s_earlySaveRegistered = false;
    }
    s_activeHotkeyManager = nullptr;
    s_pendingProjectShortcutsJson.clear();
}

QString HotkeyManager::currentProjectName()
{
    return currentObsCollectionRawName(i18n::tr("Common.Default"));
}

HotkeyManager::HotkeyManager(QObject *parent)
    : QObject(parent)
{
}

HotkeyManager::~HotkeyManager()
{
    shutdown();
}

void HotkeyManager::setInputManager(InputManager *inputManager)
{
    inputManager_ = inputManager;
}

void HotkeyManager::setDskEngine(DskEngine *dskEngine)
{
    dskEngine_ = dskEngine;
}

void HotkeyManager::setAudioBusManager(AudioBusManager *audioBusManager)
{
    audioBusManager_ = audioBusManager;
}

void HotkeyManager::setVideoOutputManager(VideoOutputManager *videoOutputManager)
{
    videoOutputManager_ = videoOutputManager;
}

VideoOutputManager *HotkeyManager::videoOutputManager() const
{
    return videoOutputManager_.data();
}

void HotkeyManager::setVerticalProgramManager(VerticalProgramManager *verticalProgramManager)
{
    if (verticalProgramManager_ == verticalProgramManager) {
        return;
    }
    verticalProgramManager_ = verticalProgramManager;
    verticalSignalsConnected_ = false;
    if (initialized_) {
        connectFeedbackStateSignals();
        scheduleRefreshMidiFeedback(false);
    }
}

void HotkeyManager::setMultistreamManager(MultistreamManager *multistreamManager)
{
    if (multistreamManager_ == multistreamManager) {
        return;
    }
    multistreamManager_ = multistreamManager;
    multistreamSignalsConnected_ = false;
    if (initialized_) {
        connectFeedbackStateSignals();
        scheduleRefreshMidiFeedback(false);
    }
}

MultistreamManager *HotkeyManager::multistreamManager() const
{
    return multistreamManager_.data();
}

void HotkeyManager::setTriggerManager(TriggerManager *triggerManager)
{
    triggerManager_ = triggerManager;
}

void HotkeyManager::setCenterTransitionPanel(CenterTransitionPanel *panel)
{
    centerTransitionPanel_ = panel;
    if (initialized_) {
        connectFeedbackStateSignals();
        scheduleRefreshMidiFeedback(false);
    }
}

void HotkeyManager::setLayoutManager(WorkspaceLayoutManager *layoutManager)
{
    if (layoutManager_ == layoutManager) {
        return;
    }
    layoutManager_ = layoutManager;
    layoutSignalsConnected_ = false;
    if (initialized_) {
        connectFeedbackStateSignals();
        scheduleRefreshMidiFeedback(false);
    }
}

void HotkeyManager::setMidiController(MidiController *midiController)
{
    if (midiController_ == midiController) {
        return;
    }
    midiController_ = midiController;
    if (midiController_) {
        connect(midiController_,
                &MidiController::midiInputReceived,
                this,
                &HotkeyManager::onMidiInputReceived,
                Qt::UniqueConnection);
        connect(midiController_,
                &MidiController::devicesChanged,
                this,
                &HotkeyManager::onMidiDevicesChanged,
                Qt::UniqueConnection);
    }
    if (initialized_) {
        scheduleRefreshMidiFeedback(true);
    }
}

void HotkeyManager::initialize()
{
    if (initialized_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    initialized_ = true;
    s_activeHotkeyManager = this;

    if (!feedbackRefreshTimer_) {
        feedbackRefreshTimer_ = new QTimer(this);
        feedbackRefreshTimer_->setSingleShot(true);
        feedbackRefreshTimer_->setInterval(0);
        connect(feedbackRefreshTimer_, &QTimer::timeout, this, [this]() {
            const bool force = feedbackForcePending_;
            feedbackForcePending_ = false;
            refreshAllMidiFeedback(force);
        });
    }
    if (!pulseTimer_) {
        pulseTimer_ = new QTimer(this);
        pulseTimer_->setSingleShot(true);
        pulseTimer_->setInterval(300);
        connect(pulseTimer_, &QTimer::timeout, this, [this]() {
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            for (auto it = activePulsesByRule_.begin(); it != activePulsesByRule_.end();) {
                if (it.value() <= nowMs) {
                    it = activePulsesByRule_.erase(it);
                } else {
                    ++it;
                }
            }
            refreshAllMidiFeedback(false);
            if (!activePulsesByRule_.isEmpty()) {
                pulseTimer_->start(120);
            }
        });
    }
    if (!midiReassertTimer_) {
        midiReassertTimer_ = new QTimer(this);
        midiReassertTimer_->setSingleShot(true);
        midiReassertTimer_->setInterval(30);
        connect(midiReassertTimer_, &QTimer::timeout, this, &HotkeyManager::flushSingleLedReasserts);
    }
    if (!continuousFeedbackTimer_) {
        continuousFeedbackTimer_ = new QTimer(this);
        continuousFeedbackTimer_->setSingleShot(true);
        continuousFeedbackTimer_->setInterval(16);
        connect(continuousFeedbackTimer_, &QTimer::timeout, this, [this]() {
            const bool force = continuousFeedbackForcePending_;
            continuousFeedbackForcePending_ = false;
            refreshContinuousMidiFeedback(force);
        });
    }

    registerEarlySaveCallback();
    loadGlobalFromSettings();

    if (!s_pendingProjectShortcutsJson.isEmpty()) {
        QString parseErr;
        OBSDataAutoRelease parsed = obs_inputswitcher::parseObsJsonBounded(
            s_pendingProjectShortcutsJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
        s_pendingProjectShortcutsJson.clear();
        if (parsed) {
            applyLoadedProjectRootData(parsed.Get());
            loadedFromObsDataThisCollection_ = true;
        } else if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid pending project shortcuts JSON: %s",
                 parseErr.toUtf8().constData());
        }
    }

    if (!loadedFromObsDataThisCollection_) {
        loadProjectStateFromSettings();
    }

    if (qApp && !eventFilterInstalled_) {
        qApp->installEventFilter(this);
        eventFilterInstalled_ = true;
    }

    obs_frontend_add_event_callback(&HotkeyManager::onFrontendEvent, this);
    if (signal_handler_t *sh = obs_get_signal_handler()) {
        renameSignal_.Connect(sh, "source_rename", &HotkeyManager::onSourceRenamed, this);
    }

    connectFeedbackStateSignals();

    OBSSourceAutoRelease pgmSrc = obs_frontend_get_current_scene();
    currentProgramSceneName_ = resolveObsSourceName(pgmSrc.Get());

    syncObsHotkeys();
    scheduleRefreshMidiFeedback(true);
    emit shortcutsChanged();
}

void HotkeyManager::shutdown()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    saveAllScopes();
    shutDown_.store(true, std::memory_order_release);
    capturingKey_ = false;
    capturingMidi_ = false;

    if (feedbackRefreshTimer_) {
        feedbackRefreshTimer_->stop();
    }
    if (pulseTimer_) {
        pulseTimer_->stop();
    }
    if (midiReassertTimer_) {
        midiReassertTimer_->stop();
    }
    if (continuousFeedbackTimer_) {
        continuousFeedbackTimer_->stop();
    }
    activePulsesByRule_.clear();
    pendingReassertLeds_.clear();
    axisRuntimeByRule_.clear();

    if (midiController_) {
        midiController_->turnOffAllManagedLeds();
    }

    if (s_activeHotkeyManager == this) {
        s_activeHotkeyManager = nullptr;
    }

    if (eventFilterInstalled_ && qApp) {
        qApp->removeEventFilter(this);
        eventFilterInstalled_ = false;
    }

    if (initialized_) {
        obs_frontend_remove_event_callback(&HotkeyManager::onFrontendEvent, this);
        initialized_ = false;
    }
    renameSignal_.Disconnect();

    unregisterAllObsHotkeys();
}

void HotkeyManager::setGlobalEnabled(bool enabled)
{
    if (globalEnabled_ == enabled) {
        return;
    }
    globalEnabled_ = enabled;
    saveGlobalToSettings();
    emit shortcutsChanged();
}

void HotkeyManager::setOnlyInSwitcherMode(bool onlySwitcher)
{
    if (onlyInSwitcherMode_ == onlySwitcher) {
        return;
    }
    onlyInSwitcherMode_ = onlySwitcher;
    saveGlobalToSettings();
    emit shortcutsChanged();
}

void HotkeyManager::setCapturingKey(bool capturing)
{
    capturingKey_ = capturing;
}

void HotkeyManager::setCapturingMidi(bool capturing)
{
    capturingMidi_ = capturing;
}

void HotkeyManager::setDialogLocateActive(bool active)
{
    dialogLocateActive_ = active;
}

std::vector<QString> HotkeyManager::findRuleIdsByMidi(MidiMessageType type,
                                                      int channel,
                                                      int number,
                                                      const QString &portId) const
{
    std::vector<QString> projectIds;
    std::vector<QString> globalIds;
    for (const auto &r : rules_) {
        if (!r.midi.isValid()) {
            continue;
        }
        const bool numberMatches = (type == MidiMessageType::PitchBend) || (r.midi.number == number);
        if (r.midi.type == type &&
            r.midi.channel == channel &&
            numberMatches &&
            (r.midi.portId.isEmpty() || portId.isEmpty() || r.midi.portId == portId)) {
            if (r.scope == ShortcutScope::Project) {
                projectIds.push_back(r.id);
            } else {
                globalIds.push_back(r.id);
            }
        }
    }
    projectIds.insert(projectIds.end(), globalIds.cbegin(), globalIds.cend());
    return projectIds;
}

std::vector<QString> HotkeyManager::findRuleIdsByKey(int qtKey, int qtModifiers) const
{
    std::vector<QString> projectIds;
    std::vector<QString> globalIds;
    if (qtKey == 0) {
        return {};
    }
    const quint64 target = comboKeyCode(qtKey, qtModifiers);
    for (const auto &r : rules_) {
        if (r.qtKey != 0 && comboKeyCode(r.qtKey, r.qtModifiers) == target) {
            if (r.scope == ShortcutScope::Project) {
                projectIds.push_back(r.id);
            } else {
                globalIds.push_back(r.id);
            }
        }
    }
    projectIds.insert(projectIds.end(), globalIds.cbegin(), globalIds.cend());
    return projectIds;
}

bool HotkeyManager::isForbiddenSystemShortcut(int qtKey, int qtModifiers, QString *reasonOut)
{
    auto setReason = [reasonOut](const QString &text) {
        if (reasonOut) {
            *reasonOut = text;
        }
    };

    if (qtKey == 0) {
        return false;
    }

    const int cleanMods = qtModifiers & (Qt::ControlModifier | Qt::ShiftModifier | Qt::AltModifier | Qt::MetaModifier);

    if (qtKey == Qt::Key_Escape && cleanMods == 0) {
        setReason(i18n::tr("Shortcuts.Forbidden.Esc"));
        return true;
    }

    if (qtKey == Qt::Key_Q && (cleanMods & Qt::ControlModifier) != 0 &&
        (cleanMods & (Qt::AltModifier | Qt::MetaModifier)) == 0) {
        setReason(i18n::tr("Shortcuts.Forbidden.QuitObs"));
        return true;
    }

    if ((qtKey == Qt::Key_W &&
         (cleanMods == Qt::ControlModifier || cleanMods == (Qt::ControlModifier | Qt::ShiftModifier))) ||
        (qtKey == Qt::Key_F4 &&
         (cleanMods == Qt::AltModifier || cleanMods == (Qt::AltModifier | Qt::ShiftModifier) ||
          cleanMods == Qt::ControlModifier)) ||
        ((qtKey == Qt::Key_Q || qtKey == Qt::Key_W) && cleanMods == Qt::MetaModifier)) {
        setReason(i18n::tr("Shortcuts.Forbidden.CloseWindow"));
        return true;
    }

    if (((qtKey == Qt::Key_Tab || qtKey == Qt::Key_Backtab || qtKey == Qt::Key_Escape ||
          qtKey == Qt::Key_Space || qtKey == Qt::Key_F1 || qtKey == Qt::Key_F2) &&
         (cleanMods & Qt::AltModifier) != 0) ||
        ((qtKey == Qt::Key_Tab || qtKey == Qt::Key_Backtab || qtKey == Qt::Key_D || qtKey == Qt::Key_E ||
          qtKey == Qt::Key_L || qtKey == Qt::Key_R || qtKey == Qt::Key_V || qtKey == Qt::Key_X ||
          qtKey == Qt::Key_Space) &&
         (cleanMods & Qt::MetaModifier) != 0)) {
        setReason(i18n::tr("Shortcuts.Forbidden.OsReserved"));
        return true;
    }

    if ((((qtKey == Qt::Key_Delete || qtKey == Qt::Key_Backspace ||
           qtKey == Qt::Key_L || qtKey == Qt::Key_T || qtKey == Qt::Key_Escape) &&
          (cleanMods & Qt::ControlModifier) != 0 && (cleanMods & Qt::AltModifier) != 0)) ||
        (qtKey == Qt::Key_Escape && (cleanMods & Qt::ControlModifier) != 0 && (cleanMods & Qt::ShiftModifier) != 0)) {
        setReason(i18n::tr("Shortcuts.Forbidden.OsCritical"));
        return true;
    }

    if (qtKey >= Qt::Key_F1 && qtKey <= Qt::Key_F12 &&
        (cleanMods & Qt::ControlModifier) != 0 && (cleanMods & Qt::AltModifier) != 0) {
        setReason(i18n::tr("Shortcuts.Forbidden.TtySwitch"));
        return true;
    }

    if ((cleanMods == Qt::ControlModifier &&
         (qtKey == Qt::Key_C || qtKey == Qt::Key_V || qtKey == Qt::Key_X ||
          qtKey == Qt::Key_Z || qtKey == Qt::Key_Y || qtKey == Qt::Key_A)) ||
        (cleanMods == (Qt::ControlModifier | Qt::ShiftModifier) &&
         (qtKey == Qt::Key_C || qtKey == Qt::Key_V || qtKey == Qt::Key_X || qtKey == Qt::Key_Z))) {
        setReason(i18n::tr("Shortcuts.Forbidden.StandardEdit"));
        return true;
    }

    switch (qtKey) {
    case Qt::Key_Print:
    case Qt::Key_SysReq:
    case Qt::Key_PowerOff:
    case Qt::Key_PowerDown:
    case Qt::Key_Sleep:
    case Qt::Key_Suspend:
    case Qt::Key_Hibernate:
    case Qt::Key_WakeUp:
    case Qt::Key_ScreenSaver:
        setReason(i18n::tr("Shortcuts.Forbidden.ReservedKey"));
        return true;
    default:
        break;
    }

    return false;
}

void HotkeyManager::sanitizeRuleKey(ShortcutRule &rule)
{
    if (isForbiddenSystemShortcut(rule.qtKey, rule.qtModifiers)) {
        rule.qtKey = 0;
        rule.qtModifiers = 0;
    }
}

ShortcutRule HotkeyManager::ruleById(const QString &ruleId) const
{
    for (const auto &r : rules_) {
        if (r.id == ruleId) {
            return r;
        }
    }
    return {};
}

int HotkeyManager::activeEnabledRuleCount() const
{
    int count = 0;
    for (const auto &r : rules_) {
        if (r.enabled && (r.qtKey != 0 || r.midi.isValid() || ruleHasAnyLedFeedback(r))) {
            ++count;
        }
    }
    return count;
}

int HotkeyManager::countByScope(ShortcutScope scope) const
{
    int count = 0;
    for (const auto &r : rules_) {
        if (r.scope == scope) {
            ++count;
        }
    }
    return count;
}

quint64 HotkeyManager::comboKeyCode(int qtKey, int qtModifiers)
{
    const quint64 k = static_cast<quint32>(qtKey);
    const quint64 m = static_cast<quint32>(qtModifiers & kAllowedModifierMask);
    return (m << 32) | k;
}

int HotkeyManager::conflictCount() const
{
    QHash<quint64, int> freqGlobal;
    QHash<quint64, int> freqProject;
    QHash<QString, int> midiFreqGlobal;
    QHash<QString, int> midiFreqProject;
    for (const auto &r : rules_) {
        if (!r.enabled || r.feedbackOnly) {
            continue;
        }
        if (r.qtKey != 0) {
            const quint64 code = comboKeyCode(r.qtKey, r.qtModifiers);
            if (r.scope == ShortcutScope::Project) {
                freqProject[code] = freqProject.value(code, 0) + 1;
            } else {
                freqGlobal[code] = freqGlobal.value(code, 0) + 1;
            }
        }
        if (r.midi.isValid()) {
            const QString mKey = midiBindingConflictKey(r.midi);
            if (r.scope == ShortcutScope::Project) {
                midiFreqProject[mKey] = midiFreqProject.value(mKey, 0) + 1;
            } else {
                midiFreqGlobal[mKey] = midiFreqGlobal.value(mKey, 0) + 1;
            }
        }
    }
    int duplicates = 0;
    for (auto it = freqGlobal.cbegin(); it != freqGlobal.cend(); ++it) {
        if (it.value() > 1) {
            ++duplicates;
        }
    }
    for (auto it = freqProject.cbegin(); it != freqProject.cend(); ++it) {
        if (it.value() > 1) {
            ++duplicates;
        }
    }
    for (auto it = midiFreqGlobal.cbegin(); it != midiFreqGlobal.cend(); ++it) {
        if (it.value() > 1) {
            ++duplicates;
        }
    }
    for (auto it = midiFreqProject.cbegin(); it != midiFreqProject.cend(); ++it) {
        if (it.value() > 1) {
            ++duplicates;
        }
    }
    return duplicates;
}

std::vector<QString> HotkeyManager::conflictingRuleIds(const QString &ruleId) const
{
    std::vector<QString> conflicts;
    const ShortcutRule target = ruleById(ruleId);
    if (!target.enabled || target.feedbackOnly || (target.qtKey == 0 && !target.midi.isValid())) {
        return conflicts;
    }
    const quint64 targetCode = (target.qtKey != 0) ? comboKeyCode(target.qtKey, target.qtModifiers) : 0;
    for (const auto &r : rules_) {
        if (r.id == ruleId || r.scope != target.scope || !r.enabled || r.feedbackOnly) {
            continue;
        }
        const bool keyConflict = (target.qtKey != 0 && r.qtKey != 0 &&
                                  comboKeyCode(r.qtKey, r.qtModifiers) == targetCode);
        const bool midiConflict = midiBindingsOverlap(target.midi, r.midi);
        if (keyConflict || midiConflict) {
            conflicts.push_back(r.id);
        }
    }
    return conflicts;
}

bool HotkeyManager::isGlobalRuleOverriddenByProject(const QString &ruleId) const
{
    const ShortcutRule target = ruleById(ruleId);
    if (target.scope != ShortcutScope::Global || !target.enabled || target.feedbackOnly ||
        (target.qtKey == 0 && !target.midi.isValid())) {
        return false;
    }
    const quint64 code = (target.qtKey != 0) ? comboKeyCode(target.qtKey, target.qtModifiers) : 0;
    for (const auto &r : rules_) {
        if (r.scope != ShortcutScope::Project || !r.enabled || r.feedbackOnly) {
            continue;
        }
        const bool keyMatch = (target.qtKey != 0 && r.qtKey != 0 &&
                               comboKeyCode(r.qtKey, r.qtModifiers) == code);
        const bool midiMatch = midiBindingsOverlap(target.midi, r.midi);
        if (keyMatch || midiMatch) {
            return true;
        }
    }
    return false;
}

bool HotkeyManager::doesProjectRuleOverrideGlobal(const QString &ruleId) const
{
    const ShortcutRule target = ruleById(ruleId);
    if (target.scope != ShortcutScope::Project || !target.enabled || target.feedbackOnly ||
        (target.qtKey == 0 && !target.midi.isValid())) {
        return false;
    }
    const quint64 code = (target.qtKey != 0) ? comboKeyCode(target.qtKey, target.qtModifiers) : 0;
    for (const auto &r : rules_) {
        if (r.scope != ShortcutScope::Global || !r.enabled || r.feedbackOnly) {
            continue;
        }
        const bool keyMatch = (target.qtKey != 0 && r.qtKey != 0 &&
                               comboKeyCode(r.qtKey, r.qtModifiers) == code);
        const bool midiMatch = midiBindingsOverlap(target.midi, r.midi);
        if (keyMatch || midiMatch) {
            return true;
        }
    }
    return false;
}

QString HotkeyManager::addRule(const ShortcutRule &rule)
{
    ShortcutRule copy = rule;
    if (copy.id.isEmpty()) {
        copy.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    }
    copy.qtModifiers &= kAllowedModifierMask;
    sanitizeRuleKey(copy);
    copy.targetIndex = std::clamp(copy.targetIndex, 1, kMaxPositionTargets);
    copy.actionSlot = std::clamp(
        copy.actionSlot, 0, std::max<int>(VideoOutputManager::kSlotCount, MultistreamManager::kMaxTargets) - 1);
    copy.paramMs = std::clamp(copy.paramMs, 0, 10000);
    sanitizeMidiFields(copy);

    rules_.push_back(copy);
    saveAllScopes();
    syncObsHotkeys();
    scheduleRefreshMidiFeedback(false);
    emit shortcutsChanged();
    return copy.id;
}

void HotkeyManager::updateRule(const ShortcutRule &rule)
{
    for (auto &r : rules_) {
        if (r.id == rule.id) {
            r = rule;
            r.qtModifiers &= kAllowedModifierMask;
            sanitizeRuleKey(r);
            r.targetIndex = std::clamp(r.targetIndex, 1, kMaxPositionTargets);
            r.actionSlot = std::clamp(
                r.actionSlot, 0, std::max<int>(VideoOutputManager::kSlotCount, MultistreamManager::kMaxTargets) - 1);
            r.paramMs = std::clamp(r.paramMs, 0, 10000);
            sanitizeMidiFields(r);
            axisRuntimeByRule_.remove(r.id);
            saveAllScopes();
            syncObsHotkeys();
            scheduleRefreshMidiFeedback(false);
            emit shortcutsChanged();
            return;
        }
    }
}

void HotkeyManager::moveRule(const QString &draggedRuleId, const QString &targetRuleId, bool insertAfter)
{
    if (draggedRuleId.isEmpty() || targetRuleId.isEmpty() || draggedRuleId == targetRuleId) {
        return;
    }

    auto draggedIt = std::find_if(rules_.begin(), rules_.end(), [&](const ShortcutRule &r) {
        return r.id == draggedRuleId;
    });
    const bool hasTarget = std::any_of(rules_.cbegin(), rules_.cend(), [&](const ShortcutRule &r) {
        return r.id == targetRuleId;
    });
    if (draggedIt == rules_.end() || !hasTarget) {
        return;
    }

    ShortcutRule moved = std::move(*draggedIt);
    rules_.erase(draggedIt);

    auto targetIt = std::find_if(rules_.begin(), rules_.end(), [&](const ShortcutRule &r) {
        return r.id == targetRuleId;
    });
    if (targetIt == rules_.end()) {
        rules_.push_back(std::move(moved));
    } else {
        auto insertIt = insertAfter ? std::next(targetIt) : targetIt;
        rules_.insert(insertIt, std::move(moved));
    }

    saveAllScopes();
    scheduleRefreshMidiFeedback(false);
    emit shortcutsChanged();
}

void HotkeyManager::removeRule(const QString &ruleId)
{
    const auto oldSize = rules_.size();
    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(), [&ruleId](const ShortcutRule &r) {
            return r.id == ruleId;
        }),
        rules_.end());
    if (rules_.size() != oldSize) {
        lastFiredMsByRule_.remove(ruleId);
        activePulsesByRule_.remove(ruleId);
        axisRuntimeByRule_.remove(ruleId);
        saveAllScopes();
        syncObsHotkeys();
        scheduleRefreshMidiFeedback(false);
        emit shortcutsChanged();
    }
}

void HotkeyManager::clearRules(bool clearGlobal, bool clearProject)
{
    const auto oldSize = rules_.size();
    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(), [clearGlobal, clearProject](const ShortcutRule &r) {
            return (r.scope == ShortcutScope::Global && clearGlobal) ||
                   (r.scope == ShortcutScope::Project && clearProject);
        }),
        rules_.end());
    if (rules_.size() != oldSize) {
        lastFiredMsByRule_.clear();
        activePulsesByRule_.clear();
        axisRuntimeByRule_.clear();
        saveAllScopes();
        syncObsHotkeys();
        scheduleRefreshMidiFeedback(false);
        emit shortcutsChanged();
    }
}

void HotkeyManager::clearAllRules()
{
    clearRules(true, true);
}

void HotkeyManager::applyPreset(ShortcutPresetKind preset, bool replaceExisting, ShortcutScope targetScope)
{
    std::vector<ShortcutRule> presetRules;

    switch (preset) {
    case ShortcutPresetKind::BroadcastStandard:
        for (int i = 1; i <= 9; ++i) {
            presetRules.push_back(makePresetRule(
                Qt::Key_0 + i, 0, ShortcutActionKind::PreviewInput, targetScope, ShortcutTargetMode::ByPosition, i));
        }
        for (int i = 1; i <= 9; ++i) {
            presetRules.push_back(makePresetRule(
                Qt::Key_0 + i, Qt::ShiftModifier, ShortcutActionKind::CutInput, targetScope, ShortcutTargetMode::ByPosition, i));
        }
        presetRules.push_back(makePresetRule(
            Qt::Key_Space, 0, ShortcutActionKind::Fade, targetScope, ShortcutTargetMode::CurrentPreview));
        presetRules.push_back(makePresetRule(
            Qt::Key_Return, 0, ShortcutActionKind::Cut, targetScope, ShortcutTargetMode::CurrentPreview));
        presetRules.push_back(makePresetRule(
            Qt::Key_M, 0, ShortcutActionKind::Merge, targetScope, ShortcutTargetMode::CurrentPreview));
        presetRules.push_back(makePresetRule(
            Qt::Key_Backspace, 0, ShortcutActionKind::ReturnToPreviousPgmCut, targetScope, ShortcutTargetMode::CurrentProgram));
        for (int d = 0; d < 4; ++d) {
            presetRules.push_back(makePresetRule(
                Qt::Key_F1 + d, 0, ShortcutActionKind::DskToggle, targetScope, ShortcutTargetMode::ByPosition, 1, d));
        }
        presetRules.push_back(makePresetRule(
            Qt::Key_F5, 0, ShortcutActionKind::DskClearAll, targetScope, ShortcutTargetMode::CurrentProgram));
        presetRules.push_back(makePresetRule(
            Qt::Key_F12, 0, ShortcutActionKind::FtbToggle, targetScope, ShortcutTargetMode::CurrentProgram));
        break;

    case ShortcutPresetKind::QuickPreview1To9:
        for (int i = 1; i <= 9; ++i) {
            presetRules.push_back(makePresetRule(
                Qt::Key_0 + i, 0, ShortcutActionKind::PreviewInput, targetScope, ShortcutTargetMode::ByPosition, i));
        }
        break;

    case ShortcutPresetKind::NumpadDirectCut:
        for (int i = 1; i <= 9; ++i) {
            presetRules.push_back(makePresetRule(
                Qt::Key_0 + i, Qt::KeypadModifier, ShortcutActionKind::CutInput, targetScope, ShortcutTargetMode::ByPosition, i));
        }
        presetRules.push_back(makePresetRule(
            Qt::Key_Plus, Qt::KeypadModifier, ShortcutActionKind::Fade, targetScope, ShortcutTargetMode::CurrentPreview));
        presetRules.push_back(makePresetRule(
            Qt::Key_Enter, Qt::KeypadModifier, ShortcutActionKind::Cut, targetScope, ShortcutTargetMode::CurrentPreview));
        presetRules.push_back(makePresetRule(
            Qt::Key_Minus, Qt::KeypadModifier, ShortcutActionKind::ReturnToPreviousPgmCut, targetScope, ShortcutTargetMode::CurrentProgram));
        break;

    case ShortcutPresetKind::AudioAndPlaylist:
        presetRules.push_back(makePresetRule(
            Qt::Key_M, Qt::AltModifier, ShortcutActionKind::AudioBusToggleMute, targetScope, ShortcutTargetMode::CurrentProgram, 1, 0));
        presetRules.push_back(makePresetRule(
            Qt::Key_A, Qt::AltModifier, ShortcutActionKind::AudioBusToggleMute, targetScope, ShortcutTargetMode::CurrentProgram, 1, 1));
        presetRules.push_back(makePresetRule(
            Qt::Key_B, Qt::AltModifier, ShortcutActionKind::AudioBusToggleMute, targetScope, ShortcutTargetMode::CurrentProgram, 1, 2));
        presetRules.push_back(makePresetRule(
            Qt::Key_C, Qt::AltModifier, ShortcutActionKind::AudioBusToggleMute, targetScope, ShortcutTargetMode::CurrentProgram, 1, 3));
        presetRules.push_back(makePresetRule(
            Qt::Key_D, Qt::AltModifier, ShortcutActionKind::AudioBusToggleMute, targetScope, ShortcutTargetMode::CurrentProgram, 1, 4));
        presetRules.push_back(makePresetRule(
            Qt::Key_E, Qt::AltModifier, ShortcutActionKind::AudioBusToggleMute, targetScope, ShortcutTargetMode::CurrentProgram, 1, 5));
        presetRules.push_back(makePresetRule(
            Qt::Key_S, Qt::AltModifier, ShortcutActionKind::AudioClearAllSolo, targetScope, ShortcutTargetMode::CurrentProgram));
        presetRules.push_back(makePresetRule(
            Qt::Key_PageDown, 0, ShortcutActionKind::PlaylistNextItem, targetScope, ShortcutTargetMode::CurrentProgram));
        presetRules.push_back(makePresetRule(
            Qt::Key_PageUp, 0, ShortcutActionKind::PlaylistPrevItem, targetScope, ShortcutTargetMode::CurrentProgram));
        presetRules.push_back(makePresetRule(
            Qt::Key_P, 0, ShortcutActionKind::MediaTogglePlayPause, targetScope, ShortcutTargetMode::CurrentProgram));
        break;
    }

    if (replaceExisting) {
        rules_.erase(
            std::remove_if(rules_.begin(), rules_.end(), [targetScope](const ShortcutRule &existing) {
                return existing.scope == targetScope;
            }),
            rules_.end());
        for (auto &cand : presetRules) {
            sanitizeRuleKey(cand);
            rules_.push_back(std::move(cand));
        }
        lastFiredMsByRule_.clear();
    } else {
        for (auto &cand : presetRules) {
            sanitizeRuleKey(cand);
            const bool alreadyPresent = std::any_of(rules_.begin(), rules_.end(), [&cand](const ShortcutRule &existing) {
                return rulesLogicallyMatch(existing, cand);
            });
            if (!alreadyPresent) {
                rules_.push_back(std::move(cand));
            }
        }
    }

    saveAllScopes();
    syncObsHotkeys();
    scheduleRefreshMidiFeedback(false);
    emit shortcutsChanged();
}

void HotkeyManager::testRuleNow(const QString &ruleId)
{
    for (const auto &r : rules_) {
        if (r.id == ruleId) {
            const QString triggerLbl = (r.qtKey != 0)
                ? formatKeyCombo(r.qtKey, r.qtModifiers)
                : (r.midi.isValid() ? formatMidiTrigger(r.midi) : QString());
            executeRule(r, true, i18n::tr("Shortcuts.Source.Test"), triggerLbl);
            return;
        }
    }
}

void HotkeyManager::clearLogs()
{
    if (recentLogs_.empty()) {
        return;
    }
    recentLogs_.clear();
    emit logsChanged();
}

bool HotkeyManager::normalizeKeyEvent(const QKeyEvent *event, int &outKey, int &outModifiers)
{
    if (!event) {
        return false;
    }

    int key = event->key();
    if (isPureModifierKey(key)) {
        return false;
    }

    int mods = static_cast<int>(event->modifiers()) & kAllowedModifierMask;

    // Distingue Numpad Enter do Return principal
    if (key == Qt::Key_Enter) {
        mods |= Qt::KeypadModifier;
    }

    // Normaliza fileira numérica superior (inclusive ABNT2 e Shift+1..9 -> 1..9)
    if ((mods & Qt::KeypadModifier) == 0) {
#if defined(Q_OS_LINUX)
        const quint32 scan = event->nativeScanCode();
        if (scan >= 10 && scan <= 18) {
            key = Qt::Key_1 + static_cast<int>(scan - 10);
        } else if (scan == 19) {
            key = Qt::Key_0;
        } else if ((mods & Qt::ShiftModifier) != 0) {
            key = normalizeShiftedDigitFallback(key);
        }
#elif defined(Q_OS_WIN)
        const quint32 scan = event->nativeScanCode();
        if (scan >= 0x02u && scan <= 0x0Au) {
            key = Qt::Key_1 + static_cast<int>(scan - 0x02u);
        } else if (scan == 0x0Bu) {
            key = Qt::Key_0;
        } else if ((mods & Qt::ShiftModifier) != 0) {
            key = normalizeShiftedDigitFallback(key);
        }
#else
        if ((mods & Qt::ShiftModifier) != 0) {
            key = normalizeShiftedDigitFallback(key);
        }
#endif
    }

    outKey = key;
    outModifiers = mods;
    return true;
}

QString HotkeyManager::formatKeyCombo(int qtKey, int qtModifiers)
{
    if (qtKey == 0 || isPureModifierKey(qtKey)) {
        return i18n::tr("Shortcuts.Key.None");
    }

    QStringList parts;
    if ((qtModifiers & Qt::ControlModifier) != 0) {
        parts << QStringLiteral("Ctrl");
    }
    if ((qtModifiers & Qt::ShiftModifier) != 0) {
        parts << QStringLiteral("Shift");
    }
    if ((qtModifiers & Qt::AltModifier) != 0) {
        parts << QStringLiteral("Alt");
    }
    if ((qtModifiers & Qt::MetaModifier) != 0) {
        parts << QStringLiteral("Meta");
    }

    const bool keypad = (qtModifiers & Qt::KeypadModifier) != 0;
    QString keyLabel;

    switch (qtKey) {
    case Qt::Key_Space:
        keyLabel = i18n::tr("Shortcuts.Key.Space");
        break;
    case Qt::Key_Return:
        keyLabel = keypad ? QStringLiteral("Num Enter") : QStringLiteral("Enter");
        break;
    case Qt::Key_Enter:
        keyLabel = QStringLiteral("Num Enter");
        break;
    case Qt::Key_Backspace:
        keyLabel = QStringLiteral("Backspace");
        break;
    case Qt::Key_Tab:
    case Qt::Key_Backtab:
        keyLabel = QStringLiteral("Tab");
        break;
    case Qt::Key_Escape:
        keyLabel = QStringLiteral("Esc");
        break;
    case Qt::Key_Delete:
        keyLabel = keypad ? QStringLiteral("Num Del") : QStringLiteral("Del");
        break;
    case Qt::Key_Insert:
        keyLabel = keypad ? QStringLiteral("Num Ins") : QStringLiteral("Ins");
        break;
    case Qt::Key_PageUp:
        keyLabel = keypad ? QStringLiteral("Num PgUp") : QStringLiteral("PgUp");
        break;
    case Qt::Key_PageDown:
        keyLabel = keypad ? QStringLiteral("Num PgDn") : QStringLiteral("PgDn");
        break;
    default: {
        QString seq = QKeySequence(qtKey).toString(QKeySequence::NativeText);
        if (seq.isEmpty()) {
            seq = QStringLiteral("Key#%1").arg(qtKey);
        }
        keyLabel = keypad ? (QStringLiteral("Num ") + seq) : seq;
        break;
    }
    }

    parts << keyLabel;
    return parts.join(QStringLiteral("+"));
}

QString HotkeyManager::actionDisplayName(ShortcutActionKind kind)
{
    switch (kind) {
    case ShortcutActionKind::Cut:
        return i18n::tr("Shortcuts.Action.Cut");
    case ShortcutActionKind::Fade:
        return i18n::tr("Shortcuts.Action.Fade");
    case ShortcutActionKind::Merge:
        return i18n::tr("Shortcuts.Action.Merge");
    case ShortcutActionKind::ReturnToPreviousPgmCut:
        return i18n::tr("Shortcuts.Action.ReturnCut");
    case ShortcutActionKind::ReturnToPreviousPgmFade:
        return i18n::tr("Shortcuts.Action.ReturnFade");
    case ShortcutActionKind::FtbToggle:
        return i18n::tr("Shortcuts.Action.Ftb");
    case ShortcutActionKind::TbarControl:
        return i18n::tr("Shortcuts.Action.TbarControl");
    case ShortcutActionKind::TransitionDuration:
        return i18n::tr("Shortcuts.Action.TransitionDuration");
    case ShortcutActionKind::CustomTransition:
        return i18n::tr("Shortcuts.Action.CustomTransition");

    case ShortcutActionKind::PreviewInput:
        return i18n::tr("Shortcuts.Action.SendToPreview");
    case ShortcutActionKind::CutInput:
        return i18n::tr("Shortcuts.Action.CutToProgram");
    case ShortcutActionKind::FadeInput:
        return i18n::tr("Shortcuts.Action.FadeToProgram");
    case ShortcutActionKind::MergeInput:
        return i18n::tr("Shortcuts.Action.MergeToProgram");
    case ShortcutActionKind::QuickPlayInput:
        return i18n::tr("Shortcuts.Action.QuickPlay");

    case ShortcutActionKind::DskToggle:
        return i18n::tr("Shortcuts.Action.DskToggle");
    case ShortcutActionKind::DskOnAir:
        return i18n::tr("Shortcuts.Action.DskOn");
    case ShortcutActionKind::DskOffAir:
        return i18n::tr("Shortcuts.Action.DskOff");
    case ShortcutActionKind::DskClearAll:
        return i18n::tr("Shortcuts.Action.DskAllOff");
    case ShortcutActionKind::DskAssignInput:
        return i18n::tr("Shortcuts.Action.DskAssign");

    case ShortcutActionKind::AudioToggleMuteInput:
        return i18n::tr("Shortcuts.Action.InputMuteToggle");
    case ShortcutActionKind::AudioMuteInput:
        return i18n::tr("Shortcuts.Action.InputMute");
    case ShortcutActionKind::AudioUnmuteInput:
        return i18n::tr("Shortcuts.Action.InputUnmute");
    case ShortcutActionKind::AudioToggleBusRoute:
        return i18n::tr("Shortcuts.Action.InputBusToggle");
    case ShortcutActionKind::AudioToggleAfv:
        return i18n::tr("Shortcuts.Action.InputAfvToggle");
    case ShortcutActionKind::AudioToggleSoloInput:
        return i18n::tr("Shortcuts.Action.InputSoloToggle");
    case ShortcutActionKind::AudioBusToggleMute:
        return i18n::tr("Shortcuts.Action.BusMuteToggle");
    case ShortcutActionKind::AudioBusToggleSolo:
        return i18n::tr("Shortcuts.Action.BusSoloToggle");
    case ShortcutActionKind::AudioBusToggleMonitor:
        return i18n::tr("Shortcuts.Action.BusMonitorToggle");
    case ShortcutActionKind::AudioClearAllSolo:
        return i18n::tr("Shortcuts.Action.ClearAllSolos");

    case ShortcutActionKind::MediaTogglePlayPause:
        return i18n::tr("Shortcuts.Action.MediaPlayPause");
    case ShortcutActionKind::MediaRestart:
        return i18n::tr("Shortcuts.Action.MediaRestart");
    case ShortcutActionKind::PlaylistNextItem:
        return i18n::tr("Shortcuts.Action.PlaylistNext");
    case ShortcutActionKind::PlaylistPrevItem:
        return i18n::tr("Shortcuts.Action.PlaylistPrev");

    case ShortcutActionKind::VideoOutputToggle:
        return i18n::tr("Shortcuts.Action.VideoOutputToggle");
    case ShortcutActionKind::TriggersGlobalToggle:
        return i18n::tr("Shortcuts.Action.TriggersToggle");
    case ShortcutActionKind::TriggersResetAll:
        return i18n::tr("Shortcuts.Action.TriggersResetAll");
    case ShortcutActionKind::ObsRecordingToggle:
        return i18n::tr("Shortcuts.Action.ObsRecordingToggle");
    case ShortcutActionKind::ObsStreamingToggle:
        return i18n::tr("Shortcuts.Action.ObsStreamingToggle");
    case ShortcutActionKind::ObsReplaySave:
        return i18n::tr("Shortcuts.Action.ObsReplayBuffer");
    case ShortcutActionKind::ObsVirtualCamToggle:
        return i18n::tr("Shortcuts.Action.ObsVirtualCamToggle");
    case ShortcutActionKind::MultistreamToggleTarget:
        return i18n::tr("Shortcuts.Action.MultistreamToggleTarget");
    case ShortcutActionKind::MultistreamStartAll:
        return i18n::tr("Shortcuts.Action.MultistreamStartAll");
    case ShortcutActionKind::MultistreamStopAll:
        return i18n::tr("Shortcuts.Action.MultistreamStopAll");

    case ShortcutActionKind::AudioSetVolumeInput:
        return i18n::tr("Shortcuts.Action.AudioSetVolumeInput");
    case ShortcutActionKind::AudioBusSetVolume:
        return i18n::tr("Shortcuts.Action.AudioBusSetVolume");

    case ShortcutActionKind::VerticalRecordingToggle:
        return i18n::tr("Shortcuts.Action.VerticalRecordingToggle");
    case ShortcutActionKind::VerticalOverlayToggle:
        return i18n::tr("Shortcuts.Action.VerticalOverlayToggle");
    case ShortcutActionKind::VerticalPanelToggle:
        return i18n::tr("Shortcuts.Action.VerticalPanelToggle");
    case ShortcutActionKind::VerticalSourceModeToggle:
        return i18n::tr("Shortcuts.Action.VerticalSourceModeToggle");
    case ShortcutActionKind::VerticalFramingCycle:
        return i18n::tr("Shortcuts.Action.VerticalFramingCycle");
    case ShortcutActionKind::VerticalSafeZoneCycle:
        return i18n::tr("Shortcuts.Action.VerticalSafeZoneCycle");
    }
    return i18n::tr("Shortcuts.Action.Unknown");
}

QString HotkeyManager::actionCategoryId(ShortcutActionKind kind)
{
    switch (kind) {
    case ShortcutActionKind::Cut:
    case ShortcutActionKind::Fade:
    case ShortcutActionKind::Merge:
    case ShortcutActionKind::ReturnToPreviousPgmCut:
    case ShortcutActionKind::ReturnToPreviousPgmFade:
    case ShortcutActionKind::FtbToggle:
    case ShortcutActionKind::CustomTransition:
        return QStringLiteral("transitions");

    case ShortcutActionKind::TbarControl:
    case ShortcutActionKind::TransitionDuration:
    case ShortcutActionKind::AudioSetVolumeInput:
    case ShortcutActionKind::AudioBusSetVolume:
        return QStringLiteral("faders");

    case ShortcutActionKind::PreviewInput:
    case ShortcutActionKind::CutInput:
    case ShortcutActionKind::FadeInput:
    case ShortcutActionKind::MergeInput:
    case ShortcutActionKind::QuickPlayInput:
        return QStringLiteral("inputs");

    case ShortcutActionKind::DskToggle:
    case ShortcutActionKind::DskOnAir:
    case ShortcutActionKind::DskOffAir:
    case ShortcutActionKind::DskClearAll:
    case ShortcutActionKind::DskAssignInput:
        return QStringLiteral("dsk");

    case ShortcutActionKind::AudioToggleMuteInput:
    case ShortcutActionKind::AudioMuteInput:
    case ShortcutActionKind::AudioUnmuteInput:
    case ShortcutActionKind::AudioToggleBusRoute:
    case ShortcutActionKind::AudioToggleAfv:
    case ShortcutActionKind::AudioToggleSoloInput:
    case ShortcutActionKind::AudioBusToggleMute:
    case ShortcutActionKind::AudioBusToggleSolo:
    case ShortcutActionKind::AudioBusToggleMonitor:
    case ShortcutActionKind::AudioClearAllSolo:
        return QStringLiteral("audio");

    case ShortcutActionKind::MediaTogglePlayPause:
    case ShortcutActionKind::MediaRestart:
    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem:
        return QStringLiteral("media");

    case ShortcutActionKind::VideoOutputToggle:
    case ShortcutActionKind::TriggersGlobalToggle:
    case ShortcutActionKind::TriggersResetAll:
    case ShortcutActionKind::ObsRecordingToggle:
    case ShortcutActionKind::ObsStreamingToggle:
    case ShortcutActionKind::ObsReplaySave:
    case ShortcutActionKind::ObsVirtualCamToggle:
    case ShortcutActionKind::MultistreamToggleTarget:
    case ShortcutActionKind::MultistreamStartAll:
    case ShortcutActionKind::MultistreamStopAll:
    case ShortcutActionKind::VerticalRecordingToggle:
    case ShortcutActionKind::VerticalOverlayToggle:
    case ShortcutActionKind::VerticalPanelToggle:
    case ShortcutActionKind::VerticalSourceModeToggle:
    case ShortcutActionKind::VerticalFramingCycle:
    case ShortcutActionKind::VerticalSafeZoneCycle:
        return QStringLiteral("system");
    }
    return QStringLiteral("system");
}

bool HotkeyManager::actionUsesTargetInput(ShortcutActionKind kind, bool *allowPgmOut, bool *allowPvwOut)
{
    if (allowPgmOut) {
        *allowPgmOut = false;
    }
    if (allowPvwOut) {
        *allowPvwOut = false;
    }

    switch (kind) {
    case ShortcutActionKind::PreviewInput:
    case ShortcutActionKind::CutInput:
    case ShortcutActionKind::FadeInput:
    case ShortcutActionKind::MergeInput:
    case ShortcutActionKind::QuickPlayInput:
    case ShortcutActionKind::DskAssignInput:
        return true;

    case ShortcutActionKind::AudioToggleMuteInput:
    case ShortcutActionKind::AudioMuteInput:
    case ShortcutActionKind::AudioUnmuteInput:
    case ShortcutActionKind::AudioToggleBusRoute:
    case ShortcutActionKind::AudioToggleAfv:
    case ShortcutActionKind::AudioToggleSoloInput:
    case ShortcutActionKind::AudioSetVolumeInput:
    case ShortcutActionKind::MediaTogglePlayPause:
    case ShortcutActionKind::MediaRestart:
    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem:
        if (allowPgmOut) {
            *allowPgmOut = true;
        }
        if (allowPvwOut) {
            *allowPvwOut = true;
        }
        return true;

    default:
        return false;
    }
}

bool HotkeyManager::actionUsesDskSlot(ShortcutActionKind kind)
{
    switch (kind) {
    case ShortcutActionKind::DskToggle:
    case ShortcutActionKind::DskOnAir:
    case ShortcutActionKind::DskOffAir:
    case ShortcutActionKind::DskAssignInput:
        return true;
    default:
        return false;
    }
}

bool HotkeyManager::actionUsesBusSlot(ShortcutActionKind kind)
{
    switch (kind) {
    case ShortcutActionKind::AudioToggleBusRoute:
    case ShortcutActionKind::AudioBusToggleMute:
    case ShortcutActionKind::AudioBusToggleSolo:
    case ShortcutActionKind::AudioBusToggleMonitor:
    case ShortcutActionKind::AudioBusSetVolume:
        return true;
    default:
        return false;
    }
}

bool HotkeyManager::actionUsesVideoOutputSlot(ShortcutActionKind kind)
{
    return kind == ShortcutActionKind::VideoOutputToggle;
}

bool HotkeyManager::actionUsesMultistreamSlot(ShortcutActionKind kind)
{
    return kind == ShortcutActionKind::MultistreamToggleTarget;
}

bool HotkeyManager::actionUsesCustomTransition(ShortcutActionKind kind)
{
    return kind == ShortcutActionKind::CustomTransition;
}

QStringList HotkeyManager::availableCustomTransitions()
{
    QStringList names;
    struct obs_frontend_source_list list = {};
    obs_frontend_get_transitions(&list);
    for (size_t i = 0; i < list.sources.num; ++i) {
        obs_source_t *src = list.sources.array[i];
        if (!src || !obs_source_configurable(src)) {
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

bool HotkeyManager::actionUsesDurationMs(ShortcutActionKind kind)
{
    return kind == ShortcutActionKind::Fade ||
           kind == ShortcutActionKind::FadeInput ||
           kind == ShortcutActionKind::ReturnToPreviousPgmFade ||
           kind == ShortcutActionKind::CustomTransition;
}

bool HotkeyManager::actionIsContinuous(ShortcutActionKind kind)
{
    return kind == ShortcutActionKind::AudioSetVolumeInput ||
           kind == ShortcutActionKind::AudioBusSetVolume ||
           kind == ShortcutActionKind::TbarControl ||
           kind == ShortcutActionKind::TransitionDuration;
}

MidiFeedbackProfile HotkeyManager::feedbackProfileForAction(ShortcutActionKind kind)
{
    switch (kind) {
    case ShortcutActionKind::PreviewInput:
    case ShortcutActionKind::CutInput:
    case ShortcutActionKind::FadeInput:
    case ShortcutActionKind::MergeInput:
    case ShortcutActionKind::QuickPlayInput:
        return MidiFeedbackProfile::InputTally;

    case ShortcutActionKind::Cut:
    case ShortcutActionKind::Fade:
    case ShortcutActionKind::Merge:
    case ShortcutActionKind::CustomTransition:
    case ShortcutActionKind::ReturnToPreviousPgmCut:
    case ShortcutActionKind::ReturnToPreviousPgmFade:
    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem:
    case ShortcutActionKind::TriggersResetAll:
    case ShortcutActionKind::ObsReplaySave:
    case ShortcutActionKind::MultistreamStopAll:
    case ShortcutActionKind::VerticalFramingCycle:
    case ShortcutActionKind::VerticalSafeZoneCycle:
        return MidiFeedbackProfile::MomentaryPulse;

    default:
        return MidiFeedbackProfile::BinaryState;
    }
}

MidiTallyMode HotkeyManager::defaultTallyModeForAction(ShortcutActionKind kind)
{
    if (kind == ShortcutActionKind::PreviewInput) {
        return MidiTallyMode::PvwOnly;
    }
    return MidiTallyMode::PgmOnly;
}

void HotkeyManager::applyLedPreset(MidiFeedbackOutput &out, MidiLedPreset preset, ShortcutActionKind kind)
{
    auto isPositiveGreenAction = [](ShortcutActionKind k) -> bool {
        switch (k) {
        case ShortcutActionKind::PreviewInput:
        case ShortcutActionKind::MediaTogglePlayPause:
        case ShortcutActionKind::MediaRestart:
        case ShortcutActionKind::AudioUnmuteInput:
            return true;
        default:
            return false;
        }
    };
    auto isYellowAccentAction = [](ShortcutActionKind k) -> bool {
        switch (k) {
        case ShortcutActionKind::DskToggle:
        case ShortcutActionKind::DskOnAir:
        case ShortcutActionKind::DskClearAll:
        case ShortcutActionKind::AudioToggleAfv:
        case ShortcutActionKind::AudioToggleSoloInput:
        case ShortcutActionKind::AudioBusToggleSolo:
        case ShortcutActionKind::AudioBusToggleMonitor:
        case ShortcutActionKind::VerticalOverlayToggle:
        case ShortcutActionKind::VerticalPanelToggle:
            return true;
        default:
            return false;
        }
    };

    out.preset = preset;
    switch (preset) {
    case MidiLedPreset::MonoBlink:
        out.velocityOff = 0;
        out.velocityPvw = 1;
        out.velocityPgm = (out.tallyMode == MidiTallyMode::CombinedPvwPgm) ? 2 : 1;
        out.velocityActive = isAlertFeedbackAction(kind) ? 2 : 1;
        break;
    case MidiLedPreset::GenericOnOff:
        out.velocityOff = 0;
        out.velocityPvw = 127;
        out.velocityPgm = 127;
        out.velocityActive = 127;
        break;
    case MidiLedPreset::BehringerXTouchMini:
        out.velocityOff = 0;
        out.velocityPvw = 2; // On
        out.velocityPgm = (out.tallyMode == MidiTallyMode::CombinedPvwPgm) ? 1 : 2; // Blink in combined to distinguish
        out.velocityActive = isAlertFeedbackAction(kind) ? 1 : 2;
        break;
    case MidiLedPreset::AkaiApcMini:
        out.velocityOff = 0;
        out.velocityPvw = 1; // Green
        out.velocityPgm = 3; // Red
        out.velocityActive = isPositiveGreenAction(kind) ? 1 : (isYellowAccentAction(kind) ? 5 : 3);
        break;
    case MidiLedPreset::AkaiApcMiniMk2:
        out.velocityOff = 0;
        out.velocityPvw = 21; // Green
        out.velocityPgm = 5;  // Red
        out.velocityActive = isPositiveGreenAction(kind) ? 21 : (isYellowAccentAction(kind) ? 13 : 5);
        break;
    case MidiLedPreset::Launchpad:
        out.velocityOff = 0;
        out.velocityPvw = 21; // Green
        out.velocityPgm = 5;  // Red
        out.velocityActive = isPositiveGreenAction(kind) ? 21 : (isYellowAccentAction(kind) ? 13 : 5);
        break;
    case MidiLedPreset::LaunchpadClassic:
        out.velocityOff = 12; // Off
        out.velocityPvw = 60; // Green
        out.velocityPgm = 15; // Red
        out.velocityActive = isPositiveGreenAction(kind) ? 60 : (isYellowAccentAction(kind) ? 63 : 15);
        break;
    case MidiLedPreset::Custom:
        break;
    }
}

QString HotkeyManager::ledPresetLegend(MidiLedPreset preset)
{
    switch (preset) {
    case MidiLedPreset::MonoBlink:
        return i18n::tr("Shortcuts.LED.Legend.MonoBlink");
    case MidiLedPreset::GenericOnOff:
        return i18n::tr("Shortcuts.LED.Legend.GenericOnOff");
    case MidiLedPreset::BehringerXTouchMini:
        return i18n::tr("Shortcuts.LED.Legend.BehringerXTouchMini");
    case MidiLedPreset::AkaiApcMini:
        return i18n::tr("Shortcuts.LED.Legend.AkaiApcMini");
    case MidiLedPreset::AkaiApcMiniMk2:
        return i18n::tr("Shortcuts.LED.Legend.AkaiApcMiniMk2");
    case MidiLedPreset::Launchpad:
        return i18n::tr("Shortcuts.LED.Legend.Launchpad");
    case MidiLedPreset::LaunchpadClassic:
        return i18n::tr("Shortcuts.LED.Legend.LaunchpadClassic");
    case MidiLedPreset::Custom:
    default:
        return i18n::tr("Shortcuts.LED.Legend.Custom");
    }
}

QString HotkeyManager::feedbackOffLabel(ShortcutActionKind kind, MidiTallyMode tallyMode)
{
    if (feedbackProfileForAction(kind) == MidiFeedbackProfile::InputTally) {
        switch (tallyMode) {
        case MidiTallyMode::PvwOnly:
            return i18n::tr("Shortcuts.LED.State.OutOfPvw");
        case MidiTallyMode::PgmOnly:
            return i18n::tr("Shortcuts.LED.State.OutOfPgm");
        case MidiTallyMode::CombinedPvwPgm:
            return i18n::tr("Shortcuts.LED.State.Inactive");
        }
    }

    switch (kind) {
    case ShortcutActionKind::AudioToggleMuteInput:
    case ShortcutActionKind::AudioMuteInput:
    case ShortcutActionKind::AudioUnmuteInput:
        return i18n::tr("Shortcuts.LED.State.Unmuted");
    case ShortcutActionKind::AudioBusToggleMute:
        return i18n::tr("Shortcuts.LED.State.BusOpen");
    case ShortcutActionKind::DskToggle:
    case ShortcutActionKind::DskOnAir:
    case ShortcutActionKind::DskOffAir:
        return i18n::tr("Shortcuts.LED.State.DskOffAir");
    case ShortcutActionKind::DskClearAll:
    case ShortcutActionKind::AudioClearAllSolo:
        return i18n::tr("Shortcuts.LED.State.NoneActive");
    case ShortcutActionKind::ObsRecordingToggle:
    case ShortcutActionKind::VerticalRecordingToggle:
    case ShortcutActionKind::ObsStreamingToggle:
    case ShortcutActionKind::MultistreamToggleTarget:
    case ShortcutActionKind::MultistreamStartAll:
    case ShortcutActionKind::MediaTogglePlayPause:
    case ShortcutActionKind::MediaRestart:
        return i18n::tr("Shortcuts.LED.State.Stopped");
    case ShortcutActionKind::VerticalSourceModeToggle:
        return i18n::tr("Shortcuts.LED.State.VerticalFollowPgm");
    case ShortcutActionKind::Cut:
    case ShortcutActionKind::Fade:
    case ShortcutActionKind::Merge:
    case ShortcutActionKind::CustomTransition:
    case ShortcutActionKind::ReturnToPreviousPgmCut:
    case ShortcutActionKind::ReturnToPreviousPgmFade:
    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem:
    case ShortcutActionKind::TriggersResetAll:
    case ShortcutActionKind::ObsReplaySave:
    case ShortcutActionKind::MultistreamStopAll:
    case ShortcutActionKind::VerticalFramingCycle:
    case ShortcutActionKind::VerticalSafeZoneCycle:
        return i18n::tr("Shortcuts.LED.State.Standby");
    default:
        return i18n::tr("Shortcuts.LED.State.Off");
    }
}

QString HotkeyManager::feedbackActiveLabel(ShortcutActionKind kind, MidiTallyMode tallyMode)
{
    if (feedbackProfileForAction(kind) == MidiFeedbackProfile::InputTally) {
        return (tallyMode == MidiTallyMode::PvwOnly)
            ? i18n::tr("Shortcuts.LED.State.InPvw")
            : i18n::tr("Shortcuts.LED.State.InPgm");
    }

    switch (kind) {
    case ShortcutActionKind::AudioToggleMuteInput:
    case ShortcutActionKind::AudioMuteInput:
    case ShortcutActionKind::AudioUnmuteInput:
    case ShortcutActionKind::AudioBusToggleMute:
        return i18n::tr("Shortcuts.LED.State.Muted");
    case ShortcutActionKind::AudioToggleAfv:
        return i18n::tr("Shortcuts.LED.State.AfvActive");
    case ShortcutActionKind::AudioToggleSoloInput:
    case ShortcutActionKind::AudioBusToggleSolo:
        return i18n::tr("Shortcuts.LED.State.SoloActive");
    case ShortcutActionKind::AudioBusToggleMonitor:
        return i18n::tr("Shortcuts.LED.State.MonitorActive");
    case ShortcutActionKind::AudioClearAllSolo:
        return i18n::tr("Shortcuts.LED.State.AnySoloActive");
    case ShortcutActionKind::DskToggle:
    case ShortcutActionKind::DskOnAir:
    case ShortcutActionKind::DskOffAir:
        return i18n::tr("Shortcuts.LED.State.DskOnAir");
    case ShortcutActionKind::DskClearAll:
        return i18n::tr("Shortcuts.LED.State.AnyDskOnAir");
    case ShortcutActionKind::DskAssignInput:
        return i18n::tr("Shortcuts.LED.State.Assigned");
    case ShortcutActionKind::FtbToggle:
        return i18n::tr("Shortcuts.LED.State.FtbActive");
    case ShortcutActionKind::MediaTogglePlayPause:
    case ShortcutActionKind::MediaRestart:
        return i18n::tr("Shortcuts.LED.State.Playing");
    case ShortcutActionKind::VideoOutputToggle:
    case ShortcutActionKind::ObsVirtualCamToggle:
    case ShortcutActionKind::VerticalOverlayToggle:
        return i18n::tr("Shortcuts.LED.State.OnAirActive");
    case ShortcutActionKind::TriggersGlobalToggle:
        return i18n::tr("Shortcuts.LED.State.Enabled");
    case ShortcutActionKind::ObsRecordingToggle:
    case ShortcutActionKind::VerticalRecordingToggle:
        return i18n::tr("Shortcuts.LED.State.Recording");
    case ShortcutActionKind::VerticalSourceModeToggle:
        return i18n::tr("Shortcuts.LED.State.VerticalFixedInput");
    case ShortcutActionKind::ObsStreamingToggle:
    case ShortcutActionKind::MultistreamToggleTarget:
    case ShortcutActionKind::MultistreamStartAll:
        return i18n::tr("Shortcuts.LED.State.Live");
    case ShortcutActionKind::Cut:
    case ShortcutActionKind::Fade:
    case ShortcutActionKind::Merge:
    case ShortcutActionKind::CustomTransition:
    case ShortcutActionKind::ReturnToPreviousPgmCut:
    case ShortcutActionKind::ReturnToPreviousPgmFade:
    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem:
    case ShortcutActionKind::TriggersResetAll:
    case ShortcutActionKind::ObsReplaySave:
    case ShortcutActionKind::MultistreamStopAll:
    case ShortcutActionKind::VerticalFramingCycle:
    case ShortcutActionKind::VerticalSafeZoneCycle:
        return i18n::tr("Shortcuts.LED.State.OnPulse");
    default:
        return i18n::tr("Shortcuts.LED.State.Active");
    }
}

QString HotkeyManager::feedbackPvwLabel()
{
    return i18n::tr("Shortcuts.LED.State.InPvw");
}

QString HotkeyManager::feedbackPgmLabel()
{
    return i18n::tr("Shortcuts.LED.State.InPgm");
}

QString HotkeyManager::formatMidiTrigger(const MidiBinding &binding)
{
    if (!binding.isValid()) {
        return i18n::tr("Shortcuts.MIDI.None");
    }
    const QString base = MidiController::formatMidiBinding(binding.type, binding.channel, binding.number);
    if (binding.type == MidiMessageType::PitchBend) {
        return base;
    }
    const QString edge = (binding.triggerEdge == MidiTriggerEdge::Release)
        ? i18n::tr("Shortcuts.MIDI.EdgeShort.Release")
        : i18n::tr("Shortcuts.MIDI.EdgeShort.Press");
    return QStringLiteral("%1 \u2022 %2").arg(base, edge);
}

QString HotkeyManager::formatMidiTriggerForRule(const ShortcutRule &rule)
{
    if (!rule.midi.isValid()) {
        return i18n::tr("Shortcuts.MIDI.None");
    }
    if (actionIsContinuous(rule.actionKind)) {
        return MidiController::formatMidiBinding(rule.midi.type, rule.midi.channel, rule.midi.number);
    }
    return formatMidiTrigger(rule.midi);
}

QString HotkeyManager::formatAxisSummaryTag(const ShortcutRule &rule)
{
    if (!actionIsContinuous(rule.actionKind)) {
        return {};
    }
    QString base;
    if (rule.actionKind == ShortcutActionKind::TbarControl) {
        base = i18n::tr(rule.midiAxis.bidirectionalTbar
                            ? "Shortcuts.Axis.Tag.Bidir"
                            : "Shortcuts.Axis.Tag.Abs");
    } else {
        switch (rule.midiAxis.mode) {
        case MidiAxisMode::SoftTakeover:
            base = i18n::tr("Shortcuts.Axis.Tag.Pickup");
            break;
        case MidiAxisMode::RelativeTwosComp:
        case MidiAxisMode::RelativeOffset64:
            base = i18n::tr("Shortcuts.Axis.Tag.Rel");
            break;
        case MidiAxisMode::Absolute:
        default:
            base = i18n::tr("Shortcuts.Axis.Tag.Abs");
            break;
        }
    }
    if (rule.midiAxis.motorFeedback) {
        return QStringLiteral("%1 \u2022 %2").arg(base, i18n::tr("Shortcuts.Axis.Tag.Motor"));
    }
    return base;
}

bool HotkeyManager::ruleHasAnyLedFeedback(const ShortcutRule &rule)
{
    for (const MidiFeedbackOutput &out : rule.midiFeedbacks) {
        if (out.enabled) {
            return true;
        }
    }
    return false;
}

QString HotkeyManager::describeRuleAction(const ShortcutRule &rule) const
{
    QString base = actionDisplayName(rule.actionKind);
    QStringList extras;

    if (actionUsesTargetInput(rule.actionKind)) {
        switch (rule.targetMode) {
        case ShortcutTargetMode::ByPosition: {
            QString resolvedName;
            resolveTargetWeak(rule, &resolvedName);
            extras << (resolvedName.isEmpty()
                           ? i18n::trFmt("Common.InputN", rule.targetIndex)
                           : QStringLiteral("#%1 %2").arg(QString::number(rule.targetIndex), resolvedName));
            break;
        }
        case ShortcutTargetMode::ByName:
            extras << (rule.targetSceneName.isEmpty() ? i18n::tr("Common.NoneParen") : rule.targetSceneName);
            break;
        case ShortcutTargetMode::CurrentProgram:
            extras << i18n::tr("Shortcuts.Target.CurrentProgramShort");
            break;
        case ShortcutTargetMode::CurrentPreview:
            extras << i18n::tr("Shortcuts.Target.CurrentPreviewShort");
            break;
        }
    }

    if (actionUsesDskSlot(rule.actionKind)) {
        extras << i18n::trFmt("Common.DskN", std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1) + 1);
    } else if (actionUsesBusSlot(rule.actionKind)) {
        const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
        extras << i18n::trFmt("Common.BusN", AudioBusManager::busShortLabel(busIdx));
    } else if (actionUsesVideoOutputSlot(rule.actionKind)) {
        const int outSlot = videoOutputManager_
            ? videoOutputManager_->resolveSlotIndex(rule.actionSlot)
            : std::clamp(rule.actionSlot, 0, VideoOutputManager::kSlotCount - 1);
        extras << (videoOutputManager_
                       ? videoOutputManager_->slotDisplayLabel(outSlot)
                       : (VideoOutputManager::isVirtualCamSlot(outSlot)
                              ? i18n::tr("VideoOutputs.VirtualCamera")
                              : i18n::trFmt("Common.OutputN", outSlot + 1)));
    } else if (actionUsesMultistreamSlot(rule.actionKind)) {
        const int idx = std::clamp(rule.actionSlot, 0, MultistreamManager::kMaxTargets - 1);
        extras << ((multistreamManager_ && multistreamManager_->isValidTargetIndex(idx))
                       ? multistreamManager_->targetDisplayLabel(idx)
                       : i18n::trFmt("Common.MultistreamTargetN", idx + 1));
    } else if (actionUsesCustomTransition(rule.actionKind)) {
        extras << (rule.transitionName.isEmpty() ? i18n::tr("Common.NoneParen") : rule.transitionName);
    }

    if (actionUsesDurationMs(rule.actionKind) && rule.paramMs > 0) {
        extras << i18n::trFmt("Common.MsValue", rule.paramMs);
    }

    if (extras.isEmpty()) {
        return base;
    }
    return QStringLiteral("%1 (%2)").arg(base, extras.join(QStringLiteral(" • ")));
}

obs_key_combination_t HotkeyManager::toObsKeyCombination(int qtKey, int qtModifiers)
{
    obs_key_combination_t combo{};
    combo.key = qtKeyToObsKey(qtKey, qtModifiers);
    combo.modifiers = 0;

    if (combo.key == OBS_KEY_NONE) {
        return combo;
    }

    if ((qtModifiers & Qt::ShiftModifier) != 0) {
        combo.modifiers |= INTERACT_SHIFT_KEY;
    }
    if ((qtModifiers & Qt::ControlModifier) != 0) {
        combo.modifiers |= INTERACT_CONTROL_KEY;
    }
    if ((qtModifiers & Qt::AltModifier) != 0) {
        combo.modifiers |= INTERACT_ALT_KEY;
    }
    if ((qtModifiers & Qt::MetaModifier) != 0) {
        combo.modifiers |= INTERACT_COMMAND_KEY;
    }
    return combo;
}

void HotkeyManager::syncObsHotkeys()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }

    QSet<QString> currentIds;
    currentIds.reserve(static_cast<qsizetype>(rules_.size()));
    QSet<quint64> activeProjectCombos;
    for (const auto &r : rules_) {
        if (actionIsContinuous(r.actionKind)) {
            continue;
        }
        currentIds.insert(r.id);
        if (r.scope == ShortcutScope::Project && r.enabled && !r.feedbackOnly && r.qtKey != 0) {
            activeProjectCombos.insert(comboKeyCode(r.qtKey, r.qtModifiers));
        }
    }

    // Remove OBS bindings cujas regras foram removidas
    for (auto it = obsBindings_.begin(); it != obsBindings_.end();) {
        if (!currentIds.contains(it->first)) {
            if (it->second && it->second->hotkeyId != OBS_INVALID_HOTKEY_ID) {
                obs_hotkey_unregister(it->second->hotkeyId);
            }
            it = obsBindings_.erase(it);
        } else {
            ++it;
        }
    }

    // Cria ou atualiza cada binding nativo no OBS (regra de Projeto suprime Global com mesma tecla)
    for (const auto &r : rules_) {
        if (actionIsContinuous(r.actionKind)) {
            continue;
        }
        const QString scopeTag = (r.scope == ShortcutScope::Project) ? i18n::tr("Common.Project") : i18n::tr("Common.Global");
        const QString desc = i18n::trFmt("Shortcuts.ObsDescription", scopeTag, describeRuleAction(r));
        const QByteArray descUtf8 = desc.toUtf8();

        const bool suppressed = (r.scope == ShortcutScope::Global && r.enabled && r.qtKey != 0) &&
                                activeProjectCombos.contains(comboKeyCode(r.qtKey, r.qtModifiers));
        const bool forbidden = isForbiddenSystemShortcut(r.qtKey, r.qtModifiers);
        const bool blockProjectGlobalBroadcastBind =
            (r.scope == ShortcutScope::Project && isSensitiveBroadcastAction(r.actionKind));
        obs_key_combination_t combo{};
        if (r.enabled && !r.feedbackOnly && r.qtKey != 0 && !suppressed && !forbidden && !blockProjectGlobalBroadcastBind) {
            combo = toObsKeyCombination(r.qtKey, r.qtModifiers);
        }

        auto it = obsBindings_.find(r.id);
        if (it == obsBindings_.end()) {
            auto binding = std::make_unique<ObsHotkeyBinding>();
            binding->manager = this;
            binding->ruleId = r.id;

            const QString obsName = QStringLiteral("inputswitcher.shortcut.%1").arg(r.id);
            const QByteArray nameUtf8 = obsName.toUtf8();
            binding->hotkeyId = obs_hotkey_register_frontend(
                nameUtf8.constData(),
                descUtf8.constData(),
                &HotkeyManager::onObsHotkeyPressed,
                binding.get());

            if (binding->hotkeyId != OBS_INVALID_HOTKEY_ID) {
                if (combo.key != OBS_KEY_NONE) {
                    obs_hotkey_load_bindings(binding->hotkeyId, &combo, 1);
                }
                obsBindings_.emplace(r.id, std::move(binding));
            }
        } else if (it->second && it->second->hotkeyId != OBS_INVALID_HOTKEY_ID) {
            obs_hotkey_set_description(it->second->hotkeyId, descUtf8.constData());
            if (combo.key != OBS_KEY_NONE) {
                obs_hotkey_load_bindings(it->second->hotkeyId, &combo, 1);
            } else {
                obs_hotkey_load_bindings(it->second->hotkeyId, nullptr, 0);
            }
        }
    }
}

void HotkeyManager::unregisterAllObsHotkeys()
{
    for (auto &pair : obsBindings_) {
        if (pair.second && pair.second->hotkeyId != OBS_INVALID_HOTKEY_ID) {
            obs_hotkey_unregister(pair.second->hotkeyId);
            pair.second->hotkeyId = OBS_INVALID_HOTKEY_ID;
        }
    }
    obsBindings_.clear();
}

void HotkeyManager::onObsHotkeyPressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
    obs_inputswitcher::safeInvoke("HotkeyManager::onObsHotkeyPressed", [&]() {
        Q_UNUSED(id);
        Q_UNUSED(hotkey);

        auto *binding = static_cast<ObsHotkeyBinding *>(data);
        if (!pressed || !binding || !binding->manager ||
            binding->manager->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        QPointer<HotkeyManager> guard(binding->manager);
        const QString ruleId = binding->ruleId;
        QMetaObject::invokeMethod(
            binding->manager,
            [guard, ruleId]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->handleObsHotkeyTriggered(ruleId);
                }
            },
            Qt::QueuedConnection);
    });
}

void HotkeyManager::handleObsHotkeyTriggered(const QString &ruleId)
{
    if (shutDown_ || !globalEnabled_ || capturingKey_ || dialogLocateActive_ || isTextEditingWidgetFocused()) {
        return;
    }
    if (onlyInSwitcherMode_ && layoutManager_ && !layoutManager_->isSwitcherMode()) {
        return;
    }
    if (isGlobalRuleOverriddenByProject(ruleId)) {
        return;
    }

    for (const auto &r : rules_) {
        if (r.id == ruleId && r.enabled && !r.feedbackOnly && !isForbiddenSystemShortcut(r.qtKey, r.qtModifiers)) {
            executeRule(r, false, QStringLiteral("OBS"));
            return;
        }
    }
}

void HotkeyManager::queueSingleLedReassert(const MidiMessage &message)
{
    if (!midiReassertTimer_ || activeLedTargets_.isEmpty()) {
        return;
    }
    const bool alreadyQueued = std::any_of(pendingReassertLeds_.cbegin(), pendingReassertLeds_.cend(),
                                           [&message](const ReassertLedRequest &req) {
                                               return req.type == message.type &&
                                                      req.channel == message.channel &&
                                                      req.number == message.number &&
                                                      req.portId == message.portId;
                                           });
    if (!alreadyQueued && pendingReassertLeds_.size() < 16) {
        pendingReassertLeds_.push_back(ReassertLedRequest{
            message.portId,
            message.type,
            message.channel,
            message.number,
        });
    }
    midiReassertTimer_->start(30);
}

void HotkeyManager::flushSingleLedReasserts()
{
    if (shutDown_.load(std::memory_order_acquire) || !midiController_ || pendingReassertLeds_.empty()) {
        pendingReassertLeds_.clear();
        return;
    }

    if (feedbackRefreshTimer_ && feedbackRefreshTimer_->isActive()) {
        feedbackRefreshTimer_->stop();
        const bool force = feedbackForcePending_;
        feedbackForcePending_ = false;
        refreshAllMidiFeedback(force);
    }

    std::vector<ReassertLedRequest> requests = std::move(pendingReassertLeds_);
    pendingReassertLeds_.clear();

    for (const ReassertLedRequest &req : requests) {
        for (auto it = activeLedTargets_.cbegin(); it != activeLedTargets_.cend(); ++it) {
            const ActiveLedTarget &t = it.value();
            if (t.type == req.type &&
                t.channel == req.channel &&
                t.number == req.number &&
                (t.portId.isEmpty() || req.portId.isEmpty() || t.portId == req.portId)) {
                midiController_->sendFeedback(t.portId, t.type, t.channel, t.number, t.lastVelocity, true);
            }
        }
    }
}

float HotkeyManager::readContinuousRuleNormalizedValue(const ShortcutRule &rule) const
{
    switch (rule.actionKind) {
    case ShortcutActionKind::AudioSetVolumeInput: {
        const OBSWeakSource targetWeak = resolveTargetWeak(rule, nullptr);
        if (!targetWeak) {
            return 0.0f;
        }
        if (audioBusManager_) {
            const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
            if (!chIds.empty()) {
                return audioBusManager_->channelFaderDeflection(chIds.front());
            }
        }
        OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
        if (!sceneSrc) {
            return 0.0f;
        }
        if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
            std::vector<OBSSource> audioSources;
            collectAudioSourcesRecursive(scene, audioSources);
            if (!audioSources.empty()) {
                const float linear = std::clamp(obs_source_get_volume(audioSources.front().Get()), 0.0f, 1.0f);
                return std::clamp(std::cbrt(linear), 0.0f, 1.0f);
            }
        } else if ((obs_source_get_output_flags(sceneSrc.Get()) & OBS_SOURCE_AUDIO) != 0) {
            const float linear = std::clamp(obs_source_get_volume(sceneSrc.Get()), 0.0f, 1.0f);
            return std::clamp(std::cbrt(linear), 0.0f, 1.0f);
        }
        return 0.0f;
    }

    case ShortcutActionKind::AudioBusSetVolume:
        if (!audioBusManager_) {
            return 0.0f;
        }
        return std::clamp(
            audioBusManager_->busState(std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1)).faderDeflection,
            0.0f,
            1.0f);

    case ShortcutActionKind::TbarControl:
        return centerTransitionPanel_ ? centerTransitionPanel_->currentTbarNormalized() : 0.0f;

    case ShortcutActionKind::TransitionDuration: {
        const int ms = centerTransitionPanel_ ? centerTransitionPanel_->transitionDurationMs() : 300;
        return std::clamp(static_cast<float>(ms - 50) / 4950.0f, 0.0f, 1.0f);
    }

    default:
        return 0.0f;
    }
}

void HotkeyManager::scheduleRefreshContinuousFeedback(bool forceResend)
{
    if (shutDown_.load(std::memory_order_acquire) || !midiController_) {
        return;
    }
    if (forceResend) {
        continuousFeedbackForcePending_ = true;
    }
    if (continuousFeedbackTimer_) {
        if (!continuousFeedbackTimer_->isActive()) {
            continuousFeedbackTimer_->start();
        }
    } else {
        refreshContinuousMidiFeedback(continuousFeedbackForcePending_);
        continuousFeedbackForcePending_ = false;
    }
}

void HotkeyManager::refreshContinuousMidiFeedback(bool forceResend)
{
    if (shutDown_.load(std::memory_order_acquire) || !midiController_) {
        return;
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const QString defaultOut = midiController_->defaultOutputPort();
    const auto outPorts = midiController_->outputPorts();

    for (const ShortcutRule &r : rules_) {
        if (!r.enabled || !actionIsContinuous(r.actionKind) || !r.midiAxis.motorFeedback || !r.midi.isValid()) {
            continue;
        }
        if (r.midi.type != MidiMessageType::ControlChange && r.midi.type != MidiMessageType::PitchBend) {
            continue;
        }
        if (r.scope == ShortcutScope::Global && isGlobalRuleOverriddenByProject(r.id)) {
            continue;
        }

        AxisRuntimeState &rt = axisRuntimeByRule_[r.id];
        if (!forceResend && rt.lastPhysicalMoveMs > 0 && (nowMs - rt.lastPhysicalMoveMs) < 250) {
            continue;
        }

        QString resolvedPort = r.midiAxis.feedbackPortId;
        if (resolvedPort.isEmpty() && !r.midi.portId.isEmpty()) {
            for (const MidiPortInfo &op : outPorts) {
                if (op.id == r.midi.portId) {
                    resolvedPort = op.id;
                    break;
                }
            }
        }
        if (resolvedPort.isEmpty()) {
            resolvedPort = defaultOut;
        }

        const float curNorm = readContinuousRuleNormalizedValue(r);
        rt.lastApplied = curNorm;

        float outAxis = curNorm;
        if (r.actionKind != ShortcutActionKind::TbarControl) {
            const float minSpan = static_cast<float>(std::clamp(r.midiAxis.minPercent, 0, 100)) / 100.0f;
            const float maxSpan = static_cast<float>(std::clamp(r.midiAxis.maxPercent, 0, 100)) / 100.0f;
            if ((maxSpan - minSpan) > 1e-4f) {
                outAxis = std::clamp((curNorm - minSpan) / (maxSpan - minSpan), 0.0f, 1.0f);
            }
        }
        if (r.midiAxis.invert) {
            outAxis = 1.0f - outAxis;
        }

        midiController_->sendContinuousFeedback(
            resolvedPort, r.midi.type, r.midi.channel, r.midi.number, outAxis, forceResend);
    }
}

bool HotkeyManager::handleContinuousMidiInput(const MidiMessage &message)
{
    if (!message.isContinuous()) {
        return false;
    }

    std::vector<ShortcutRule> projectMatched;
    std::vector<ShortcutRule> globalMatched;

    for (const ShortcutRule &r : rules_) {
        if (!r.enabled || r.feedbackOnly || !actionIsContinuous(r.actionKind) || !r.midi.isValid()) {
            continue;
        }
        const bool numMatch = (message.type == MidiMessageType::PitchBend) || (r.midi.number == message.number);
        if (r.midi.type == message.type &&
            r.midi.channel == message.channel &&
            numMatch &&
            (r.midi.portId.isEmpty() || r.midi.portId == message.portId)) {
            if (r.scope == ShortcutScope::Project) {
                projectMatched.push_back(r);
            } else {
                globalMatched.push_back(r);
            }
        }
    }

    const std::vector<ShortcutRule> &toExecute = !projectMatched.empty() ? projectMatched : globalMatched;
    if (toExecute.empty()) {
        return false;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const float rawNorm = std::clamp(message.normalizedValue, 0.0f, 1.0f);
    const QString midiSrcTag = i18n::tr("Shortcuts.Source.Midi");

    for (const ShortcutRule &r : toExecute) {
        AxisRuntimeState &rt = axisRuntimeByRule_[r.id];
        const float normAxis = r.midiAxis.invert ? (1.0f - rawNorm) : rawNorm;

        if (r.actionKind == ShortcutActionKind::TbarControl) {
            rt.lastPhysicalMoveMs = nowMs;
            if (centerTransitionPanel_) {
                centerTransitionPanel_->applyExternalTbarNormalized(normAxis, r.midiAxis.bidirectionalTbar);
                rt.lastApplied = normAxis;
                if ((nowMs - rt.lastLogMs) >= 1200) {
                    rt.lastLogMs = nowMs;
                    const QString scopeLabel = (r.scope == ShortcutScope::Project)
                        ? i18n::tr("Common.Project")
                        : i18n::tr("Common.Global");
                    appendLog(formatMidiTriggerForRule(r),
                              QStringLiteral("[%1 \u2022 %2] %3 (%4%)")
                                  .arg(midiSrcTag, scopeLabel, describeRuleAction(r))
                                  .arg(qRound(normAxis * 100.0f)));
                }
            }
            continue;
        }

        const float minSpan = static_cast<float>(std::clamp(r.midiAxis.minPercent, 0, 100)) / 100.0f;
        const float maxSpan = std::max(minSpan, static_cast<float>(std::clamp(r.midiAxis.maxPercent, 0, 100)) / 100.0f);
        float targetNorm = 0.0f;

        const bool isRelativeMode =
            (message.type == MidiMessageType::ControlChange) &&
            (r.midiAxis.mode == MidiAxisMode::RelativeTwosComp || r.midiAxis.mode == MidiAxisMode::RelativeOffset64);

        if (isRelativeMode) {
            int delta = (r.midiAxis.mode == MidiAxisMode::RelativeTwosComp)
                ? ((message.value <= 63) ? message.value : (message.value - 128))
                : (message.value - 64);
            if (r.midiAxis.invert) {
                delta = -delta;
            }
            if (delta == 0) {
                continue;
            }
            const float sens = static_cast<float>(std::clamp(r.midiAxis.sensitivity, 10, 400)) / 100.0f;
            const float curNorm = readContinuousRuleNormalizedValue(r);
            targetNorm = std::clamp(curNorm + (static_cast<float>(delta) / 127.0f) * sens, minSpan, maxSpan);
        } else {
            const float mapped = minSpan + normAxis * (maxSpan - minSpan);
            if (r.midiAxis.mode == MidiAxisMode::SoftTakeover) {
                const float curNorm = readContinuousRuleNormalizedValue(r);
                if (rt.engaged && rt.lastApplied >= 0.0f && std::fabs(curNorm - rt.lastApplied) > 0.03f) {
                    rt.engaged = false;
                }
                if (!rt.engaged) {
                    const bool nearCur = std::fabs(mapped - curNorm) <= 0.035f;
                    const bool crossed = rt.hasPrev &&
                                         ((rt.prevMapped <= curNorm && mapped >= curNorm) ||
                                          (rt.prevMapped >= curNorm && mapped <= curNorm));
                    if (nearCur || crossed) {
                        rt.engaged = true;
                    }
                }
                rt.prevMapped = mapped;
                rt.hasPrev = true;
                if (!rt.engaged) {
                    continue;
                }
            }
            targetNorm = mapped;
        }

        rt.lastPhysicalMoveMs = nowMs;
        rt.lastApplied = targetNorm;

        bool applied = true;
        if (r.actionKind == ShortcutActionKind::AudioSetVolumeInput) {
            const OBSWeakSource targetWeak = resolveTargetWeak(r, nullptr);
            if (!targetWeak) {
                applied = false;
            } else if (audioBusManager_) {
                const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
                if (!chIds.empty()) {
                    for (const QString &chId : chIds) {
                        audioBusManager_->setChannelFaderDeflection(chId, targetNorm);
                    }
                } else {
                    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
                    const float linear = std::clamp(targetNorm * targetNorm * targetNorm, 0.0f, 1.0f);
                    if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
                        std::vector<OBSSource> audioSources;
                        collectAudioSourcesRecursive(scene, audioSources);
                        for (const OBSSource &s : audioSources) {
                            obs_source_set_volume(s.Get(), linear);
                        }
                    } else if (sceneSrc && (obs_source_get_output_flags(sceneSrc.Get()) & OBS_SOURCE_AUDIO) != 0) {
                        obs_source_set_volume(sceneSrc.Get(), linear);
                    } else {
                        applied = false;
                    }
                }
            }
        } else if (r.actionKind == ShortcutActionKind::AudioBusSetVolume) {
            if (audioBusManager_) {
                audioBusManager_->setBusFaderDeflection(
                    std::clamp(r.actionSlot, 0, AudioBusManager::kBusCount - 1), targetNorm);
            } else {
                applied = false;
            }
        } else if (r.actionKind == ShortcutActionKind::TransitionDuration) {
            if (centerTransitionPanel_) {
                const int targetMs = static_cast<int>(std::lround(50.0f + targetNorm * 4950.0f));
                centerTransitionPanel_->setTransitionDurationMs(targetMs);
            } else {
                applied = false;
            }
        }

        if (applied && (nowMs - rt.lastLogMs) >= 1200) {
            rt.lastLogMs = nowMs;
            const QString scopeLabel = (r.scope == ShortcutScope::Project)
                ? i18n::tr("Common.Project")
                : i18n::tr("Common.Global");
            appendLog(formatMidiTriggerForRule(r),
                      QStringLiteral("[%1 \u2022 %2] %3 (%4%)")
                          .arg(midiSrcTag, scopeLabel, describeRuleAction(r))
                          .arg(qRound(targetNorm * 100.0f)));
        }
    }

    return true;
}

void HotkeyManager::onMidiInputReceived(const MidiMessage &message)
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    if (!checkHotkeyMidiEntitlement(LicenseManager::currentGlobalProof())) {
        return;
    }

    if (capturingMidi_ || dialogLocateActive_) {
        if (!message.isContinuous()) {
            queueSingleLedReassert(message);
        }
        return;
    }
    if (!globalEnabled_) {
        return;
    }
    if (onlyInSwitcherMode_ && layoutManager_ && !layoutManager_->isSwitcherMode()) {
        return;
    }

    if (message.isContinuous() && handleContinuousMidiInput(message)) {
        return;
    }

    if (message.pressed || message.released) {
        const MidiTriggerEdge incomingEdge = message.pressed
            ? MidiTriggerEdge::Press
            : MidiTriggerEdge::Release;

        std::vector<ShortcutRule> projectMatched;
        std::vector<ShortcutRule> globalMatched;

        for (const auto &r : rules_) {
            if (!r.enabled || r.feedbackOnly || !r.midi.isValid()) {
                continue;
            }
            if (r.midi.triggerEdge == incomingEdge &&
                r.midi.type == message.type &&
                r.midi.channel == message.channel &&
                r.midi.number == message.number &&
                (r.midi.portId.isEmpty() || r.midi.portId == message.portId)) {
                if (r.scope == ShortcutScope::Project) {
                    projectMatched.push_back(r);
                } else {
                    globalMatched.push_back(r);
                }
            }
        }

        const std::vector<ShortcutRule> &toExecute = !projectMatched.empty() ? projectMatched : globalMatched;
        if (!toExecute.empty()) {
            MidiBinding tempBinding;
            tempBinding.enabled = true;
            tempBinding.type = message.type;
            tempBinding.triggerEdge = incomingEdge;
            tempBinding.channel = message.channel;
            tempBinding.number = message.number;
            const QString triggerLabel = formatMidiTrigger(tempBinding);
            const QString midiSrcTag = i18n::tr("Shortcuts.Source.Midi");
            for (const auto &r : toExecute) {
                executeRule(r, false, midiSrcTag, triggerLabel);
            }
        }
    }

    // Re-afirma apenas este LED após 30ms caso a ação não tenha mudado o estado do OBS ou hardware alterne localmente
    queueSingleLedReassert(message);
}

bool HotkeyManager::eventFilter(QObject *watched, QEvent *event)
{
    Q_UNUSED(watched);

    if (shutDown_ || !event) {
        return QObject::eventFilter(watched, event);
    }

    // Impede QActions globais do OBS (Ctrl+Q, Ctrl+W, etc.) de fechar o app durante captura de tecla
    if (capturingKey_ && event->type() == QEvent::ShortcutOverride) {
        event->accept();
        return true;
    }

    if (!globalEnabled_ || capturingKey_ || dialogLocateActive_ || event->type() != QEvent::KeyPress) {
        return QObject::eventFilter(watched, event);
    }
    if (onlyInSwitcherMode_ && layoutManager_ && !layoutManager_->isSwitcherMode()) {
        return QObject::eventFilter(watched, event);
    }

    auto *keyEvent = static_cast<QKeyEvent *>(event);
    if (keyEvent->isAutoRepeat() || isTextEditingWidgetFocused()) {
        return QObject::eventFilter(watched, event);
    }

    int key = 0;
    int mods = 0;
    if (!normalizeKeyEvent(keyEvent, key, mods)) {
        return QObject::eventFilter(watched, event);
    }
    if (isForbiddenSystemShortcut(key, mods)) {
        return QObject::eventFilter(watched, event);
    }

    const quint64 targetCombo = comboKeyCode(key, mods);
    std::vector<ShortcutRule> projectMatched;
    std::vector<ShortcutRule> globalMatched;

    for (const auto &r : rules_) {
        if (r.enabled && !r.feedbackOnly && r.qtKey != 0 && comboKeyCode(r.qtKey, r.qtModifiers) == targetCombo) {
            if (r.scope == ShortcutScope::Project) {
                projectMatched.push_back(r);
            } else {
                globalMatched.push_back(r);
            }
        }
    }

    // Prioridade automática: regras do Projeto atual sobrepõem regras Globais com mesma tecla
    const std::vector<ShortcutRule> &toExecute = !projectMatched.empty() ? projectMatched : globalMatched;
    if (toExecute.empty()) {
        return QObject::eventFilter(watched, event);
    }

    for (const auto &r : toExecute) {
        executeRule(r, false, i18n::tr("Shortcuts.Source.Keyboard"));
    }

    keyEvent->accept();
    return true;
}

OBSWeakSource HotkeyManager::resolveTargetWeak(const ShortcutRule &rule, QString *resolvedNameOut) const
{
    auto setNameAndReturn = [resolvedNameOut](const OBSWeakSource &weak, const QString &fallbackName) -> OBSWeakSource {
        if (resolvedNameOut) {
            if (!fallbackName.isEmpty()) {
                *resolvedNameOut = fallbackName;
            } else if (weak) {
                OBSSourceAutoRelease src = OBSGetStrongRef(weak);
                *resolvedNameOut = resolveObsSourceName(src.Get());
            } else {
                resolvedNameOut->clear();
            }
        }
        return weak;
    };

    switch (rule.targetMode) {
    case ShortcutTargetMode::ByPosition: {
        if (inputManager_) {
            const auto &entries = inputManager_->cachedEntries();
            const int idx0 = rule.targetIndex - 1;
            if (idx0 >= 0 && static_cast<size_t>(idx0) < entries.size()) {
                return setNameAndReturn(entries[static_cast<size_t>(idx0)].weakSource,
                                        entries[static_cast<size_t>(idx0)].name);
            }
        }
        if (resolvedNameOut) {
            resolvedNameOut->clear();
        }
        return {};
    }

    case ShortcutTargetMode::ByName: {
        if (rule.targetSceneName.isEmpty()) {
            return setNameAndReturn({}, QString());
        }
        if (inputManager_) {
            for (const auto &entry : inputManager_->cachedEntries()) {
                if (entry.name == rule.targetSceneName) {
                    return setNameAndReturn(entry.weakSource, entry.name);
                }
            }
        }
        const QByteArray utf8 = rule.targetSceneName.toUtf8();
        OBSSourceAutoRelease src = obs_get_source_by_name(utf8.constData());
        return setNameAndReturn(src ? OBSGetWeakRef(src.Get()) : OBSWeakSource(), rule.targetSceneName);
    }

    case ShortcutTargetMode::CurrentProgram: {
        OBSSourceAutoRelease pgm = obs_frontend_get_current_scene();
        return setNameAndReturn(pgm ? OBSGetWeakRef(pgm.Get()) : OBSWeakSource(), resolveObsSourceName(pgm.Get()));
    }

    case ShortcutTargetMode::CurrentPreview: {
        OBSSourceAutoRelease pvw = obs_frontend_preview_program_mode_active()
            ? obs_frontend_get_current_preview_scene()
            : obs_frontend_get_current_scene();
        return setNameAndReturn(pvw ? OBSGetWeakRef(pvw.Get()) : OBSWeakSource(), resolveObsSourceName(pvw.Get()));
    }
    }

    return {};
}

void HotkeyManager::setSceneAudioMuted(const OBSWeakSource &sceneWeak, int mode) const
{
    if (!sceneWeak) {
        return;
    }
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(sceneWeak);
    if (!sceneSrc) {
        return;
    }

    bool appliedAny = false;
    if (audioBusManager_) {
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(sceneWeak);
        if (!chIds.empty()) {
            const auto &channels = audioBusManager_->channels();
            for (const QString &id : chIds) {
                for (const auto &ch : channels) {
                    if (ch.id != id) {
                        continue;
                    }
                    OBSSourceAutoRelease audioSrc = OBSGetStrongRef(ch.audioWeak);
                    if (audioSrc) {
                        const bool nextMuted = (mode == 2) ? !obs_source_muted(audioSrc.Get()) : (mode != 0);
                        obs_source_set_muted(audioSrc.Get(), nextMuted);
                        appliedAny = true;
                    }
                }
            }
        }
    }

    if (!appliedAny) {
        if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
            std::vector<OBSSource> audioSources;
            collectAudioSourcesRecursive(scene, audioSources);
            for (const OBSSource &audioSrc : audioSources) {
                const bool nextMuted = (mode == 2) ? !obs_source_muted(audioSrc.Get()) : (mode != 0);
                obs_source_set_muted(audioSrc.Get(), nextMuted);
            }
        } else if ((obs_source_get_output_flags(sceneSrc.Get()) & OBS_SOURCE_AUDIO) != 0) {
            const bool nextMuted = (mode == 2) ? !obs_source_muted(sceneSrc.Get()) : (mode != 0);
            obs_source_set_muted(sceneSrc.Get(), nextMuted);
        }
    }
}

bool HotkeyManager::isSceneAudioMuted(const OBSWeakSource &sceneWeak) const
{
    if (!sceneWeak) {
        return false;
    }
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(sceneWeak);
    if (!sceneSrc) {
        return false;
    }

    if (audioBusManager_) {
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(sceneWeak);
        if (!chIds.empty()) {
            bool anyAudio = false;
            bool allMuted = true;
            const auto &channels = audioBusManager_->channels();
            for (const QString &id : chIds) {
                for (const auto &ch : channels) {
                    if (ch.id != id) {
                        continue;
                    }
                    OBSSourceAutoRelease audioSrc = OBSGetStrongRef(ch.audioWeak);
                    if (audioSrc) {
                        anyAudio = true;
                        if (!obs_source_muted(audioSrc.Get())) {
                            allMuted = false;
                        }
                    }
                }
            }
            if (anyAudio) {
                return allMuted;
            }
        }
    }

    if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
        std::vector<OBSSource> audioSources;
        collectAudioSourcesRecursive(scene, audioSources);
        if (!audioSources.empty()) {
            return std::all_of(audioSources.cbegin(), audioSources.cend(), [](const OBSSource &s) {
                return obs_source_muted(s.Get());
            });
        }
    } else if ((obs_source_get_output_flags(sceneSrc.Get()) & OBS_SOURCE_AUDIO) != 0) {
        return obs_source_muted(sceneSrc.Get());
    }

    return false;
}

void HotkeyManager::onMidiDevicesChanged()
{
    scheduleRefreshMidiFeedback(true);
}

void HotkeyManager::onFeedbackStateChanged()
{
    scheduleRefreshMidiFeedback(false);
}

void HotkeyManager::onContinuousFeedbackStateChanged()
{
    scheduleRefreshContinuousFeedback(false);
}

void HotkeyManager::onAllFeedbackStateChanged()
{
    scheduleRefreshMidiFeedback(false);
    scheduleRefreshContinuousFeedback(false);
}

void HotkeyManager::connectFeedbackStateSignals()
{
    if (!feedbackSignalsConnected_) {
        feedbackSignalsConnected_ = true;
        if (inputManager_) {
            connect(inputManager_, &InputManager::tallyChanged, this,
                    &HotkeyManager::onAllFeedbackStateChanged, Qt::UniqueConnection);
            connect(inputManager_, &InputManager::inputsChanged, this,
                    &HotkeyManager::onAllFeedbackStateChanged, Qt::UniqueConnection);
        }
        if (dskEngine_) {
            connect(dskEngine_, &DskEngine::slotsChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        }
        if (audioBusManager_) {
            connect(audioBusManager_, &AudioBusManager::channelsChanged, this,
                    &HotkeyManager::onAllFeedbackStateChanged, Qt::UniqueConnection);
            connect(audioBusManager_, &AudioBusManager::channelStateChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
            connect(audioBusManager_, &AudioBusManager::channelVolumeChanged, this,
                    &HotkeyManager::onContinuousFeedbackStateChanged, Qt::UniqueConnection);
            connect(audioBusManager_, &AudioBusManager::busStatesChanged, this,
                    &HotkeyManager::onAllFeedbackStateChanged, Qt::UniqueConnection);
            connect(audioBusManager_, &AudioBusManager::audioStatesUpdated, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
            connect(audioBusManager_, &AudioBusManager::soloStateChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        }
        if (videoOutputManager_) {
            connect(videoOutputManager_, &VideoOutputManager::slotsUpdated, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
            connect(videoOutputManager_, &VideoOutputManager::virtualCamActiveChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        }
        if (triggerManager_) {
            connect(triggerManager_, &TriggerManager::triggersChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        }
    }

    if (!playlistSignalsConnected_ && inputManager_) {
        if (PlaylistController *pl = inputManager_->playlistController()) {
            playlistSignalsConnected_ = true;
            connect(pl, &PlaylistController::playlistChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
            connect(pl, &PlaylistController::playbackProgressChanged, this,
                    &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        }
    }

    if (centerTransitionPanel_ && !centerSignalsConnected_) {
        centerSignalsConnected_ = true;
        connect(centerTransitionPanel_, &CenterTransitionPanel::ftbStateChanged, this,
                &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        connect(centerTransitionPanel_, &CenterTransitionPanel::transitionDurationChanged, this,
                &HotkeyManager::onContinuousFeedbackStateChanged, Qt::UniqueConnection);
        connect(centerTransitionPanel_, &CenterTransitionPanel::tbarNormalizedChanged, this,
                &HotkeyManager::onContinuousFeedbackStateChanged, Qt::UniqueConnection);
    }

    if (multistreamManager_ && !multistreamSignalsConnected_) {
        multistreamSignalsConnected_ = true;
        connect(multistreamManager_, &MultistreamManager::activeCountChanged, this,
                &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        connect(multistreamManager_, &MultistreamManager::targetsChanged, this,
                &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
    }

    if (verticalProgramManager_ && !verticalSignalsConnected_) {
        verticalSignalsConnected_ = true;
        connect(verticalProgramManager_, &VerticalProgramManager::recordingStateChanged, this,
                &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
        connect(verticalProgramManager_, &VerticalProgramManager::configChanged, this,
                &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
    }

    if (layoutManager_ && !layoutSignalsConnected_) {
        layoutSignalsConnected_ = true;
        connect(layoutManager_, &WorkspaceLayoutManager::verticalPanelVisibilityChanged, this,
                &HotkeyManager::onFeedbackStateChanged, Qt::UniqueConnection);
    }
}

int HotkeyManager::evaluateRuleFeedbackState(const ShortcutRule &rule,
                                             bool &outInPvw,
                                             bool &outInPgm) const
{
    outInPvw = false;
    outInPgm = false;

    const MidiFeedbackProfile profile = feedbackProfileForAction(rule.actionKind);
    if (profile == MidiFeedbackProfile::InputTally) {
        const OBSWeakSource targetWeak = resolveTargetWeak(rule, nullptr);
        if (!targetWeak) {
            return 0;
        }
        OBSSourceAutoRelease pgmSrc = obs_frontend_get_current_scene();
        if (pgmSrc && targetWeak == OBSGetWeakRef(pgmSrc.Get())) {
            outInPgm = true;
        }
        if (obs_frontend_preview_program_mode_active()) {
            OBSSourceAutoRelease pvwSrc = obs_frontend_get_current_preview_scene();
            if (pvwSrc && targetWeak == OBSGetWeakRef(pvwSrc.Get())) {
                outInPvw = true;
            }
        }
        if (outInPgm) {
            return 2;
        }
        if (outInPvw) {
            return 1;
        }
        return 0;
    }

    if (profile == MidiFeedbackProfile::MomentaryPulse) {
        const qint64 untilMs = activePulsesByRule_.value(rule.id, 0);
        return (untilMs > QDateTime::currentMSecsSinceEpoch()) ? 1 : 0;
    }

    OBSWeakSource targetWeak;
    if (actionUsesTargetInput(rule.actionKind)) {
        targetWeak = resolveTargetWeak(rule, nullptr);
    }

    switch (rule.actionKind) {
    case ShortcutActionKind::FtbToggle:
        return (centerTransitionPanel_ && centerTransitionPanel_->isFtbActive()) ? 1 : 0;

    case ShortcutActionKind::DskToggle:
    case ShortcutActionKind::DskOnAir:
    case ShortcutActionKind::DskOffAir:
        return (dskEngine_ && dskEngine_->isSlotActive(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1))) ? 1 : 0;

    case ShortcutActionKind::DskAssignInput:
        return (dskEngine_ && targetWeak &&
                dskEngine_->isSceneAssignedInSlot(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1), targetWeak))
            ? 1
            : 0;

    case ShortcutActionKind::DskClearAll:
        if (dskEngine_) {
            for (int s = 0; s < DskEngine::kSlotCount; ++s) {
                if (dskEngine_->isSlotActive(s)) {
                    return 1;
                }
            }
        }
        return 0;

    case ShortcutActionKind::AudioToggleMuteInput:
    case ShortcutActionKind::AudioMuteInput:
    case ShortcutActionKind::AudioUnmuteInput:
        return isSceneAudioMuted(targetWeak) ? 1 : 0;

    case ShortcutActionKind::AudioToggleBusRoute: {
        if (!audioBusManager_ || !targetWeak) {
            return 0;
        }
        const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
        const auto &channels = audioBusManager_->channels();
        for (const QString &id : chIds) {
            for (const auto &ch : channels) {
                if (ch.id == id && (ch.desiredBusMask & (1u << busIdx)) != 0) {
                    return 1;
                }
            }
        }
        return 0;
    }

    case ShortcutActionKind::AudioToggleAfv:
        return (audioBusManager_ && targetWeak && audioBusManager_->isSceneAfvEnabled(targetWeak)) ? 1 : 0;

    case ShortcutActionKind::AudioToggleSoloInput: {
        if (!audioBusManager_ || !targetWeak) {
            return 0;
        }
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
        const auto &channels = audioBusManager_->channels();
        for (const QString &id : chIds) {
            for (const auto &ch : channels) {
                if (ch.id == id && ch.soloEnabled) {
                    return 1;
                }
            }
        }
        return 0;
    }

    case ShortcutActionKind::AudioBusToggleMute:
        return (audioBusManager_ && audioBusManager_->isBusMuted(std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1))) ? 1 : 0;

    case ShortcutActionKind::AudioBusToggleSolo:
        return (audioBusManager_ && audioBusManager_->busState(std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1)).soloEnabled) ? 1 : 0;

    case ShortcutActionKind::AudioBusToggleMonitor:
        return (audioBusManager_ && audioBusManager_->busState(std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1)).monitorEnabled) ? 1 : 0;

    case ShortcutActionKind::AudioClearAllSolo:
        return (audioBusManager_ && audioBusManager_->hasAnySolo()) ? 1 : 0;

    case ShortcutActionKind::MediaTogglePlayPause:
    case ShortcutActionKind::MediaRestart: {
        if (!targetWeak) {
            return 0;
        }
        if (PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr) {
            if (pl->isPlaylistScene(targetWeak)) {
                return pl->snapshot(targetWeak).playing ? 1 : 0;
            }
        }
        OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
        if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
            std::vector<OBSSource> mediaSources;
            collectMediaSourcesRecursive(scene, mediaSources);
            for (const OBSSource &ms : mediaSources) {
                if (obs_source_media_get_state(ms.Get()) == OBS_MEDIA_STATE_PLAYING) {
                    return 1;
                }
            }
        }
        return 0;
    }

    case ShortcutActionKind::VideoOutputToggle: {
        if (!videoOutputManager_) {
            return 0;
        }
        const int outSlot = videoOutputManager_->resolveSlotIndex(rule.actionSlot);
        return (videoOutputManager_->isValidSlotIndex(outSlot) &&
                videoOutputManager_->slotConfig(outSlot).active)
            ? 1
            : 0;
    }

    case ShortcutActionKind::TriggersGlobalToggle:
        return (triggerManager_ && triggerManager_->globalEnabled()) ? 1 : 0;

    case ShortcutActionKind::ObsRecordingToggle:
        return obs_frontend_recording_active() ? 1 : 0;

    case ShortcutActionKind::ObsStreamingToggle:
        return obs_frontend_streaming_active() ? 1 : 0;

    case ShortcutActionKind::ObsVirtualCamToggle:
        if (videoOutputManager_ && videoOutputManager_->isVirtualCamActive()) {
            return 1;
        }
        return obs_frontend_virtualcam_active() ? 1 : 0;

    case ShortcutActionKind::MultistreamToggleTarget: {
        if (!multistreamManager_) {
            return 0;
        }
        const int idx = std::clamp(rule.actionSlot, 0, MultistreamManager::kMaxTargets - 1);
        return (multistreamManager_->isValidTargetIndex(idx) && multistreamManager_->isTargetActive(idx)) ? 1 : 0;
    }

    case ShortcutActionKind::MultistreamStartAll:
        return (multistreamManager_ && multistreamManager_->isAnyTargetActive()) ? 1 : 0;

    case ShortcutActionKind::VerticalRecordingToggle:
        return (verticalProgramManager_ && verticalProgramManager_->isRecordingActive()) ? 1 : 0;

    case ShortcutActionKind::VerticalOverlayToggle:
        return (verticalProgramManager_ && verticalProgramManager_->config().independentOverlayActive) ? 1 : 0;

    case ShortcutActionKind::VerticalPanelToggle:
        return (layoutManager_ && layoutManager_->isVerticalPanelVisible()) ? 1 : 0;

    case ShortcutActionKind::VerticalSourceModeToggle:
        return (verticalProgramManager_ &&
                verticalProgramManager_->config().sourceMode == VerticalSourceMode::FixedInput)
            ? 1
            : 0;

    default:
        return 0;
    }
}

void HotkeyManager::scheduleRefreshMidiFeedback(bool forceResend)
{
    if (shutDown_.load(std::memory_order_acquire) || !midiController_) {
        return;
    }
    if (forceResend) {
        feedbackForcePending_ = true;
    }
    if (feedbackRefreshTimer_) {
        if (!feedbackRefreshTimer_->isActive()) {
            feedbackRefreshTimer_->start();
        }
    } else {
        refreshAllMidiFeedback(feedbackForcePending_);
        feedbackForcePending_ = false;
    }
}

void HotkeyManager::refreshAllMidiFeedback(bool forceResend)
{
    if (shutDown_.load(std::memory_order_acquire) || !midiController_) {
        return;
    }

    struct ResolvedLedWin {
        ActiveLedTarget target;
        int velocity = 0;
        int scopeRank = 0;
        int stateRank = 0;
    };

    QHash<QString, ResolvedLedWin> winners;
    const QString defaultOut = midiController_->defaultOutputPort();

    for (const ShortcutRule &r : rules_) {
        if (!r.enabled || r.midiFeedbacks.empty()) {
            continue;
        }

        bool inPvw = false;
        bool inPgm = false;
        const int evalState = evaluateRuleFeedbackState(r, inPvw, inPgm);
        const MidiFeedbackProfile profile = feedbackProfileForAction(r.actionKind);
        const int scopeRank = (r.scope == ShortcutScope::Project) ? 1 : 0;

        for (const MidiFeedbackOutput &out : r.midiFeedbacks) {
            if (!out.enabled) {
                continue;
            }
            if (out.inheritTrigger && !r.midi.isValid()) {
                continue;
            }

            MidiMessageType msgType = out.type;
            int channel = out.channel;
            int number = out.number;
            if (out.inheritTrigger) {
                msgType = r.midi.type;
                channel = r.midi.channel;
                number = r.midi.number;
            }

            QString resolvedPort = out.outputPortId;
            if (resolvedPort.isEmpty() && r.midi.isValid() && !r.midi.portId.isEmpty()) {
                const auto outs = midiController_->outputPorts();
                for (const MidiPortInfo &op : outs) {
                    if (op.id == r.midi.portId) {
                        resolvedPort = op.id;
                        break;
                    }
                }
            }
            if (resolvedPort.isEmpty()) {
                resolvedPort = defaultOut;
            }

            int velocity = out.velocityOff;
            int stateRank = 0;
            if (profile == MidiFeedbackProfile::InputTally) {
                switch (out.tallyMode) {
                case MidiTallyMode::PvwOnly:
                    if (inPvw) {
                        velocity = out.velocityPvw;
                        stateRank = 2;
                    } else {
                        velocity = out.velocityOff;
                        stateRank = 0;
                    }
                    break;
                case MidiTallyMode::PgmOnly:
                    if (inPgm) {
                        velocity = out.velocityPgm;
                        stateRank = 3;
                    } else {
                        velocity = out.velocityOff;
                        stateRank = 0;
                    }
                    break;
                case MidiTallyMode::CombinedPvwPgm:
                    if (inPgm) {
                        velocity = out.velocityPgm;
                        stateRank = 3;
                    } else if (inPvw) {
                        velocity = out.velocityPvw;
                        stateRank = 2;
                    } else {
                        velocity = out.velocityOff;
                        stateRank = 0;
                    }
                    break;
                }
            } else {
                if (evalState > 0) {
                    velocity = out.velocityActive;
                    stateRank = 1;
                } else {
                    velocity = out.velocityOff;
                    stateRank = 0;
                }
            }

            const QString key = resolvedFeedbackOutputKey(resolvedPort, msgType, channel, number);
            const auto existingIt = winners.constFind(key);
            const bool shouldReplace =
                (existingIt == winners.cend()) ||
                (scopeRank > existingIt->scopeRank) ||
                (scopeRank == existingIt->scopeRank && stateRank >= existingIt->stateRank);
            if (shouldReplace) {
                winners.insert(key, ResolvedLedWin{ActiveLedTarget{resolvedPort, msgType, channel, number},
                                                  std::clamp(velocity, 0, 127),
                                                  scopeRank,
                                                  stateRank});
            }
        }
    }

    // Turn off any LED target that was active before and is no longer managed by any enabled output
    for (auto prevIt = activeLedTargets_.cbegin(); prevIt != activeLedTargets_.cend(); ++prevIt) {
        if (!winners.contains(prevIt.key())) {
            const ActiveLedTarget &t = prevIt.value();
            midiController_->sendFeedback(t.portId, t.type, t.channel, t.number, 0, true);
        }
    }

    QHash<QString, ActiveLedTarget> nextTargets;
    nextTargets.reserve(winners.size());
    int forceSentCount = 0;
    for (auto it = winners.cbegin(); it != winners.cend(); ++it) {
        const ResolvedLedWin &w = it.value();
        const bool isNewTarget = !activeLedTargets_.contains(it.key());
        const bool shouldForce = forceResend || isNewTarget;
        if (forceResend && forceSentCount > 0) {
            // Espaçamento suave apenas em sincronização completa (startup/refresh) para não saturar a controladora
            std::this_thread::sleep_for(std::chrono::microseconds(1500));
        }
        midiController_->sendFeedback(
            w.target.portId, w.target.type, w.target.channel, w.target.number, w.velocity, shouldForce);
        if (forceResend) {
            ++forceSentCount;
        }
        ActiveLedTarget stored = w.target;
        stored.lastVelocity = w.velocity;
        nextTargets.insert(it.key(), stored);
    }
    activeLedTargets_ = std::move(nextTargets);
    refreshContinuousMidiFeedback(forceResend);
}

void HotkeyManager::testRuleLedFeedback(const QString &ruleId, int outputIndex, int previewState)
{
    const ShortcutRule r = ruleById(ruleId);
    if (!r.id.isEmpty()) {
        testLedFeedbackPreview(r, outputIndex, previewState);
    }
}

void HotkeyManager::testLedFeedbackPreview(const ShortcutRule &r, int outputIndex, int previewState)
{
    if (shutDown_.load(std::memory_order_acquire) || !midiController_) {
        return;
    }
    if (outputIndex < 0 || outputIndex >= static_cast<int>(r.midiFeedbacks.size())) {
        return;
    }
    const MidiFeedbackOutput &out = r.midiFeedbacks[static_cast<size_t>(outputIndex)];
    if (out.inheritTrigger && !r.midi.isValid()) {
        return;
    }

    MidiMessageType msgType = out.type;
    int channel = out.channel;
    int number = out.number;
    if (out.inheritTrigger) {
        msgType = r.midi.type;
        channel = r.midi.channel;
        number = r.midi.number;
    }

    QString resolvedPort = out.outputPortId;
    if (resolvedPort.isEmpty() && r.midi.isValid() && !r.midi.portId.isEmpty()) {
        const auto outs = midiController_->outputPorts();
        for (const MidiPortInfo &op : outs) {
            if (op.id == r.midi.portId) {
                resolvedPort = op.id;
                break;
            }
        }
    }
    if (resolvedPort.isEmpty()) {
        resolvedPort = midiController_->defaultOutputPort();
    }

    int vel = out.velocityOff;
    if (feedbackProfileForAction(r.actionKind) == MidiFeedbackProfile::InputTally) {
        if (previewState == 2 || (previewState == 1 && out.tallyMode == MidiTallyMode::PgmOnly)) {
            vel = out.velocityPgm;
        } else if (previewState == 1) {
            vel = out.velocityPvw;
        }
    } else if (previewState > 0) {
        vel = out.velocityActive;
    }

    const int clampedVel = std::clamp(vel, 0, 127);
    const QString key = resolvedFeedbackOutputKey(resolvedPort, msgType, channel, number);
    activeLedTargets_.insert(key, ActiveLedTarget{resolvedPort, msgType, channel, number, clampedVel});
    midiController_->sendFeedback(resolvedPort, msgType, channel, number, clampedVel, true);
}

bool HotkeyManager::executeRule(const ShortcutRule &rule,
                                bool bypassDuplicateGuard,
                                const QString &sourceTag,
                                const QString &triggerLabelOverride)
{
    if (shutDown_ || actionIsContinuous(rule.actionKind)) {
        return false;
    }

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!bypassDuplicateGuard) {
        const qint64 prevMs = lastFiredMsByRule_.value(rule.id, -10000);
        if ((nowMs - prevMs) < kDuplicateFireGuardMs) {
            return false;
        }
    }
    lastFiredMsByRule_.insert(rule.id, nowMs);

    QString targetName;
    OBSWeakSource targetWeak;
    if (actionUsesTargetInput(rule.actionKind)) {
        targetWeak = resolveTargetWeak(rule, &targetName);
    }

    QString logSummary = describeRuleAction(rule);
    bool executed = true;

    switch (rule.actionKind) {
    case ShortcutActionKind::Cut:
        if (centerTransitionPanel_) {
            centerTransitionPanel_->executeTransitionCut();
        } else {
            obs_frontend_preview_program_trigger_transition();
        }
        break;

    case ShortcutActionKind::Fade:
        if (centerTransitionPanel_) {
            centerTransitionPanel_->executeTransitionFade(rule.paramMs > 0 ? rule.paramMs : -1);
        } else {
            obs_frontend_preview_program_trigger_transition();
        }
        break;

    case ShortcutActionKind::Merge:
        if (centerTransitionPanel_) {
            centerTransitionPanel_->executeTransitionMerge();
        } else {
            obs_frontend_preview_program_trigger_transition();
        }
        break;

    case ShortcutActionKind::CustomTransition:
        if (centerTransitionPanel_ && !rule.transitionName.isEmpty()) {
            executed = centerTransitionPanel_->executeTransitionByName(
                rule.transitionName, rule.paramMs > 0 ? rule.paramMs : -1);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::ReturnToPreviousPgmCut: {
        QString prevName = previousProgramSceneName_;
        if (prevName.isEmpty() && triggerManager_) {
            prevName = triggerManager_->previousProgramSceneName();
        }
        if (prevName.isEmpty()) {
            executed = false;
            break;
        }
        const QByteArray utf8 = prevName.toUtf8();
        OBSSourceAutoRelease prevSrc = obs_get_source_by_name(utf8.constData());
        if (!prevSrc) {
            executed = false;
            break;
        }
        const OBSWeakSource prevWeak = OBSGetWeakRef(prevSrc.Get());
        if (inputManager_) {
            inputManager_->cutToProgram(prevWeak);
        } else {
            obs_frontend_set_current_scene(prevSrc.Get());
        }
        logSummary = i18n::trFmt("Shortcuts.Log.ReturnCut", prevName);
        break;
    }

    case ShortcutActionKind::ReturnToPreviousPgmFade: {
        QString prevName = previousProgramSceneName_;
        if (prevName.isEmpty() && triggerManager_) {
            prevName = triggerManager_->previousProgramSceneName();
        }
        if (prevName.isEmpty()) {
            executed = false;
            break;
        }
        const QByteArray utf8 = prevName.toUtf8();
        OBSSourceAutoRelease prevSrc = obs_get_source_by_name(utf8.constData());
        if (!prevSrc) {
            executed = false;
            break;
        }
        if (obs_frontend_preview_program_mode_active()) {
            obs_frontend_set_current_preview_scene(prevSrc.Get());
            if (centerTransitionPanel_) {
                centerTransitionPanel_->executeTransitionFade(rule.paramMs > 0 ? rule.paramMs : -1);
            } else {
                obs_frontend_preview_program_trigger_transition();
            }
        } else {
            obs_frontend_set_current_scene(prevSrc.Get());
        }
        logSummary = i18n::trFmt("Shortcuts.Log.ReturnFade", prevName);
        break;
    }

    case ShortcutActionKind::FtbToggle:
        if (centerTransitionPanel_) {
            centerTransitionPanel_->toggleFtb();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::PreviewInput:
        if (!targetWeak) {
            executed = false;
            break;
        }
        if (inputManager_) {
            inputManager_->sendToPreview(targetWeak);
        } else {
            OBSSourceAutoRelease src = OBSGetStrongRef(targetWeak);
            if (src) {
                obs_frontend_set_current_preview_scene(src.Get());
            }
        }
        break;

    case ShortcutActionKind::CutInput:
        if (!targetWeak) {
            executed = false;
            break;
        }
        if (inputManager_) {
            inputManager_->cutToProgram(targetWeak);
        } else {
            OBSSourceAutoRelease src = OBSGetStrongRef(targetWeak);
            if (src) {
                obs_frontend_set_current_scene(src.Get());
            }
        }
        break;

    case ShortcutActionKind::FadeInput: {
        if (!targetWeak) {
            executed = false;
            break;
        }
        OBSSourceAutoRelease src = OBSGetStrongRef(targetWeak);
        if (!src) {
            executed = false;
            break;
        }
        if (obs_frontend_preview_program_mode_active()) {
            obs_frontend_set_current_preview_scene(src.Get());
            if (centerTransitionPanel_) {
                centerTransitionPanel_->executeTransitionFade(rule.paramMs > 0 ? rule.paramMs : -1);
            } else {
                obs_frontend_preview_program_trigger_transition();
            }
        } else {
            obs_frontend_set_current_scene(src.Get());
        }
        break;
    }

    case ShortcutActionKind::MergeInput: {
        if (!targetWeak) {
            executed = false;
            break;
        }
        OBSSourceAutoRelease src = OBSGetStrongRef(targetWeak);
        if (!src) {
            executed = false;
            break;
        }
        if (obs_frontend_preview_program_mode_active()) {
            obs_frontend_set_current_preview_scene(src.Get());
            if (centerTransitionPanel_) {
                centerTransitionPanel_->executeTransitionMerge();
            } else {
                obs_frontend_preview_program_trigger_transition();
            }
        } else {
            obs_frontend_set_current_scene(src.Get());
        }
        break;
    }

    case ShortcutActionKind::QuickPlayInput: {
        if (!targetWeak) {
            executed = false;
            break;
        }
        PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
        if (pl && pl->isPlaylistScene(targetWeak)) {
            const PlaylistSnapshot snap = pl->snapshot(targetWeak);
            if (!snap.items.empty()) {
                pl->playItemAt(targetWeak, std::max(0, snap.currentIndex));
            }
        } else {
            OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
            if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
                std::vector<OBSSource> mediaSources;
                collectMediaSourcesRecursive(scene, mediaSources);
                for (const OBSSource &ms : mediaSources) {
                    obs_source_media_restart(ms.Get());
                }
            }
        }
        if (inputManager_) {
            inputManager_->cutToProgram(targetWeak);
        } else {
            OBSSourceAutoRelease src = OBSGetStrongRef(targetWeak);
            if (src) {
                obs_frontend_set_current_scene(src.Get());
            }
        }
        break;
    }

    case ShortcutActionKind::DskToggle:
        if (dskEngine_) {
            dskEngine_->toggleSlotOnAir(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1));
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::DskOnAir:
        if (dskEngine_) {
            dskEngine_->setSlotOnAir(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1), true);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::DskOffAir:
        if (dskEngine_) {
            dskEngine_->setSlotOnAir(std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1), false);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::DskClearAll:
        if (dskEngine_) {
            dskEngine_->clearAll(false);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::DskAssignInput: {
        if (!dskEngine_ || !targetWeak) {
            executed = false;
            break;
        }
        const int slot = std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1);
        dskEngine_->assignSlot(slot, targetWeak);
        break;
    }

    case ShortcutActionKind::AudioToggleMuteInput:
        if (!targetWeak) {
            executed = false;
            break;
        }
        setSceneAudioMuted(targetWeak, 2);
        break;

    case ShortcutActionKind::AudioMuteInput:
        if (!targetWeak) {
            executed = false;
            break;
        }
        setSceneAudioMuted(targetWeak, 1);
        break;

    case ShortcutActionKind::AudioUnmuteInput:
        if (!targetWeak) {
            executed = false;
            break;
        }
        setSceneAudioMuted(targetWeak, 0);
        break;

    case ShortcutActionKind::AudioToggleBusRoute: {
        if (!audioBusManager_ || !targetWeak) {
            executed = false;
            break;
        }
        const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
        if (chIds.empty()) {
            executed = false;
            break;
        }
        const auto &channels = audioBusManager_->channels();
        for (const QString &id : chIds) {
            bool routed = false;
            for (const auto &ch : channels) {
                if (ch.id == id) {
                    routed = (ch.desiredBusMask & (1u << busIdx)) != 0;
                    break;
                }
            }
            audioBusManager_->setChannelBusEnabled(id, busIdx, !routed);
        }
        break;
    }

    case ShortcutActionKind::AudioToggleAfv:
        if (!audioBusManager_ || !targetWeak) {
            executed = false;
            break;
        }
        audioBusManager_->setSceneAfvEnabled(targetWeak, !audioBusManager_->isSceneAfvEnabled(targetWeak));
        break;

    case ShortcutActionKind::AudioToggleSoloInput: {
        if (!audioBusManager_ || !targetWeak) {
            executed = false;
            break;
        }
        const std::vector<QString> chIds = audioBusManager_->findChannelIdsForScene(targetWeak);
        if (chIds.empty()) {
            executed = false;
            break;
        }
        bool anySolo = false;
        const auto &channels = audioBusManager_->channels();
        for (const QString &id : chIds) {
            for (const auto &ch : channels) {
                if (ch.id == id && ch.soloEnabled) {
                    anySolo = true;
                    break;
                }
            }
            if (anySolo) {
                break;
            }
        }
        for (const QString &id : chIds) {
            audioBusManager_->setChannelSolo(id, !anySolo);
        }
        break;
    }

    case ShortcutActionKind::AudioBusToggleMute:
        if (audioBusManager_) {
            const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
            audioBusManager_->setBusMuted(busIdx, !audioBusManager_->isBusMuted(busIdx));
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::AudioBusToggleSolo:
        if (audioBusManager_) {
            const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
            const AudioBusState st = audioBusManager_->busState(busIdx);
            audioBusManager_->setBusSolo(busIdx, !st.soloEnabled);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::AudioBusToggleMonitor:
        if (audioBusManager_) {
            const int busIdx = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
            const AudioBusState st = audioBusManager_->busState(busIdx);
            audioBusManager_->setBusMonitor(busIdx, !st.monitorEnabled);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::AudioClearAllSolo:
        if (audioBusManager_) {
            audioBusManager_->clearAllSolo();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::MediaTogglePlayPause: {
        if (!targetWeak) {
            executed = false;
            break;
        }
        PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
        if (pl && pl->isPlaylistScene(targetWeak)) {
            pl->togglePlayPause(targetWeak);
        } else {
            OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
            if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
                std::vector<OBSSource> mediaSources;
                collectMediaSourcesRecursive(scene, mediaSources);
                for (const OBSSource &ms : mediaSources) {
                    const enum obs_media_state st = obs_source_media_get_state(ms.Get());
                    if (st == OBS_MEDIA_STATE_PLAYING) {
                        obs_source_media_play_pause(ms.Get(), true);
                    } else if (st == OBS_MEDIA_STATE_PAUSED) {
                        obs_source_media_play_pause(ms.Get(), false);
                    } else {
                        obs_source_media_restart(ms.Get());
                    }
                }
                executed = !mediaSources.empty();
            } else {
                executed = false;
            }
        }
        break;
    }

    case ShortcutActionKind::MediaRestart: {
        if (!targetWeak) {
            executed = false;
            break;
        }
        PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
        if (pl && pl->isPlaylistScene(targetWeak)) {
            const PlaylistSnapshot snap = pl->snapshot(targetWeak);
            if (!snap.items.empty()) {
                pl->playItemAt(targetWeak, std::max(0, snap.currentIndex));
            }
        } else {
            OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(targetWeak);
            if (obs_scene_t *scene = obs_scene_from_source(sceneSrc.Get())) {
                std::vector<OBSSource> mediaSources;
                collectMediaSourcesRecursive(scene, mediaSources);
                for (const OBSSource &ms : mediaSources) {
                    obs_source_media_restart(ms.Get());
                }
                executed = !mediaSources.empty();
            } else {
                executed = false;
            }
        }
        break;
    }

    case ShortcutActionKind::PlaylistNextItem:
    case ShortcutActionKind::PlaylistPrevItem: {
        PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
        if (!pl || !targetWeak || !pl->isPlaylistScene(targetWeak)) {
            executed = false;
            break;
        }
        if (rule.actionKind == ShortcutActionKind::PlaylistNextItem) {
            pl->nextItem(targetWeak);
        } else {
            pl->previousItem(targetWeak);
        }
        break;
    }

    case ShortcutActionKind::VideoOutputToggle:
        if (videoOutputManager_) {
            videoOutputManager_->toggleSlotActive(videoOutputManager_->resolveSlotIndex(rule.actionSlot));
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::TriggersGlobalToggle:
        if (triggerManager_) {
            triggerManager_->setGlobalEnabled(!triggerManager_->globalEnabled());
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::TriggersResetAll:
        if (triggerManager_) {
            triggerManager_->resetAllCounts();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::ObsRecordingToggle:
        if (obs_frontend_recording_active()) {
            obs_frontend_recording_stop();
        } else {
            obs_frontend_recording_start();
        }
        break;

    case ShortcutActionKind::ObsStreamingToggle:
        if (obs_frontend_streaming_active()) {
            obs_frontend_streaming_stop();
        } else {
            obs_frontend_streaming_start();
        }
        break;

    case ShortcutActionKind::ObsReplaySave:
        if (obs_frontend_replay_buffer_active()) {
            obs_frontend_replay_buffer_save();
        } else {
            obs_frontend_replay_buffer_start();
        }
        break;

    case ShortcutActionKind::ObsVirtualCamToggle:
        if (videoOutputManager_) {
            videoOutputManager_->toggleVirtualCamActive();
        } else if (obs_frontend_virtualcam_active()) {
            obs_frontend_stop_virtualcam();
        } else {
            obs_frontend_start_virtualcam();
        }
        break;

    case ShortcutActionKind::MultistreamToggleTarget:
        if (multistreamManager_) {
            const int idx = std::clamp(rule.actionSlot, 0, MultistreamManager::kMaxTargets - 1);
            if (multistreamManager_->isValidTargetIndex(idx)) {
                multistreamManager_->toggleTargetActive(idx);
            } else {
                executed = false;
            }
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::MultistreamStartAll:
        if (multistreamManager_) {
            multistreamManager_->startAllTargets();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::MultistreamStopAll:
        if (multistreamManager_) {
            multistreamManager_->stopAllTargets();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::VerticalRecordingToggle:
        if (verticalProgramManager_) {
            verticalProgramManager_->toggleRecording();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::VerticalOverlayToggle:
        if (verticalProgramManager_ &&
            !verticalProgramManager_->config().independentOverlaySceneName.isEmpty()) {
            verticalProgramManager_->toggleIndependentOverlay();
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::VerticalPanelToggle:
        if (layoutManager_) {
            layoutManager_->setVerticalPanelVisible(!layoutManager_->isVerticalPanelVisible());
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::VerticalSourceModeToggle:
        if (verticalProgramManager_) {
            const auto cur = verticalProgramManager_->config().sourceMode;
            const auto next = (cur == VerticalSourceMode::FollowProgram)
                ? VerticalSourceMode::FixedInput
                : VerticalSourceMode::FollowProgram;
            verticalProgramManager_->setSourceMode(next);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::VerticalFramingCycle:
        if (verticalProgramManager_) {
            bool usingOv = false;
            VerticalFramingConfig next = verticalProgramManager_->effectiveFramingForActiveSource(&usingOv);
            switch (next.mode) {
            case VerticalFramingMode::CropFill:
                next.mode = VerticalFramingMode::FitBlur;
                break;
            case VerticalFramingMode::FitBlur:
                next.mode = VerticalFramingMode::FitSolid;
                break;
            case VerticalFramingMode::FitSolid:
                next.mode = VerticalFramingMode::CropFill;
                break;
            }
            verticalProgramManager_->setActiveFramingQuick(next, usingOv);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::VerticalSafeZoneCycle:
        if (verticalProgramManager_) {
            const auto cur = verticalProgramManager_->config().safeZone;
            VerticalSafeZonePreset next = VerticalSafeZonePreset::Off;
            switch (cur) {
            case VerticalSafeZonePreset::Off:
                next = VerticalSafeZonePreset::GridCenter;
                break;
            case VerticalSafeZonePreset::GridCenter:
                next = VerticalSafeZonePreset::InstagramReels;
                break;
            case VerticalSafeZonePreset::InstagramReels:
                next = VerticalSafeZonePreset::TikTok;
                break;
            case VerticalSafeZonePreset::TikTok:
                next = VerticalSafeZonePreset::YouTubeShorts;
                break;
            case VerticalSafeZonePreset::YouTubeShorts:
                next = VerticalSafeZonePreset::Off;
                break;
            }
            verticalProgramManager_->setSafeZone(next);
        } else {
            executed = false;
        }
        break;

    case ShortcutActionKind::TbarControl:
    case ShortcutActionKind::TransitionDuration:
    case ShortcutActionKind::AudioSetVolumeInput:
    case ShortcutActionKind::AudioBusSetVolume:
        executed = false;
        break;
    }

    const QString scopeLabel = (rule.scope == ShortcutScope::Project) ? i18n::tr("Common.Project") : i18n::tr("Common.Global");
    QString keyLabel = triggerLabelOverride;
    if (keyLabel.isEmpty()) {
        if (rule.qtKey != 0) {
            keyLabel = formatKeyCombo(rule.qtKey, rule.qtModifiers);
        } else if (rule.midi.isValid()) {
            keyLabel = formatMidiTrigger(rule.midi);
        } else {
            keyLabel = formatKeyCombo(0, 0);
        }
    }
    const QString statusNote = executed
        ? QStringLiteral("[%1 • %2] %3").arg(sourceTag, scopeLabel, logSummary)
        : i18n::trFmt("Shortcuts.Log.TargetUnavailable", sourceTag, scopeLabel, logSummary);
    appendLog(keyLabel, statusNote);

    if (executed && feedbackProfileForAction(rule.actionKind) == MidiFeedbackProfile::MomentaryPulse) {
        activePulsesByRule_.insert(rule.id, QDateTime::currentMSecsSinceEpoch() + 300);
        refreshAllMidiFeedback(false);
        if (pulseTimer_) {
            pulseTimer_->start(300);
        }
    } else {
        scheduleRefreshMidiFeedback(false);
    }

    return executed;
}

void HotkeyManager::handleInputRenamed(const QString &oldName, const QString &newName)
{
    if (oldName.isEmpty() || newName.isEmpty() || oldName == newName) {
        return;
    }
    bool changed = false;
    for (auto &r : rules_) {
        if (r.targetMode == ShortcutTargetMode::ByName && r.targetSceneName == oldName) {
            r.targetSceneName = newName;
            changed = true;
        }
        if (actionUsesCustomTransition(r.actionKind) && r.transitionName == oldName) {
            r.transitionName = newName;
            changed = true;
        }
    }
    if (currentProgramSceneName_ == oldName) {
        currentProgramSceneName_ = newName;
    }
    if (previousProgramSceneName_ == oldName) {
        previousProgramSceneName_ = newName;
    }
    if (changed) {
        saveAllScopes();
        syncObsHotkeys();
        scheduleRefreshMidiFeedback(false);
        emit shortcutsChanged();
    }
}

void HotkeyManager::pruneRemovedCustomTransitionRules()
{
    if (inSceneCollectionCleanup_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    const QStringList existing = availableCustomTransitions();
    const size_t before = rules_.size();
    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(), [&existing](const ShortcutRule &r) {
            return actionUsesCustomTransition(r.actionKind) &&
                   !r.transitionName.isEmpty() &&
                   !existing.contains(r.transitionName);
        }),
        rules_.end());
    if (rules_.size() != before) {
        saveAllScopes();
        syncObsHotkeys();
        scheduleRefreshMidiFeedback(true);
        emit shortcutsChanged();
    }
}

void HotkeyManager::appendLog(const QString &keyText, const QString &actionSummary)
{
    ShortcutLogEntry entry;
    entry.timestampText = QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss"));
    entry.keyText = keyText;
    entry.actionSummary = actionSummary;

    recentLogs_.insert(recentLogs_.begin(), entry);
    if (static_cast<int>(recentLogs_.size()) > kMaxLogEntries) {
        recentLogs_.resize(kMaxLogEntries);
    }
    emit logsChanged();
}

void HotkeyManager::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("HotkeyManager::onFrontendEvent", [&]() {
        auto *self = static_cast<HotkeyManager *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED) {
            QPointer<HotkeyManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    OBSSourceAutoRelease pgm = obs_frontend_get_current_scene();
                    const QString newName = resolveObsSourceName(pgm.Get());
                    if (!newName.isEmpty() && newName != guard->currentProgramSceneName_) {
                        if (!guard->currentProgramSceneName_.isEmpty()) {
                            guard->previousProgramSceneName_ = guard->currentProgramSceneName_;
                        }
                        guard->currentProgramSceneName_ = newName;
                    }
                    guard->scheduleRefreshMidiFeedback(false);
                },
                Qt::QueuedConnection);
        } else if (event == OBS_FRONTEND_EVENT_PREVIEW_SCENE_CHANGED ||
                   event == OBS_FRONTEND_EVENT_STUDIO_MODE_ENABLED ||
                   event == OBS_FRONTEND_EVENT_STUDIO_MODE_DISABLED ||
                   event == OBS_FRONTEND_EVENT_RECORDING_STARTED ||
                   event == OBS_FRONTEND_EVENT_RECORDING_STOPPED ||
                   event == OBS_FRONTEND_EVENT_RECORDING_PAUSED ||
                   event == OBS_FRONTEND_EVENT_RECORDING_UNPAUSED ||
                   event == OBS_FRONTEND_EVENT_STREAMING_STARTED ||
                   event == OBS_FRONTEND_EVENT_STREAMING_STOPPED ||
                   event == OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED ||
                   event == OBS_FRONTEND_EVENT_VIRTUALCAM_STOPPED) {
            QPointer<HotkeyManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->scheduleRefreshMidiFeedback(false);
                    }
                },
                Qt::QueuedConnection);
        } else if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP) {
            QPointer<HotkeyManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    guard->inSceneCollectionCleanup_ = true;
                    guard->clearProjectRulesOnly();
                    guard->loadedFromObsDataThisCollection_ = false;
                    guard->previousProgramSceneName_.clear();
                    guard->currentProgramSceneName_.clear();
                    guard->syncObsHotkeys();
                    guard->scheduleRefreshMidiFeedback(true);
                    emit guard->shortcutsChanged();
                },
                Qt::QueuedConnection);
        } else if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED) {
            QPointer<HotkeyManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    guard->inSceneCollectionCleanup_ = false;
                    if (!guard->loadedFromObsDataThisCollection_) {
                        guard->loadProjectStateFromSettings();
                    }
                    OBSSourceAutoRelease pgm = obs_frontend_get_current_scene();
                    guard->currentProgramSceneName_ = resolveObsSourceName(pgm.Get());
                    guard->syncObsHotkeys();
                    guard->scheduleRefreshMidiFeedback(true);
                    emit guard->shortcutsChanged();
                },
                Qt::QueuedConnection);
        } else if (event == OBS_FRONTEND_EVENT_TRANSITION_LIST_CHANGED) {
            QPointer<HotkeyManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->pruneRemovedCustomTransitionRules();
                    }
                },
                Qt::QueuedConnection);
        } else if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_RENAMED) {
            QPointer<HotkeyManager> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    guard->saveProjectStateToSettings();
                    emit guard->shortcutsChanged();
                },
                Qt::QueuedConnection);
        }
    });
}

void HotkeyManager::onSourceRenamed(void *privateData, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("HotkeyManager::onSourceRenamed", [&]() {
        auto *self = static_cast<HotkeyManager *>(privateData);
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
        QPointer<HotkeyManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, oldName, newName]() {
                if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                    guard->handleInputRenamed(oldName, newName);
                }
            },
            Qt::QueuedConnection);
    });
}

void HotkeyManager::clearProjectRulesOnly()
{
    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(), [](const ShortcutRule &r) {
            return r.scope == ShortcutScope::Project;
        }),
        rules_.end());
}

void HotkeyManager::saveAllScopes() const
{
    saveGlobalToSettings();
    saveProjectStateToSettings();
}

void HotkeyManager::saveGlobalToSettings() const
{
    if (shutDown_) {
        return;
    }
    QJsonArray arr;
    for (const auto &r : rules_) {
        if (r.scope == ShortcutScope::Global) {
            arr.append(ruleToJson(r));
        }
    }
    const QByteArray jsonBytes = QJsonDocument(arr).toJson(QJsonDocument::Compact);

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kKeyGlobalEnabled), globalEnabled_);
    settings.setValue(QString::fromLatin1(kKeyOnlySwitcher), onlyInSwitcherMode_);
    settings.setValue(QString::fromLatin1(kKeyGlobalRulesJson), QString::fromUtf8(jsonBytes));
}

void HotkeyManager::loadGlobalFromSettings()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    globalEnabled_ = settings.value(QString::fromLatin1(kKeyGlobalEnabled), true).toBool();
    onlyInSwitcherMode_ = settings.value(QString::fromLatin1(kKeyOnlySwitcher), true).toBool();

    rules_.erase(
        std::remove_if(rules_.begin(), rules_.end(), [](const ShortcutRule &r) {
            return r.scope == ShortcutScope::Global;
        }),
        rules_.end());

    const QString jsonStr = settings.value(QString::fromLatin1(kKeyGlobalRulesJson)).toString();
    if (!jsonStr.isEmpty()) {
        QJsonParseError parseErr{};
        QString reason;
        const QJsonDocument doc = obs_inputswitcher::parseQtJsonBounded(
            jsonStr.toUtf8(), obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr, &reason);
        if (doc.isArray()) {
            const QJsonArray arr = doc.array();
            const qsizetype limit = std::min<qsizetype>(
                arr.size(), static_cast<qsizetype>(obs_inputswitcher::kMaxCollectionItems));
            for (qsizetype i = 0; i < limit; ++i) {
                const QJsonValue &val = arr.at(i);
                if (val.isObject()) {
                    ShortcutRule r = ruleFromJson(val.toObject(), ShortcutScope::Global);
                    r.scope = ShortcutScope::Global;
                    sanitizeRuleKey(r);
                    rules_.push_back(std::move(r));
                }
            }
        } else if (!reason.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid global shortcuts JSON: %s",
                 reason.toUtf8().constData());
        }
    }
}

obs_data_t *HotkeyManager::buildProjectSaveObsData() const
{
    obs_data_t *root = obs_data_create();
    OBSDataArrayAutoRelease arr = obs_data_array_create();
    for (const auto &r : rules_) {
        if (r.scope != ShortcutScope::Project) {
            continue;
        }
        OBSDataAutoRelease item = obs_data_create();
        writeRuleToObsData(item.Get(), r);
        obs_data_array_push_back(arr.Get(), item.Get());
    }
    obs_data_set_array(root, "project_rules", arr.Get());
    return root;
}

void HotkeyManager::applyLoadedProjectRootData(obs_data_t *root)
{
    clearProjectRulesOnly();
    if (!root) {
        return;
    }

    OBSDataArrayAutoRelease arr = obs_data_get_array(root, "project_rules");
    if (!arr) {
        return;
    }
    const QSet<QString> locallyKnownIds = loadLocallyKnownProjectRuleIds();
    const size_t count = obs_inputswitcher::safeClampCount(
        obs_data_array_count(arr.Get()), static_cast<size_t>(obs_inputswitcher::kMaxCollectionItems));
    for (size_t i = 0; i < count; ++i) {
        OBSDataAutoRelease item = obs_data_array_item(arr.Get(), i);
        if (item) {
            ShortcutRule r = readRuleFromObsData(item.Get());
            r.scope = ShortcutScope::Project;
            sanitizeRuleKey(r);
            if (r.enabled && isSensitiveBroadcastAction(r.actionKind) && !locallyKnownIds.contains(r.id)) {
                r.enabled = false;
                blog(LOG_WARNING,
                     "[InputSwitcher] Disabled newly imported project shortcut '%s' for sensitive broadcast action (%d)",
                     r.id.toUtf8().constData(),
                     static_cast<int>(r.actionKind));
            }
            rules_.push_back(std::move(r));
        }
    }
}

void HotkeyManager::saveProjectStateToSettings() const
{
    if (shutDown_) {
        return;
    }
    OBSDataAutoRelease root = buildProjectSaveObsData();
    const char *rawJson = root ? obs_data_get_json(root.Get()) : nullptr;
    if (!rawJson) {
        return;
    }

    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString key = QStringLiteral("shortcutsProjectStateV2/%1").arg(currentObsCollectionKey());
    settings.setValue(key, QByteArray(rawJson));
}

bool HotkeyManager::loadProjectStateFromSettings()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    const QString keyV2 = QStringLiteral("shortcutsProjectStateV2/%1").arg(currentObsCollectionKey());
    QByteArray rawJson = settings.value(keyV2).toByteArray();
    if (rawJson.isEmpty()) {
        const QString legacyKey = QStringLiteral("shortcutsProjectState/%1").arg(legacyObsCollectionKeySha1());
        rawJson = settings.value(legacyKey).toByteArray();
    }
    if (rawJson.isEmpty()) {
        clearProjectRulesOnly();
        return false;
    }

    QString parseErr;
    OBSDataAutoRelease root = obs_inputswitcher::parseObsJsonBounded(
        rawJson, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
    if (!root) {
        if (!parseErr.isEmpty()) {
            blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid saved project shortcuts JSON: %s",
                 parseErr.toUtf8().constData());
        }
        clearProjectRulesOnly();
        return false;
    }

    applyLoadedProjectRootData(root.Get());
    loadedFromObsDataThisCollection_ = false;
    return true;
}

void HotkeyManager::onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("HotkeyManager::onEarlySaveCallback", [&]() {
        Q_UNUSED(privateData);
        if (!saveData) {
            return;
        }

        if (saving) {
            if (s_activeHotkeyManager && !s_activeHotkeyManager->shutDown_.load(std::memory_order_acquire)) {
                OBSDataAutoRelease root = s_activeHotkeyManager->buildProjectSaveObsData();
                if (root) {
                    obs_data_set_obj(saveData, kSaveRootKey, root.Get());
                }
                s_activeHotkeyManager->saveProjectStateToSettings();
            }
            return;
        }

        OBSDataAutoRelease root = obs_data_get_obj(saveData, kSaveRootKey);
        const char *rawJson = root ? obs_data_get_json(root.Get()) : nullptr;
        const QByteArray jsonCopy = rawJson ? QByteArray(rawJson) : QByteArray();

        if (!s_activeHotkeyManager || s_activeHotkeyManager->shutDown_.load(std::memory_order_acquire)) {
            s_pendingProjectShortcutsJson = jsonCopy;
            return;
        }

        auto applyNow = [](HotkeyManager *mgr, const QByteArray &json) {
            if (!mgr || mgr->shutDown_.load(std::memory_order_acquire)) {
                return;
            }
            if (!json.isEmpty()) {
                QString parseErr;
                OBSDataAutoRelease parsed = obs_inputswitcher::parseObsJsonBounded(
                    json, obs_inputswitcher::kMaxSceneCollectionJsonBytes, &parseErr);
                if (parsed) {
                    mgr->applyLoadedProjectRootData(parsed.Get());
                    mgr->loadedFromObsDataThisCollection_ = true;
                } else if (!parseErr.isEmpty()) {
                    blog(LOG_WARNING, "[InputSwitcher] Ignoring invalid collection project shortcuts JSON: %s",
                         parseErr.toUtf8().constData());
                }
            }
            if (mgr->countByScope(ShortcutScope::Project) == 0 && !mgr->loadedFromObsDataThisCollection_) {
                mgr->loadProjectStateFromSettings();
            }
            mgr->syncObsHotkeys();
            mgr->scheduleRefreshMidiFeedback(true);
            emit mgr->shortcutsChanged();
        };

        if (QThread::currentThread() == s_activeHotkeyManager->thread()) {
            applyNow(s_activeHotkeyManager, jsonCopy);
        } else {
            QPointer<HotkeyManager> guard(s_activeHotkeyManager);
            QMetaObject::invokeMethod(
                s_activeHotkeyManager,
                [guard, jsonCopy, applyNow]() { applyNow(guard.data(), jsonCopy); },
                Qt::QueuedConnection);
        }
    });
}
