#include "ui/ShortcutsDialog.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/HotkeyManager.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/MidiController.hpp"
#include "core/MultistreamManager.hpp"
#include "core/VideoOutputManager.hpp"

#include <QAbstractItemView>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QEvent>
#include <QFocusEvent>
#include <QFont>
#include <QFrame>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStyle>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cstddef>
#include <functional>
#include <utility>

#include <obs.hpp>
#include <obs-frontend-api.h>

namespace {

namespace i18n = obs_inputswitcher::i18n;

void configureBoundedComboPopup(QComboBox *combo, int maxItems = 14, int maxHeightPx = 340)
{
    if (!combo) {
        return;
    }
    combo->setMaxVisibleItems(maxItems);
    if (QAbstractItemView *view = combo->view()) {
        view->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        view->setMaximumHeight(maxHeightPx);
    }
}

QString shortenText(const QString &text, int maxLen = 28)
{
    if (text.size() <= maxLen) {
        return text;
    }
    return text.left(maxLen - 3) + QStringLiteral("...");
}

bool isTextEntryFocusedInWidget()
{
    if (QApplication::activePopupWidget() != nullptr) {
        return true;
    }
    QWidget *focus = QApplication::focusWidget();
    while (focus) {
        if (qobject_cast<QLineEdit *>(focus) ||
            qobject_cast<QTextEdit *>(focus) ||
            qobject_cast<QPlainTextEdit *>(focus) ||
            qobject_cast<QAbstractSpinBox *>(focus)) {
            return true;
        }
        focus = focus->parentWidget();
    }
    return false;
}

QStringList collectAvailableInputNames(InputManager *inputMgr)
{
    QStringList names;
    if (inputMgr) {
        for (const auto &entry : inputMgr->cachedEntries()) {
            names.append(entry.name);
        }
    }
    if (names.isEmpty()) {
        obs_frontend_source_list list = {};
        obs_frontend_get_scenes(&list);
        for (size_t i = 0; i < list.sources.num; ++i) {
            if (obs_source_t *s = list.sources.array[i]) {
                if (const char *raw = obs_source_get_name(s)) {
                    names.append(QString::fromUtf8(raw));
                }
            }
        }
        obs_frontend_source_list_free(&list);
    }
    return names;
}

struct ActionCategoryGroup {
    const char *headerKey;
    std::vector<ShortcutActionKind> actions;
};

const std::vector<ActionCategoryGroup> &categorizedShortcutActions()
{
    static const std::vector<ActionCategoryGroup> kGroups = {
        {
            "Shortcuts.Cat.Transitions",
            {
                ShortcutActionKind::Cut,
                ShortcutActionKind::Fade,
                ShortcutActionKind::Merge,
                ShortcutActionKind::ReturnToPreviousPgmCut,
                ShortcutActionKind::ReturnToPreviousPgmFade,
                ShortcutActionKind::FtbToggle,
            },
        },
        {
            "Shortcuts.Cat.Inputs",
            {
                ShortcutActionKind::PreviewInput,
                ShortcutActionKind::CutInput,
                ShortcutActionKind::FadeInput,
                ShortcutActionKind::MergeInput,
                ShortcutActionKind::QuickPlayInput,
            },
        },
        {
            "Shortcuts.Cat.Dsk",
            {
                ShortcutActionKind::DskToggle,
                ShortcutActionKind::DskOnAir,
                ShortcutActionKind::DskOffAir,
                ShortcutActionKind::DskClearAll,
                ShortcutActionKind::DskAssignInput,
            },
        },
        {
            "Shortcuts.Cat.AudioBuses",
            {
                ShortcutActionKind::AudioToggleMuteInput,
                ShortcutActionKind::AudioMuteInput,
                ShortcutActionKind::AudioUnmuteInput,
                ShortcutActionKind::AudioToggleBusRoute,
                ShortcutActionKind::AudioToggleAfv,
                ShortcutActionKind::AudioToggleSoloInput,
                ShortcutActionKind::AudioBusToggleMute,
                ShortcutActionKind::AudioBusToggleSolo,
                ShortcutActionKind::AudioBusToggleMonitor,
                ShortcutActionKind::AudioClearAllSolo,
            },
        },
        {
            "Shortcuts.Cat.MediaPlaylist",
            {
                ShortcutActionKind::MediaTogglePlayPause,
                ShortcutActionKind::MediaRestart,
                ShortcutActionKind::PlaylistNextItem,
                ShortcutActionKind::PlaylistPrevItem,
            },
        },
        {
            "Shortcuts.Cat.OutputsTriggersObs",
            {
                ShortcutActionKind::VideoOutputToggle,
                ShortcutActionKind::TriggersGlobalToggle,
                ShortcutActionKind::TriggersResetAll,
                ShortcutActionKind::ObsRecordingToggle,
                ShortcutActionKind::ObsStreamingToggle,
                ShortcutActionKind::ObsReplaySave,
                ShortcutActionKind::ObsVirtualCamToggle,
                ShortcutActionKind::MultistreamToggleTarget,
                ShortcutActionKind::MultistreamStartAll,
                ShortcutActionKind::MultistreamStopAll,
            },
        },
        {
            "Shortcuts.Cat.Vertical",
            {
                ShortcutActionKind::VerticalRecordingToggle,
                ShortcutActionKind::VerticalOverlayToggle,
                ShortcutActionKind::VerticalPanelToggle,
                ShortcutActionKind::VerticalSourceModeToggle,
                ShortcutActionKind::VerticalFramingCycle,
                ShortcutActionKind::VerticalSafeZoneCycle,
            },
        },
        {
            "Shortcuts.Cat.FadersKnobs",
            {
                ShortcutActionKind::AudioSetVolumeInput,
                ShortcutActionKind::AudioBusSetVolume,
                ShortcutActionKind::TbarControl,
                ShortcutActionKind::TransitionDuration,
            },
        },
    };
    return kGroups;
}

void applyActionModelHeaderTheme(QComboBox *combo, const ThemeStyle::Tokens &t)
{
    if (!combo) {
        return;
    }
    if (auto *model = qobject_cast<QStandardItemModel *>(combo->model())) {
        for (int r = 0; r < model->rowCount(); ++r) {
            if (QStandardItem *item = model->item(r)) {
                if (!item->data(Qt::UserRole).isValid()) {
                    item->setForeground(t.comboHeaderFgColor);
                    item->setBackground(t.comboHeaderBgColor);
                }
            }
        }
    }
}

void populateCategorizedActionCombo(QComboBox *combo, bool includeCustomTransition = false)
{
    if (!combo) {
        return;
    }
    const ThemeStyle::Tokens initTokens = ThemeStyle::tokens();
    auto *actionModel = new QStandardItemModel(combo);
    QFont headerFont = combo->font();
    headerFont.setBold(true);
    for (const ActionCategoryGroup &group : categorizedShortcutActions()) {
        auto *hdrItem = new QStandardItem(QStringLiteral("— %1 —").arg(i18n::tr(group.headerKey).toUpper()));
        hdrItem->setFlags(Qt::NoItemFlags);
        hdrItem->setData(QVariant(), Qt::UserRole);
        hdrItem->setFont(headerFont);
        hdrItem->setForeground(initTokens.comboHeaderFgColor);
        hdrItem->setBackground(initTokens.comboHeaderBgColor);
        actionModel->appendRow(hdrItem);

        for (ShortcutActionKind kind : group.actions) {
            auto *actItem = new QStandardItem(HotkeyManager::actionDisplayName(kind));
            actItem->setData(static_cast<int>(kind), Qt::UserRole);
            actionModel->appendRow(actItem);

            if (includeCustomTransition && kind == ShortcutActionKind::Merge) {
                auto *customItem = new QStandardItem(
                    HotkeyManager::actionDisplayName(ShortcutActionKind::CustomTransition));
                customItem->setData(static_cast<int>(ShortcutActionKind::CustomTransition), Qt::UserRole);
                actionModel->appendRow(customItem);
            }
        }
    }
    combo->setModel(actionModel);
}

void populateRuleTargetCombo(QComboBox *targetCombo, InputManager *inputManager, ShortcutRule &rule)
{
    if (!targetCombo) {
        return;
    }
    const QSignalBlocker blocker(targetCombo);
    targetCombo->clear();

    bool allowPgm = false;
    bool allowPvw = false;
    if (!HotkeyManager::actionUsesTargetInput(rule.actionKind, &allowPgm, &allowPvw)) {
        return;
    }

    if (allowPgm) {
        targetCombo->addItem(i18n::tr("Shortcuts.Target.CurrentProgram"),
                             static_cast<int>(ShortcutTargetMode::CurrentProgram));
    }
    if (allowPvw) {
        targetCombo->addItem(i18n::tr("Shortcuts.Target.CurrentPreview"),
                             static_cast<int>(ShortcutTargetMode::CurrentPreview));
    }

    const QStringList names = collectAvailableInputNames(inputManager);
    for (int pos = 1; pos <= HotkeyManager::kMaxPositionTargets; ++pos) {
        const QString label = (pos - 1 < names.size())
            ? i18n::trFmt("Shortcuts.Target.PositionNamed", pos, shortenText(names.at(pos - 1), 22))
            : i18n::trFmt("Shortcuts.Target.PositionDynamic", pos);
        targetCombo->addItem(label, static_cast<int>(ShortcutTargetMode::ByPosition));
        targetCombo->setItemData(targetCombo->count() - 1, pos, Qt::UserRole + 1);
    }

    if (!names.isEmpty()) {
        targetCombo->insertSeparator(targetCombo->count());
        for (const QString &name : names) {
            targetCombo->addItem(i18n::trFmt("Shortcuts.Target.FixedNamed", shortenText(name, 26)),
                                 static_cast<int>(ShortcutTargetMode::ByName));
            targetCombo->setItemData(targetCombo->count() - 1, name, Qt::UserRole + 1);
        }
    }

    if (rule.targetMode == ShortcutTargetMode::ByName &&
        !rule.targetSceneName.isEmpty() &&
        !names.contains(rule.targetSceneName)) {
        targetCombo->addItem(
            i18n::trFmt("Shortcuts.Target.FixedMissing", shortenText(rule.targetSceneName, 22)),
            static_cast<int>(ShortcutTargetMode::ByName));
        targetCombo->setItemData(targetCombo->count() - 1, rule.targetSceneName, Qt::UserRole + 1);
    }

    int foundIdx = -1;
    for (int i = 0; i < targetCombo->count(); ++i) {
        const int m = targetCombo->itemData(i, Qt::UserRole).toInt();
        if (static_cast<ShortcutTargetMode>(m) != rule.targetMode) {
            continue;
        }
        if (rule.targetMode == ShortcutTargetMode::ByPosition) {
            if (targetCombo->itemData(i, Qt::UserRole + 1).toInt() == rule.targetIndex) {
                foundIdx = i;
                break;
            }
        } else if (rule.targetMode == ShortcutTargetMode::ByName) {
            if (targetCombo->itemData(i, Qt::UserRole + 1).toString() == rule.targetSceneName) {
                foundIdx = i;
                break;
            }
        } else {
            foundIdx = i;
            break;
        }
    }

    if (foundIdx < 0) {
        if (rule.targetMode == ShortcutTargetMode::CurrentProgram ||
            rule.targetMode == ShortcutTargetMode::CurrentPreview) {
            rule.targetMode = ShortcutTargetMode::ByPosition;
            rule.targetIndex = 1;
            for (int i = 0; i < targetCombo->count(); ++i) {
                if (targetCombo->itemData(i, Qt::UserRole).toInt() == static_cast<int>(ShortcutTargetMode::ByPosition) &&
                    targetCombo->itemData(i, Qt::UserRole + 1).toInt() == 1) {
                    foundIdx = i;
                    break;
                }
            }
        }
    }
    if (foundIdx >= 0) {
        targetCombo->setCurrentIndex(foundIdx);
    }
}

void populateRuleSlotCombo(QComboBox *slotCombo,
                           QLabel *slotLabel,
                           ShortcutRule &rule,
                           VideoOutputManager *videoOutMgr,
                           MultistreamManager *multistreamMgr)
{
    if (!slotCombo || !slotLabel) {
        return;
    }
    const QSignalBlocker blocker(slotCombo);
    slotCombo->clear();

    if (HotkeyManager::actionUsesDskSlot(rule.actionKind)) {
        slotLabel->setText(i18n::tr("Shortcuts.UI.DskLabel"));
        for (int i = 0; i < DskEngine::kSlotCount; ++i) {
            slotCombo->addItem(i18n::trFmt("Common.DskN", i + 1), i);
        }
        rule.actionSlot = std::clamp(rule.actionSlot, 0, DskEngine::kSlotCount - 1);
    } else if (HotkeyManager::actionUsesBusSlot(rule.actionKind)) {
        slotLabel->setText(i18n::tr("Shortcuts.UI.BusLabel"));
        for (int i = 0; i < AudioBusManager::kBusCount; ++i) {
            slotCombo->addItem(AudioBusManager::busFullLabel(i), i);
        }
        rule.actionSlot = std::clamp(rule.actionSlot, 0, AudioBusManager::kBusCount - 1);
    } else if (HotkeyManager::actionUsesVideoOutputSlot(rule.actionKind)) {
        slotLabel->setText(i18n::tr("Shortcuts.UI.OutputLabel"));
        if (videoOutMgr) {
            for (const VideoOutputSlotConfig &cfg : videoOutMgr->allConfiguredSlots()) {
                slotCombo->addItem(videoOutMgr->slotDisplayLabel(cfg.index), cfg.index);
            }
            rule.actionSlot = videoOutMgr->resolveSlotIndex(rule.actionSlot);
        } else {
            for (int i = 0; i < VideoOutputManager::kDefaultConfigurableSlotCount; ++i) {
                slotCombo->addItem(i18n::trFmt("Common.OutputN", i + 1), i);
            }
            slotCombo->addItem(i18n::tr("VideoOutputs.VirtualCamera"), VideoOutputManager::kVirtualCamSlotIndex);
            if (rule.actionSlot != VideoOutputManager::kVirtualCamSlotIndex) {
                rule.actionSlot = std::clamp(rule.actionSlot, 0, VideoOutputManager::kDefaultConfigurableSlotCount - 1);
            }
        }
    } else if (HotkeyManager::actionUsesMultistreamSlot(rule.actionKind)) {
        slotLabel->setText(i18n::tr("Shortcuts.UI.MultistreamTargetLabel"));
        const int count = (multistreamMgr && multistreamMgr->targetCount() > 0)
            ? multistreamMgr->targetCount()
            : MultistreamManager::kMaxTargets;
        for (int i = 0; i < count; ++i) {
            const QString label = (multistreamMgr && multistreamMgr->isValidTargetIndex(i))
                ? multistreamMgr->targetDisplayLabel(i)
                : i18n::trFmt("Common.MultistreamTargetN", i + 1);
            slotCombo->addItem(label, i);
        }
        rule.actionSlot = std::clamp(rule.actionSlot, 0, std::max(0, count - 1));
    } else if (HotkeyManager::actionUsesCustomTransition(rule.actionKind)) {
        slotLabel->setText(i18n::tr("Shortcuts.UI.TransitionLabel"));
        const QStringList transitions = HotkeyManager::availableCustomTransitions();
        for (const QString &name : transitions) {
            slotCombo->addItem(name, name);
        }
        if (!rule.transitionName.isEmpty() && !transitions.contains(rule.transitionName)) {
            slotCombo->addItem(rule.transitionName, rule.transitionName);
        }
        if (rule.transitionName.isEmpty() && !transitions.isEmpty()) {
            rule.transitionName = transitions.first();
        }
        const int tIdx = slotCombo->findData(rule.transitionName);
        if (tIdx >= 0) {
            slotCombo->setCurrentIndex(tIdx);
        }
        return;
    } else {
        return;
    }

    const int idx = slotCombo->findData(rule.actionSlot);
    if (idx >= 0) {
        slotCombo->setCurrentIndex(idx);
    }
}

class KeyCaptureButton final : public QPushButton {
public:
    explicit KeyCaptureButton(HotkeyManager *hotkeyManager, QWidget *parent = nullptr)
        : QPushButton(parent),
          hotkeyManager_(hotkeyManager)
    {
        setObjectName(QStringLiteral("KeyCaptureButton"));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setMinimumWidth(148);
        setFixedHeight(28);
        setToolTip(i18n::tr("Shortcuts.UI.CaptureKeyTip"));

        connect(this, &QPushButton::clicked, this, [this]() {
            if (capturing_) {
                cancelCapture();
            } else {
                startCapture();
            }
        });
        updateButtonVisual();
    }

    ~KeyCaptureButton() override
    {
        cancelCapture();
    }

    void setCombo(int qtKey, int qtModifiers)
    {
        qtKey_ = qtKey;
        qtModifiers_ = qtModifiers;
        if (!capturing_) {
            updateButtonVisual();
        }
    }

    void cancelCapture()
    {
        if (!capturing_) {
            return;
        }
        capturing_ = false;
        if (hotkeyManager_) {
            hotkeyManager_->setCapturingKey(false);
        }
        updateButtonVisual();
    }

    std::function<void(int key, int mods)> onCaptured;
    std::function<void(const QString &keyText, const QString &reason)> onRejected;
    std::function<void()> onBeforeStartCapture;

protected:
    bool event(QEvent *e) override
    {
        if (capturing_ && e && e->type() == QEvent::ShortcutOverride) {
            e->accept();
            return true;
        }
        return QPushButton::event(e);
    }

    void keyPressEvent(QKeyEvent *event) override
    {
        if (!capturing_) {
            QPushButton::keyPressEvent(event);
            return;
        }

        if (event->key() == Qt::Key_Escape && event->modifiers() == Qt::NoModifier) {
            cancelCapture();
            event->accept();
            return;
        }

        int normKey = 0;
        int normMods = 0;
        if (!HotkeyManager::normalizeKeyEvent(event, normKey, normMods)) {
            event->accept();
            return;
        }

        QString forbiddenReason;
        if (HotkeyManager::isForbiddenSystemShortcut(normKey, normMods, &forbiddenReason)) {
            const QString rejectedText = HotkeyManager::formatKeyCombo(normKey, normMods);
            cancelCapture();
            if (onRejected) {
                onRejected(rejectedText, forbiddenReason);
            }
            event->accept();
            return;
        }

        capturing_ = false;
        if (hotkeyManager_) {
            hotkeyManager_->setCapturingKey(false);
        }
        qtKey_ = normKey;
        qtModifiers_ = normMods;
        updateButtonVisual();

        if (onCaptured) {
            onCaptured(normKey, normMods);
        }
        event->accept();
    }

    void focusOutEvent(QFocusEvent *event) override
    {
        cancelCapture();
        QPushButton::focusOutEvent(event);
    }

    void hideEvent(QHideEvent *event) override
    {
        cancelCapture();
        QPushButton::hideEvent(event);
    }

private:
    void startCapture()
    {
        if (onBeforeStartCapture) {
            onBeforeStartCapture();
        }
        capturing_ = true;
        if (hotkeyManager_) {
            hotkeyManager_->setCapturingKey(true);
        }
        setFocus();
        updateButtonVisual();
    }

    void updateButtonVisual()
    {
        setProperty("capturing", capturing_);
        setProperty("emptyKey", !capturing_ && qtKey_ == 0);
        if (capturing_) {
            setText(i18n::tr("Shortcuts.UI.PressKeyPrompt"));
        } else {
            setText(HotkeyManager::formatKeyCombo(qtKey_, qtModifiers_));
        }
        ThemeStyle::repolish(this);
    }

    QPointer<HotkeyManager> hotkeyManager_;
    int qtKey_ = 0;
    int qtModifiers_ = 0;
    bool capturing_ = false;
};

class MidiCaptureButton final : public QPushButton {
public:
    explicit MidiCaptureButton(HotkeyManager *hotkeyManager, QWidget *parent = nullptr)
        : QPushButton(parent),
          hotkeyManager_(hotkeyManager)
    {
        setObjectName(QStringLiteral("MidiCaptureButton"));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setMinimumWidth(148);
        setFixedHeight(28);
        setToolTip(i18n::tr("Shortcuts.MIDI.LearnTip"));

        connect(this, &QPushButton::clicked, this, [this]() {
            MidiController *midiCtrl = hotkeyManager_ ? hotkeyManager_->midiController() : nullptr;
            if (!midiCtrl || !midiCtrl->isMidiAllowedByLicense()) {
                LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Midi"));
                return;
            }
            if (capturing_) {
                cancelCapture();
            } else {
                startCapture();
            }
        });
        updateButtonVisual();
    }

    ~MidiCaptureButton() override
    {
        cancelCapture();
    }

    void setBinding(const MidiBinding &binding)
    {
        binding_ = binding;
        if (!capturing_) {
            updateButtonVisual();
        }
    }

    void setContinuousMode(bool continuous)
    {
        if (continuousMode_ != continuous) {
            continuousMode_ = continuous;
            updateButtonVisual();
        }
    }

    bool isCapturing() const { return capturing_; }

    void cancelCapture()
    {
        if (!capturing_) {
            return;
        }
        capturing_ = false;
        if (hotkeyManager_) {
            hotkeyManager_->setCapturingMidi(false);
        }
        updateButtonVisual();
    }

    std::function<void()> onBeforeStartCapture;

protected:
    void keyPressEvent(QKeyEvent *event) override
    {
        if (capturing_ && event->key() == Qt::Key_Escape) {
            cancelCapture();
            event->accept();
            return;
        }
        QPushButton::keyPressEvent(event);
    }

    void hideEvent(QHideEvent *event) override
    {
        cancelCapture();
        QPushButton::hideEvent(event);
    }

private:
    void startCapture()
    {
        if (onBeforeStartCapture) {
            onBeforeStartCapture();
        }
        capturing_ = true;
        if (hotkeyManager_) {
            hotkeyManager_->setCapturingMidi(true);
        }
        setFocus();
        updateButtonVisual();
    }

    void updateButtonVisual()
    {
        setProperty("capturing", capturing_);
        setProperty("emptyMidi", !capturing_ && !binding_.isValid());
        if (capturing_) {
            setText(i18n::tr(continuousMode_ ? "Shortcuts.MIDI.MoveFaderPrompt" : "Shortcuts.MIDI.PressPadPrompt"));
        } else if (binding_.isValid()) {
            setText(MidiController::formatMidiBinding(binding_.type, binding_.channel, binding_.number));
        } else {
            setText(i18n::tr("Shortcuts.MIDI.None"));
        }
        ThemeStyle::repolish(this);
    }

    QPointer<HotkeyManager> hotkeyManager_;
    MidiBinding binding_;
    bool capturing_ = false;
    bool continuousMode_ = false;
};

class ShortcutRuleEditorDialog final : public QDialog {
public:
    ShortcutRuleEditorDialog(const ShortcutRule &initialRule,
                             bool isNewRule,
                             HotkeyManager *hotkeyManager,
                             InputManager *inputManager,
                             QWidget *parent = nullptr)
        : QDialog(parent),
          rule_(initialRule),
          isNewRule_(isNewRule),
          hotkeyManager_(hotkeyManager),
          inputManager_(inputManager)
    {
        setModal(true);
        setWindowTitle(i18n::tr(isNewRule_ ? "Shortcuts.Editor.TitleNew" : "Shortcuts.Editor.TitleEdit"));
        ThemeStyle::applyAppIcon(this);
        resize(790, 560);
        setMinimumSize(690, 480);

        if (rule_.midiFeedbacks.empty()) {
            MidiFeedbackOutput tmpl;
            tmpl.enabled = false;
            tmpl.inheritTrigger = true;
            if (rule_.midi.isValid()) {
                tmpl.type = rule_.midi.type;
                tmpl.channel = rule_.midi.channel;
                tmpl.number = rule_.midi.number;
            }
            tmpl.tallyMode = HotkeyManager::defaultTallyModeForAction(rule_.actionKind);
            HotkeyManager::applyLedPreset(tmpl, MidiLedPreset::MonoBlink, rule_.actionKind);
            rule_.midiFeedbacks.push_back(std::move(tmpl));
        }
        ledAdvancedExpanded_.resize(rule_.midiFeedbacks.size(), false);
        ledTestSteps_.resize(rule_.midiFeedbacks.size(), 0);

        warningTimer_ = new QTimer(this);
        warningTimer_->setSingleShot(true);
        warningTimer_->setInterval(5000);
        connect(warningTimer_, &QTimer::timeout, this, [this]() {
            if (warningBanner_) {
                warningBanner_->setVisible(false);
            }
        });

        setupUi();
        applyStyle();
        ThemeStyle::connectThemeChanged(this, [this]() { applyStyle(); });

        if (hotkeyManager_ && hotkeyManager_->midiController()) {
            MidiController *midiCtrl = hotkeyManager_->midiController();
            connect(midiCtrl, &MidiController::midiInputReceived, this, [this](const MidiMessage &msg) {
                onMidiInputReceived(msg);
            });
            connect(midiCtrl, &MidiController::devicesChanged, this, [this]() {
                rebuildLedOutputsUi();
                populateAxisOutputPortsCombo();
            });
        }
        if (LicenseManager *lm = LicenseManager::instance()) {
            connect(lm, &LicenseManager::licenseStateChanged, this, [this]() {
                updateContextualVisibility();
                rebuildLedOutputsUi();
            });
        }

        loadRuleToUi();
    }

    ~ShortcutRuleEditorDialog() override
    {
        if (keyCaptureBtn_) {
            keyCaptureBtn_->cancelCapture();
        }
        if (midiCaptureBtn_) {
            midiCaptureBtn_->cancelCapture();
        }
        if (hotkeyManager_) {
            hotkeyManager_->setCapturingKey(false);
            hotkeyManager_->setCapturingMidi(false);
        }
    }

    ShortcutRule resultRule() const { return rule_; }

protected:
    void changeEvent(QEvent *event) override
    {
        QDialog::changeEvent(event);
        if (!applyingTheme_ && event &&
            (event->type() == QEvent::PaletteChange ||
             event->type() == QEvent::ApplicationPaletteChange ||
             event->type() == QEvent::StyleChange)) {
            applyStyle();
        }
    }

    void closeEvent(QCloseEvent *event) override
    {
        if (keyCaptureBtn_) {
            keyCaptureBtn_->cancelCapture();
        }
        if (midiCaptureBtn_) {
            midiCaptureBtn_->cancelCapture();
        }
        QDialog::closeEvent(event);
    }

private:
    void setupUi()
    {
        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        warningBanner_ = new QLabel(this);
        warningBanner_->setObjectName(QStringLiteral("WarningBanner"));
        warningBanner_->setWordWrap(true);
        warningBanner_->setVisible(false);
        root->addWidget(warningBanner_);

        // Seção 1: Gatilho (Teclado & MIDI)
        auto *secTrigger = new QFrame(this);
        secTrigger->setObjectName(QStringLiteral("EditorSection"));
        auto *trigLay = new QVBoxLayout(secTrigger);
        trigLay->setContentsMargins(12, 10, 12, 10);
        trigLay->setSpacing(8);

        auto *trigTitle = new QLabel(i18n::tr("Shortcuts.Editor.SectionTrigger"), secTrigger);
        trigTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        trigLay->addWidget(trigTitle);

        auto *trigRow1 = new QHBoxLayout();
        trigRow1->setSpacing(10);

        enabledCheck_ = new QCheckBox(i18n::tr("Common.Active"), secTrigger);
        connect(enabledCheck_, &QCheckBox::toggled, secTrigger, [this](bool checked) {
            if (!syncing_) {
                rule_.enabled = checked;
            }
        });
        trigRow1->addWidget(enabledCheck_);

        auto *scopeLbl = new QLabel(i18n::tr("Shortcuts.UI.ScopeLabel"), secTrigger);
        scopeLbl->setObjectName(QStringLiteral("MutedLabel"));
        trigRow1->addWidget(scopeLbl);

        scopeCombo_ = new QComboBox(secTrigger);
        scopeCombo_->setMinimumWidth(125);
        scopeCombo_->addItem(i18n::tr("Common.Global"), static_cast<int>(ShortcutScope::Global));
        scopeCombo_->addItem(i18n::tr("Common.Project"), static_cast<int>(ShortcutScope::Project));
        scopeCombo_->setToolTip(i18n::tr("Shortcuts.UI.ScopeTooltip"));
        connect(scopeCombo_, &QComboBox::currentIndexChanged, secTrigger, [this]() {
            if (!syncing_) {
                rule_.scope = static_cast<ShortcutScope>(scopeCombo_->currentData().toInt());
            }
        });
        trigRow1->addWidget(scopeCombo_);

        trigRow1->addStretch(1);
        trigLay->addLayout(trigRow1);

        auto *trigRow2 = new QHBoxLayout();
        trigRow2->setSpacing(6);

        keyLbl_ = new QLabel(i18n::tr("Shortcuts.UI.KeyLabel"), secTrigger);
        keyLbl_->setObjectName(QStringLiteral("MutedLabel"));
        trigRow2->addWidget(keyLbl_);

        keyCaptureBtn_ = new KeyCaptureButton(hotkeyManager_.data(), secTrigger);
        keyCaptureBtn_->onBeforeStartCapture = [this]() {
            if (midiCaptureBtn_) {
                midiCaptureBtn_->cancelCapture();
            }
        };
        keyCaptureBtn_->onCaptured = [this](int key, int mods) {
            rule_.qtKey = key;
            rule_.qtModifiers = mods;
            clearKeyBtn_->setEnabled(rule_.qtKey != 0);
        };
        keyCaptureBtn_->onRejected = [this](const QString &keyText, const QString &reason) {
            if (warningBanner_) {
                warningBanner_->setText(i18n::trFmt("Shortcuts.UI.ForbiddenWarning", keyText, reason));
                warningBanner_->setVisible(true);
            }
            if (warningTimer_) {
                warningTimer_->start();
            }
        };
        trigRow2->addWidget(keyCaptureBtn_);

        clearKeyBtn_ = new QPushButton(QStringLiteral("X"), secTrigger);
        clearKeyBtn_->setObjectName(QStringLiteral("ClearKeyBtn"));
        clearKeyBtn_->setFixedSize(26, 28);
        clearKeyBtn_->setCursor(Qt::PointingHandCursor);
        clearKeyBtn_->setToolTip(i18n::tr("Shortcuts.UI.ClearKeyTip"));
        connect(clearKeyBtn_, &QPushButton::clicked, secTrigger, [this]() {
            if (keyCaptureBtn_) {
                keyCaptureBtn_->cancelCapture();
                keyCaptureBtn_->setCombo(0, 0);
            }
            rule_.qtKey = 0;
            rule_.qtModifiers = 0;
            clearKeyBtn_->setEnabled(false);
        });
        trigRow2->addWidget(clearKeyBtn_);

        auto *midiLbl = new QLabel(i18n::tr("Shortcuts.MIDI.FieldLabel"), secTrigger);
        midiLbl->setObjectName(QStringLiteral("MutedLabel"));
        trigRow2->addWidget(midiLbl);

        midiCaptureBtn_ = new MidiCaptureButton(hotkeyManager_.data(), secTrigger);
        midiCaptureBtn_->onBeforeStartCapture = [this]() {
            if (keyCaptureBtn_) {
                keyCaptureBtn_->cancelCapture();
            }
        };
        trigRow2->addWidget(midiCaptureBtn_);

        clearMidiBtn_ = new QPushButton(QStringLiteral("X"), secTrigger);
        clearMidiBtn_->setObjectName(QStringLiteral("ClearKeyBtn"));
        clearMidiBtn_->setFixedSize(26, 28);
        clearMidiBtn_->setCursor(Qt::PointingHandCursor);
        clearMidiBtn_->setToolTip(i18n::tr("Shortcuts.MIDI.ClearTip"));
        connect(clearMidiBtn_, &QPushButton::clicked, secTrigger, [this]() {
            if (midiCaptureBtn_) {
                midiCaptureBtn_->cancelCapture();
            }
            const MidiTriggerEdge preservedEdge = rule_.midi.triggerEdge;
            rule_.midi = MidiBinding{};
            rule_.midi.triggerEdge = preservedEdge;
            if (midiCaptureBtn_) {
                midiCaptureBtn_->setBinding(rule_.midi);
            }
            clearMidiBtn_->setEnabled(false);
            rebuildLedOutputsUi();
        });
        trigRow2->addWidget(clearMidiBtn_);

        edgeLbl_ = new QLabel(i18n::tr("Shortcuts.MIDI.TriggerEdgeLabel"), secTrigger);
        edgeLbl_->setObjectName(QStringLiteral("MutedLabel"));
        trigRow2->addWidget(edgeLbl_);

        triggerEdgeCombo_ = new QComboBox(secTrigger);
        triggerEdgeCombo_->setMinimumWidth(140);
        triggerEdgeCombo_->setToolTip(i18n::tr("Shortcuts.MIDI.EdgeTip"));
        triggerEdgeCombo_->addItem(i18n::tr("Shortcuts.MIDI.Edge.Press"), static_cast<int>(MidiTriggerEdge::Press));
        triggerEdgeCombo_->addItem(i18n::tr("Shortcuts.MIDI.Edge.Release"), static_cast<int>(MidiTriggerEdge::Release));
        connect(triggerEdgeCombo_, &QComboBox::currentIndexChanged, secTrigger, [this]() {
            if (!syncing_) {
                rule_.midi.triggerEdge = static_cast<MidiTriggerEdge>(triggerEdgeCombo_->currentData().toInt());
            }
        });
        trigRow2->addWidget(triggerEdgeCombo_);

        trigRow2->addStretch(1);
        trigLay->addLayout(trigRow2);
        root->addWidget(secTrigger);

        // Seção 2: Função & Alvo
        auto *secAction = new QFrame(this);
        secAction->setObjectName(QStringLiteral("EditorSection"));
        auto *actLay = new QVBoxLayout(secAction);
        actLay->setContentsMargins(12, 10, 12, 10);
        actLay->setSpacing(8);

        auto *actTitle = new QLabel(i18n::tr("Shortcuts.Editor.SectionAction"), secAction);
        actTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        actLay->addWidget(actTitle);

        auto *actRow = new QHBoxLayout();
        actRow->setSpacing(8);

        auto *fnLbl = new QLabel(i18n::tr("Shortcuts.UI.FunctionLabel"), secAction);
        fnLbl->setObjectName(QStringLiteral("MutedLabel"));
        actRow->addWidget(fnLbl);

        actionCombo_ = new QComboBox(secAction);
        actionCombo_->setMinimumWidth(240);
        configureBoundedComboPopup(actionCombo_);
        const bool includeCustom = !HotkeyManager::availableCustomTransitions().isEmpty() ||
            (rule_.actionKind == ShortcutActionKind::CustomTransition);
        populateCategorizedActionCombo(actionCombo_, includeCustom);
        connect(actionCombo_, &QComboBox::currentIndexChanged, secAction, [this]() {
            if (syncing_) {
                return;
            }
            const QVariant data = actionCombo_->currentData();
            if (!data.isValid()) {
                return;
            }
            rule_.actionKind = static_cast<ShortcutActionKind>(data.toInt());
            if (HotkeyManager::actionIsContinuous(rule_.actionKind)) {
                rule_.qtKey = 0;
                rule_.qtModifiers = 0;
                if (keyCaptureBtn_) {
                    keyCaptureBtn_->cancelCapture();
                    keyCaptureBtn_->setCombo(0, 0);
                }
                if (clearKeyBtn_) {
                    clearKeyBtn_->setEnabled(false);
                }
                if (rule_.midi.type == MidiMessageType::Note) {
                    rule_.midi = MidiBinding{};
                    if (midiCaptureBtn_) {
                        midiCaptureBtn_->setBinding(rule_.midi);
                    }
                    if (clearMidiBtn_) {
                        clearMidiBtn_->setEnabled(false);
                    }
                }
            } else {
                for (MidiFeedbackOutput &out : rule_.midiFeedbacks) {
                    if (out.tallyMode != MidiTallyMode::CombinedPvwPgm) {
                        out.tallyMode = HotkeyManager::defaultTallyModeForAction(rule_.actionKind);
                    }
                    if (out.preset != MidiLedPreset::Custom) {
                        HotkeyManager::applyLedPreset(out, out.preset, rule_.actionKind);
                    }
                }
            }
            populateRuleTargetCombo(targetCombo_, inputManager_.data(), rule_);
            populateRuleSlotCombo(slotCombo_, slotLabel_, rule_,
                                  hotkeyManager_ ? hotkeyManager_->videoOutputManager() : nullptr,
                                  hotkeyManager_ ? hotkeyManager_->multistreamManager() : nullptr);
            updateContextualVisibility();
            rebuildLedOutputsUi();
        });
        actRow->addWidget(actionCombo_);

        targetLabel_ = new QLabel(i18n::tr("Shortcuts.UI.TargetLabel"), secAction);
        targetLabel_->setObjectName(QStringLiteral("MutedLabel"));
        actRow->addWidget(targetLabel_);

        targetCombo_ = new QComboBox(secAction);
        targetCombo_->setMinimumWidth(200);
        targetCombo_->setMaximumWidth(280);
        configureBoundedComboPopup(targetCombo_);
        connect(targetCombo_, &QComboBox::currentIndexChanged, secAction, [this]() {
            if (syncing_) {
                return;
            }
            const int idx = targetCombo_->currentIndex();
            if (idx < 0) {
                return;
            }
            const int modeInt = targetCombo_->itemData(idx, Qt::UserRole).toInt();
            rule_.targetMode = static_cast<ShortcutTargetMode>(modeInt);
            if (rule_.targetMode == ShortcutTargetMode::ByPosition) {
                rule_.targetIndex = std::clamp(targetCombo_->itemData(idx, Qt::UserRole + 1).toInt(),
                                               1,
                                               HotkeyManager::kMaxPositionTargets);
            } else if (rule_.targetMode == ShortcutTargetMode::ByName) {
                rule_.targetSceneName = targetCombo_->itemData(idx, Qt::UserRole + 1).toString();
            }
        });
        actRow->addWidget(targetCombo_);

        slotLabel_ = new QLabel(i18n::tr("Shortcuts.UI.SlotLabel"), secAction);
        slotLabel_->setObjectName(QStringLiteral("MutedLabel"));
        actRow->addWidget(slotLabel_);

        slotCombo_ = new QComboBox(secAction);
        slotCombo_->setMinimumWidth(110);
        connect(slotCombo_, &QComboBox::currentIndexChanged, secAction, [this]() {
            if (!syncing_) {
                if (HotkeyManager::actionUsesCustomTransition(rule_.actionKind)) {
                    rule_.transitionName = slotCombo_->currentData().toString();
                } else {
                    rule_.actionSlot = slotCombo_->currentData().toInt();
                }
            }
        });
        actRow->addWidget(slotCombo_);

        durationLabel_ = new QLabel(i18n::tr("Shortcuts.UI.DurationLabel"), secAction);
        durationLabel_->setObjectName(QStringLiteral("MutedLabel"));
        actRow->addWidget(durationLabel_);

        durationSpin_ = new QSpinBox(secAction);
        durationSpin_->setRange(0, 10000);
        durationSpin_->setSingleStep(100);
        durationSpin_->setMinimumWidth(100);
        durationSpin_->setSpecialValueText(i18n::tr("Common.Default"));
        durationSpin_->setSuffix(QStringLiteral(" ms"));
        durationSpin_->setToolTip(i18n::tr("Shortcuts.UI.DurationTip"));
        connect(durationSpin_, &QSpinBox::valueChanged, secAction, [this](int val) {
            if (!syncing_) {
                rule_.paramMs = val;
            }
        });
        actRow->addWidget(durationSpin_);

        actRow->addStretch(1);
        actLay->addLayout(actRow);
        root->addWidget(secAction);

        // Seção 3: Feedback LED MIDI Contextual (ações discretas)
        secLed_ = new QFrame(this);
        secLed_->setObjectName(QStringLiteral("EditorSection"));
        auto *ledLay = new QVBoxLayout(secLed_);
        ledLay->setContentsMargins(12, 10, 12, 10);
        ledLay->setSpacing(8);

        auto *ledHdrRow = new QHBoxLayout();
        ledHdrRow->setSpacing(8);

        auto *ledTitle = new QLabel(i18n::tr("Shortcuts.Editor.SectionLed"), secLed_);
        ledTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        ledHdrRow->addWidget(ledTitle);

        ledHdrRow->addSpacing(10);

        feedbackOnlyCheck_ = new QCheckBox(i18n::tr("Shortcuts.LED.FeedbackOnly"), secLed_);
        feedbackOnlyCheck_->setToolTip(i18n::tr("Shortcuts.LED.FeedbackOnlyTip"));
        connect(feedbackOnlyCheck_, &QCheckBox::toggled, secLed_, [this](bool checked) {
            if (!syncing_) {
                rule_.feedbackOnly = checked;
            }
        });
        ledHdrRow->addWidget(feedbackOnlyCheck_);

        ledHdrRow->addStretch(1);

        addLedBtn_ = new QPushButton(i18n::tr("Shortcuts.LED.AddOutput"), secLed_);
        addLedBtn_->setObjectName(QStringLiteral("LedAddBtn"));
        addLedBtn_->setCursor(Qt::PointingHandCursor);
        addLedBtn_->setFixedHeight(26);
        connect(addLedBtn_, &QPushButton::clicked, secLed_, [this]() {
            if (static_cast<int>(rule_.midiFeedbacks.size()) >= HotkeyManager::kMaxMidiFeedbacksPerRule) {
                return;
            }
            MidiFeedbackOutput extra;
            extra.enabled = true;
            extra.inheritTrigger = false;
            extra.type = (rule_.midi.isValid() && rule_.midi.type != MidiMessageType::PitchBend)
                ? rule_.midi.type
                : MidiMessageType::Note;
            extra.channel = rule_.midi.isValid() ? rule_.midi.channel : 1;
            extra.number = (rule_.midi.isValid() && rule_.midi.type != MidiMessageType::PitchBend)
                ? std::clamp(rule_.midi.number + 1, 0, 127)
                : 0;
            extra.tallyMode = HotkeyManager::defaultTallyModeForAction(rule_.actionKind);
            HotkeyManager::applyLedPreset(extra, MidiLedPreset::MonoBlink, rule_.actionKind);
            rule_.midiFeedbacks.push_back(std::move(extra));
            ledAdvancedExpanded_.resize(rule_.midiFeedbacks.size(), false);
            ledAdvancedExpanded_.back() = true;
            rebuildLedOutputsUi();
        });
        ledHdrRow->addWidget(addLedBtn_);
        ledLay->addLayout(ledHdrRow);

        auto *ledScroll = new QScrollArea(secLed_);
        ledScroll->setWidgetResizable(true);
        ledScroll->setFrameShape(QFrame::NoFrame);
        ledScroll->setMinimumHeight(130);

        ledOutputsContainer_ = new QWidget(ledScroll);
        ledOutputsLayout_ = new QVBoxLayout(ledOutputsContainer_);
        ledOutputsLayout_->setContentsMargins(0, 0, 0, 0);
        ledOutputsLayout_->setSpacing(6);
        ledOutputsLayout_->addStretch(1);
        ledScroll->setWidget(ledOutputsContainer_);

        ledLay->addWidget(ledScroll, 1);
        root->addWidget(secLed_, 1);

        // Seção 3 Alternativa: Comportamento de Eixo Contínuo (Faders & Knobs MIDI CC / Pitch Bend)
        secAxis_ = new QFrame(this);
        secAxis_->setObjectName(QStringLiteral("EditorSection"));
        auto *axisLay = new QVBoxLayout(secAxis_);
        axisLay->setContentsMargins(12, 10, 12, 10);
        axisLay->setSpacing(9);

        auto *axisTitle = new QLabel(i18n::tr("Shortcuts.Editor.SectionAxis"), secAxis_);
        axisTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        axisLay->addWidget(axisTitle);

        auto *axisRow1 = new QHBoxLayout();
        axisRow1->setSpacing(8);

        axisModeLabel_ = new QLabel(i18n::tr("Shortcuts.Axis.ModeLabel"), secAxis_);
        axisModeLabel_->setObjectName(QStringLiteral("MutedLabel"));
        axisRow1->addWidget(axisModeLabel_);

        axisModeCombo_ = new QComboBox(secAxis_);
        axisModeCombo_->setMinimumWidth(220);
        axisModeCombo_->addItem(i18n::tr("Shortcuts.Axis.Mode.Absolute"), static_cast<int>(MidiAxisMode::Absolute));
        axisModeCombo_->addItem(i18n::tr("Shortcuts.Axis.Mode.SoftTakeover"), static_cast<int>(MidiAxisMode::SoftTakeover));
        axisModeCombo_->addItem(i18n::tr("Shortcuts.Axis.Mode.RelativeTwosComp"), static_cast<int>(MidiAxisMode::RelativeTwosComp));
        axisModeCombo_->addItem(i18n::tr("Shortcuts.Axis.Mode.RelativeOffset64"), static_cast<int>(MidiAxisMode::RelativeOffset64));
        connect(axisModeCombo_, &QComboBox::currentIndexChanged, secAxis_, [this]() {
            if (syncing_) {
                return;
            }
            rule_.midiAxis.mode = static_cast<MidiAxisMode>(axisModeCombo_->currentData().toInt());
            updateContextualVisibility();
        });
        axisRow1->addWidget(axisModeCombo_);

        axisInvertCheck_ = new QCheckBox(i18n::tr("Shortcuts.Axis.Invert"), secAxis_);
        connect(axisInvertCheck_, &QCheckBox::toggled, secAxis_, [this](bool checked) {
            if (!syncing_) {
                rule_.midiAxis.invert = checked;
            }
        });
        axisRow1->addWidget(axisInvertCheck_);

        axisBidirTbarCheck_ = new QCheckBox(i18n::tr("Shortcuts.Axis.BidirectionalTbar"), secAxis_);
        axisBidirTbarCheck_->setToolTip(i18n::tr("Shortcuts.Axis.BidirectionalTbarTip"));
        connect(axisBidirTbarCheck_, &QCheckBox::toggled, secAxis_, [this](bool checked) {
            if (!syncing_) {
                rule_.midiAxis.bidirectionalTbar = checked;
            }
        });
        axisRow1->addWidget(axisBidirTbarCheck_);
        axisRow1->addStretch(1);
        axisLay->addLayout(axisRow1);

        axisRangeWidget_ = new QWidget(secAxis_);
        auto *axisRow2 = new QHBoxLayout(axisRangeWidget_);
        axisRow2->setContentsMargins(0, 0, 0, 0);
        axisRow2->setSpacing(8);

        auto *minLbl = new QLabel(i18n::tr("Shortcuts.Axis.MinLabel"), axisRangeWidget_);
        minLbl->setObjectName(QStringLiteral("MutedLabel"));
        axisRow2->addWidget(minLbl);

        axisMinSpin_ = new QSpinBox(axisRangeWidget_);
        axisMinSpin_->setRange(0, 100);
        axisMinSpin_->setSuffix(QStringLiteral(" %"));
        axisMinSpin_->setFixedWidth(74);
        connect(axisMinSpin_, &QSpinBox::valueChanged, axisRangeWidget_, [this](int val) {
            if (syncing_) {
                return;
            }
            rule_.midiAxis.minPercent = val;
            if (rule_.midiAxis.maxPercent < val) {
                rule_.midiAxis.maxPercent = val;
                const QSignalBlocker b(axisMaxSpin_);
                axisMaxSpin_->setValue(val);
            }
        });
        axisRow2->addWidget(axisMinSpin_);

        auto *maxLbl = new QLabel(i18n::tr("Shortcuts.Axis.MaxLabel"), axisRangeWidget_);
        maxLbl->setObjectName(QStringLiteral("MutedLabel"));
        axisRow2->addWidget(maxLbl);

        axisMaxSpin_ = new QSpinBox(axisRangeWidget_);
        axisMaxSpin_->setRange(0, 100);
        axisMaxSpin_->setSuffix(QStringLiteral(" %"));
        axisMaxSpin_->setFixedWidth(74);
        connect(axisMaxSpin_, &QSpinBox::valueChanged, axisRangeWidget_, [this](int val) {
            if (syncing_) {
                return;
            }
            rule_.midiAxis.maxPercent = val;
            if (rule_.midiAxis.minPercent > val) {
                rule_.midiAxis.minPercent = val;
                const QSignalBlocker b(axisMinSpin_);
                axisMinSpin_->setValue(val);
            }
        });
        axisRow2->addWidget(axisMaxSpin_);

        axisSensLabel_ = new QLabel(i18n::tr("Shortcuts.Axis.SensitivityLabel"), axisRangeWidget_);
        axisSensLabel_->setObjectName(QStringLiteral("MutedLabel"));
        axisRow2->addWidget(axisSensLabel_);

        axisSensSpin_ = new QSpinBox(axisRangeWidget_);
        axisSensSpin_->setRange(10, 400);
        axisSensSpin_->setSingleStep(10);
        axisSensSpin_->setSuffix(QStringLiteral(" %"));
        axisSensSpin_->setFixedWidth(82);
        connect(axisSensSpin_, &QSpinBox::valueChanged, axisRangeWidget_, [this](int val) {
            if (!syncing_) {
                rule_.midiAxis.sensitivity = val;
            }
        });
        axisRow2->addWidget(axisSensSpin_);
        axisRow2->addStretch(1);
        axisLay->addWidget(axisRangeWidget_);

        auto *axisRow3 = new QHBoxLayout();
        axisRow3->setSpacing(8);

        axisMotorCheck_ = new QCheckBox(i18n::tr("Shortcuts.Axis.MotorFeedback"), secAxis_);
        axisMotorCheck_->setToolTip(i18n::tr("Shortcuts.Axis.MotorFeedbackTip"));
        connect(axisMotorCheck_, &QCheckBox::toggled, secAxis_, [this](bool checked) {
            if (!syncing_) {
                rule_.midiAxis.motorFeedback = checked;
            }
            if (axisOutPortCombo_) {
                axisOutPortCombo_->setEnabled(checked);
            }
        });
        axisRow3->addWidget(axisMotorCheck_);

        auto *axisOutLbl = new QLabel(i18n::tr("Shortcuts.LED.OutputPortLabel"), secAxis_);
        axisOutLbl->setObjectName(QStringLiteral("MutedLabel"));
        axisRow3->addWidget(axisOutLbl);

        axisOutPortCombo_ = new QComboBox(secAxis_);
        axisOutPortCombo_->setMinimumWidth(190);
        axisOutPortCombo_->setMaximumWidth(270);
        connect(axisOutPortCombo_, &QComboBox::currentIndexChanged, secAxis_, [this]() {
            if (!syncing_) {
                rule_.midiAxis.feedbackPortId = axisOutPortCombo_->currentData().toString();
            }
        });
        axisRow3->addWidget(axisOutPortCombo_);
        axisRow3->addStretch(1);
        axisLay->addLayout(axisRow3);

        axisLay->addStretch(1);
        secAxis_->setVisible(false);
        root->addWidget(secAxis_, 1);

        // Banner informativo quando MIDI está bloqueado no modo Gratuito
        secMidiProBanner_ = new QFrame(this);
        secMidiProBanner_->setObjectName(QStringLiteral("EditorSection"));
        auto *midiBannerLay = new QHBoxLayout(secMidiProBanner_);
        midiBannerLay->setContentsMargins(12, 10, 12, 10);
        midiBannerLay->setSpacing(10);
        auto *midiBannerLbl = new QLabel(i18n::tr("License.ProLock.Midi"), secMidiProBanner_);
        midiBannerLbl->setObjectName(QStringLiteral("MutedLabel"));
        midiBannerLbl->setWordWrap(true);
        midiBannerLay->addWidget(midiBannerLbl, 1);
        auto *midiActivateBtn = new QPushButton(i18n::tr("License.ActivateBtn"), secMidiProBanner_);
        midiActivateBtn->setCursor(Qt::PointingHandCursor);
        midiActivateBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        connect(midiActivateBtn, &QPushButton::clicked, secMidiProBanner_, [this]() {
            LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Midi"));
            updateContextualVisibility();
            rebuildLedOutputsUi();
        });
        midiBannerLay->addWidget(midiActivateBtn);
        secMidiProBanner_->setVisible(false);
        root->addWidget(secMidiProBanner_);

        // Rodapé Cancelar / Confirmar
        auto *footer = new QHBoxLayout();
        footer->addStretch(1);

        auto *cancelBtn = new QPushButton(i18n::tr("Common.Cancel"), this);
        cancelBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        cancelBtn->setMinimumWidth(100);
        cancelBtn->setCursor(Qt::PointingHandCursor);
        connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
        footer->addWidget(cancelBtn);

        confirmBtn_ = new QPushButton(
            i18n::tr(isNewRule_ ? "Shortcuts.Editor.AddConfirm" : "Shortcuts.Editor.SaveConfirm"),
            this);
        confirmBtn_->setObjectName(QStringLiteral("AddRuleBtn"));
        confirmBtn_->setDefault(true);
        confirmBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        confirmBtn_->setMinimumWidth(145);
        confirmBtn_->setCursor(Qt::PointingHandCursor);
        connect(confirmBtn_, &QPushButton::clicked, this, &QDialog::accept);
        footer->addWidget(confirmBtn_);

        root->addLayout(footer);
    }

    void applyStyle()
    {
        if (applyingTheme_) {
            return;
        }
        const ThemeStyle::ScopedGuard guard(applyingTheme_);
        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
        const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
        const ThemeStyle::BadgeColors danger = ThemeStyle::badge(t, ThemeStyle::Tone::Danger);

        QString qss = ThemeStyle::dialogBaseQss(t);
        qss += QStringLiteral(
            "QFrame#EditorSection { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
            "QLabel#EditorSectionTitle { color: %3; font-size: 12px; font-weight: 700; }"
            "QLabel#WarningBanner { background-color: %4; color: %5; border: 1px solid %6; border-radius: 5px; padding: 6px 10px; font-size: 11px; font-weight: bold; }"
            "QFrame#LedOutputBox { background-color: %7; border: 1px solid %8; border-radius: 5px; }"
            "QPushButton#AddRuleBtn { background-color: %9; border-color: %10; color: %11; font-weight: bold; padding: 5px 14px; }"
            "QPushButton#AddRuleBtn:hover { background-color: %12; }"
        ).arg(t.bgSurface, t.borderDefault, t.textPrimary,
              danger.bg, danger.fg, danger.border,
              t.bgSurfaceRaised, t.borderSubtle,
              t.accent, t.accentBorder, t.accentText, t.accentHover);

        qss += QStringLiteral(
            "QPushButton#KeyCaptureButton, QPushButton#MidiCaptureButton {"
            "  background-color: %1; border: 1px solid %2; color: %3;"
            "  font-family: monospace; font-weight: bold; font-size: 11px; padding: 2px 10px;"
            "}"
            "QPushButton#KeyCaptureButton[capturing=\"true\"], QPushButton#MidiCaptureButton[capturing=\"true\"] {"
            "  background-color: %4; border: 2px solid %5; color: %6;"
            "}"
            "QPushButton#KeyCaptureButton[emptyKey=\"true\"], QPushButton#MidiCaptureButton[emptyMidi=\"true\"] {"
            "  color: %7; border-style: dashed;"
            "}"
            "QPushButton#ClearKeyBtn { background-color: %8; border-color: %2; color: %7; padding: 2px; }"
            "QPushButton#ClearKeyBtn:hover:enabled { color: %9; border-color: %10; }"
            "QPushButton#LedAddBtn, QPushButton#LedTestBtn, QPushButton#LedAdvBtn { font-size: 11px; padding: 2px 8px; }"
            "QPushButton#LedAdvBtn:checked { background-color: %11; border-color: %12; color: %13; }"
        ).arg(t.bgInput, t.borderDefault, t.textPrimary, warn.bg, warn.border, warn.fg,
              t.textMuted, t.bgButton, danger.fg)
         .arg(danger.border, info.bg, info.border, info.fg);

        setStyleSheet(qss);
        applyActionModelHeaderTheme(actionCombo_, t);
    }

    void loadRuleToUi()
    {
        syncing_ = true;
        enabledCheck_->setChecked(rule_.enabled);
        const int sIdx = scopeCombo_->findData(static_cast<int>(rule_.scope));
        if (sIdx >= 0) {
            scopeCombo_->setCurrentIndex(sIdx);
        }
        keyCaptureBtn_->setCombo(rule_.qtKey, rule_.qtModifiers);
        clearKeyBtn_->setEnabled(rule_.qtKey != 0);
        midiCaptureBtn_->setBinding(rule_.midi);
        clearMidiBtn_->setEnabled(rule_.midi.isValid());
        const int eIdx = triggerEdgeCombo_->findData(static_cast<int>(rule_.midi.triggerEdge));
        if (eIdx >= 0) {
            triggerEdgeCombo_->setCurrentIndex(eIdx);
        }

        const int aIdx = actionCombo_->findData(static_cast<int>(rule_.actionKind));
        if (aIdx >= 0) {
            actionCombo_->setCurrentIndex(aIdx);
        }
        populateRuleTargetCombo(targetCombo_, inputManager_.data(), rule_);
        populateRuleSlotCombo(slotCombo_, slotLabel_, rule_,
                              hotkeyManager_ ? hotkeyManager_->videoOutputManager() : nullptr,
                              hotkeyManager_ ? hotkeyManager_->multistreamManager() : nullptr);
        durationSpin_->setValue(std::clamp(rule_.paramMs, 0, 10000));
        feedbackOnlyCheck_->setChecked(rule_.feedbackOnly);

        if (axisModeCombo_) {
            const int mIdx = axisModeCombo_->findData(static_cast<int>(rule_.midiAxis.mode));
            if (mIdx >= 0) {
                axisModeCombo_->setCurrentIndex(mIdx);
            }
        }
        if (axisInvertCheck_) {
            axisInvertCheck_->setChecked(rule_.midiAxis.invert);
        }
        if (axisBidirTbarCheck_) {
            axisBidirTbarCheck_->setChecked(rule_.midiAxis.bidirectionalTbar);
        }
        if (axisMinSpin_) {
            axisMinSpin_->setValue(std::clamp(rule_.midiAxis.minPercent, 0, 100));
        }
        if (axisMaxSpin_) {
            axisMaxSpin_->setValue(std::clamp(rule_.midiAxis.maxPercent, 0, 100));
        }
        if (axisSensSpin_) {
            axisSensSpin_->setValue(std::clamp(rule_.midiAxis.sensitivity, 10, 400));
        }
        if (axisMotorCheck_) {
            axisMotorCheck_->setChecked(rule_.midiAxis.motorFeedback);
        }
        populateAxisOutputPortsCombo();

        updateContextualVisibility();
        syncing_ = false;

        rebuildLedOutputsUi();
    }

    void populateAxisOutputPortsCombo()
    {
        if (!axisOutPortCombo_) {
            return;
        }
        const QSignalBlocker b(axisOutPortCombo_);
        axisOutPortCombo_->clear();
        axisOutPortCombo_->addItem(i18n::tr("Shortcuts.MIDI.DefaultOutputAuto"), QString());
        MidiController *midiCtrl = hotkeyManager_ ? hotkeyManager_->midiController() : nullptr;
        if (midiCtrl) {
            for (const MidiPortInfo &p : midiCtrl->outputPorts()) {
                axisOutPortCombo_->addItem(p.displayName, p.id);
            }
        }
        if (!rule_.midiAxis.feedbackPortId.isEmpty() &&
            axisOutPortCombo_->findData(rule_.midiAxis.feedbackPortId) < 0) {
            axisOutPortCombo_->addItem(
                QStringLiteral("%1 (%2)").arg(rule_.midiAxis.feedbackPortId, i18n::tr("Common.Offline")),
                rule_.midiAxis.feedbackPortId);
        }
        const int idx = axisOutPortCombo_->findData(rule_.midiAxis.feedbackPortId);
        if (idx >= 0) {
            axisOutPortCombo_->setCurrentIndex(idx);
        }
        axisOutPortCombo_->setEnabled(axisMotorCheck_ && axisMotorCheck_->isChecked());
    }

    bool isMidiAllowed() const
    {
        MidiController *m = hotkeyManager_ ? hotkeyManager_->midiController() : nullptr;
        return m && m->isMidiAllowedByLicense();
    }

    void updateContextualVisibility()
    {
        const bool isCont = HotkeyManager::actionIsContinuous(rule_.actionKind);
        const bool isTbar = (rule_.actionKind == ShortcutActionKind::TbarControl);
        const bool midiOk = isMidiAllowed();

        if (keyLbl_) {
            keyLbl_->setVisible(!isCont);
        }
        if (keyCaptureBtn_) {
            keyCaptureBtn_->setVisible(!isCont);
        }
        if (clearKeyBtn_) {
            clearKeyBtn_->setVisible(!isCont);
        }
        if (edgeLbl_) {
            edgeLbl_->setVisible(!isCont);
        }
        if (triggerEdgeCombo_) {
            triggerEdgeCombo_->setVisible(!isCont);
            triggerEdgeCombo_->setEnabled(midiOk);
            triggerEdgeCombo_->setToolTip(midiOk ? QString() : i18n::tr("License.ProLock.Midi"));
        }
        if (clearMidiBtn_) {
            clearMidiBtn_->setEnabled(midiOk && rule_.midi.isValid());
            clearMidiBtn_->setToolTip(midiOk ? i18n::tr("Shortcuts.MIDI.ClearTip")
                                             : i18n::tr("License.ProLock.Midi"));
        }
        if (midiCaptureBtn_) {
            midiCaptureBtn_->setContinuousMode(isCont);
        }

        if (secLed_) {
            secLed_->setVisible(midiOk && !isCont);
        }
        if (secAxis_) {
            secAxis_->setVisible(midiOk && isCont);
        }
        if (secMidiProBanner_) {
            secMidiProBanner_->setVisible(!midiOk);
        }
        if (isCont) {
            if (axisModeLabel_) {
                axisModeLabel_->setVisible(!isTbar);
            }
            if (axisModeCombo_) {
                axisModeCombo_->setVisible(!isTbar);
            }
            if (axisBidirTbarCheck_) {
                axisBidirTbarCheck_->setVisible(isTbar);
            }
            if (axisRangeWidget_) {
                axisRangeWidget_->setVisible(!isTbar);
            }
            const bool isRel = (rule_.midiAxis.mode == MidiAxisMode::RelativeTwosComp ||
                                rule_.midiAxis.mode == MidiAxisMode::RelativeOffset64);
            if (axisSensLabel_) {
                axisSensLabel_->setVisible(!isTbar && isRel);
            }
            if (axisSensSpin_) {
                axisSensSpin_->setVisible(!isTbar && isRel);
            }
            if (axisOutPortCombo_) {
                axisOutPortCombo_->setEnabled(axisMotorCheck_ && axisMotorCheck_->isChecked());
            }
        }

        const bool showTarget = HotkeyManager::actionUsesTargetInput(rule_.actionKind);
        targetLabel_->setVisible(showTarget);
        targetCombo_->setVisible(showTarget);

        const bool showSlot = HotkeyManager::actionUsesDskSlot(rule_.actionKind) ||
                              HotkeyManager::actionUsesBusSlot(rule_.actionKind) ||
                              HotkeyManager::actionUsesVideoOutputSlot(rule_.actionKind) ||
                              HotkeyManager::actionUsesMultistreamSlot(rule_.actionKind) ||
                              HotkeyManager::actionUsesCustomTransition(rule_.actionKind);
        slotLabel_->setVisible(showSlot);
        slotCombo_->setVisible(showSlot);

        const bool showDur = HotkeyManager::actionUsesDurationMs(rule_.actionKind);
        durationLabel_->setVisible(showDur);
        durationSpin_->setVisible(showDur);
    }

    void onMidiInputReceived(const MidiMessage &msg)
    {
        if (!midiCaptureBtn_ || !midiCaptureBtn_->isCapturing()) {
            return;
        }

        const bool isCont = HotkeyManager::actionIsContinuous(rule_.actionKind);
        if (isCont) {
            if (!msg.isContinuous()) {
                return;
            }
            midiCaptureBtn_->cancelCapture();
            rule_.midi.enabled = true;
            rule_.midi.portId = msg.portId;
            rule_.midi.type = msg.type;
            rule_.midi.triggerEdge = MidiTriggerEdge::Press;
            rule_.midi.channel = std::clamp(msg.channel, 1, 16);
            rule_.midi.number = (msg.type == MidiMessageType::PitchBend) ? 0 : std::clamp(msg.number, 0, 127);
            if (msg.type == MidiMessageType::PitchBend &&
                (rule_.midiAxis.mode == MidiAxisMode::RelativeTwosComp ||
                 rule_.midiAxis.mode == MidiAxisMode::RelativeOffset64)) {
                rule_.midiAxis.mode = MidiAxisMode::Absolute;
                if (axisModeCombo_) {
                    const QSignalBlocker b(axisModeCombo_);
                    const int idx = axisModeCombo_->findData(static_cast<int>(MidiAxisMode::Absolute));
                    if (idx >= 0) {
                        axisModeCombo_->setCurrentIndex(idx);
                    }
                }
                updateContextualVisibility();
            }
            midiCaptureBtn_->setBinding(rule_.midi);
            clearMidiBtn_->setEnabled(true);
            return;
        }

        if (!msg.pressed && !msg.released) {
            return;
        }

        midiCaptureBtn_->cancelCapture();
        rule_.midi.enabled = true;
        rule_.midi.portId = msg.portId;
        rule_.midi.type = msg.type;
        rule_.midi.channel = std::clamp(msg.channel, 1, 16);
        rule_.midi.number = std::clamp(msg.number, 0, 127);
        if (!msg.pressed && msg.released) {
            rule_.midi.triggerEdge = MidiTriggerEdge::Release;
            if (triggerEdgeCombo_) {
                const QSignalBlocker b(triggerEdgeCombo_);
                const int idx = triggerEdgeCombo_->findData(static_cast<int>(MidiTriggerEdge::Release));
                if (idx >= 0) {
                    triggerEdgeCombo_->setCurrentIndex(idx);
                }
            }
        }

        midiCaptureBtn_->setBinding(rule_.midi);
        clearMidiBtn_->setEnabled(true);

        for (MidiFeedbackOutput &out : rule_.midiFeedbacks) {
            if (out.inheritTrigger) {
                out.type = rule_.midi.type;
                out.channel = rule_.midi.channel;
                out.number = rule_.midi.number;
            }
        }
        rebuildLedOutputsUi();
    }

    void rebuildLedOutputsUi()
    {
        if (!ledOutputsLayout_ || !ledOutputsContainer_) {
            return;
        }

        while (QLayoutItem *item = ledOutputsLayout_->takeAt(0)) {
            if (QWidget *w = item->widget()) {
                w->hide();
                w->deleteLater();
            }
            delete item;
        }

        const bool wasSyncing = syncing_;
        syncing_ = true;

        ledAdvancedExpanded_.resize(rule_.midiFeedbacks.size(), false);
        ledTestSteps_.resize(rule_.midiFeedbacks.size(), 0);
        if (addLedBtn_) {
            addLedBtn_->setEnabled(static_cast<int>(rule_.midiFeedbacks.size()) < HotkeyManager::kMaxMidiFeedbacksPerRule);
        }

        const MidiFeedbackProfile profile = HotkeyManager::feedbackProfileForAction(rule_.actionKind);
        MidiController *midiCtrl = hotkeyManager_ ? hotkeyManager_->midiController() : nullptr;
        const std::vector<MidiPortInfo> outPorts = midiCtrl ? midiCtrl->outputPorts() : std::vector<MidiPortInfo>{};

        for (size_t idx = 0; idx < rule_.midiFeedbacks.size(); ++idx) {
            const MidiFeedbackOutput &fb = rule_.midiFeedbacks[idx];

            auto *box = new QFrame(ledOutputsContainer_);
            box->setObjectName(QStringLiteral("LedOutputBox"));
            auto *boxLayout = new QVBoxLayout(box);
            boxLayout->setContentsMargins(8, 6, 8, 6);
            boxLayout->setSpacing(5);

            // Linha A: Ativar | Modo Tally | Paleta | Testar LED | Avançado | Remover
            auto *lineA = new QHBoxLayout();
            lineA->setContentsMargins(0, 0, 0, 0);
            lineA->setSpacing(6);

            auto *enableFbCheck = new QCheckBox(i18n::tr("Shortcuts.LED.EnableFeedback"), box);
            enableFbCheck->setChecked(fb.enabled);
            connect(enableFbCheck, &QCheckBox::toggled, box, [this, idx](bool checked) {
                if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                    rule_.midiFeedbacks[idx].enabled = checked;
                }
            });
            lineA->addWidget(enableFbCheck);

            if (profile == MidiFeedbackProfile::InputTally) {
                auto *tallyLbl = new QLabel(i18n::tr("Shortcuts.LED.TallyModeLabel"), box);
                tallyLbl->setObjectName(QStringLiteral("MutedLabel"));
                lineA->addWidget(tallyLbl);

                auto *tallyCombo = new QComboBox(box);
                tallyCombo->addItem(i18n::tr("Shortcuts.LED.Tally.PvwOnly"), static_cast<int>(MidiTallyMode::PvwOnly));
                tallyCombo->addItem(i18n::tr("Shortcuts.LED.Tally.PgmOnly"), static_cast<int>(MidiTallyMode::PgmOnly));
                tallyCombo->addItem(i18n::tr("Shortcuts.LED.Tally.Combined"), static_cast<int>(MidiTallyMode::CombinedPvwPgm));
                const int tIdx = tallyCombo->findData(static_cast<int>(fb.tallyMode));
                if (tIdx >= 0) {
                    tallyCombo->setCurrentIndex(tIdx);
                }
                connect(tallyCombo, &QComboBox::currentIndexChanged, box, [this, idx, tallyCombo]() {
                    if (syncing_ || idx >= rule_.midiFeedbacks.size()) {
                        return;
                    }
                    MidiFeedbackOutput &cur = rule_.midiFeedbacks[idx];
                    cur.tallyMode = static_cast<MidiTallyMode>(tallyCombo->currentData().toInt());
                    if (cur.preset != MidiLedPreset::Custom) {
                        HotkeyManager::applyLedPreset(cur, cur.preset, rule_.actionKind);
                    }
                    QTimer::singleShot(0, this, [this]() { rebuildLedOutputsUi(); });
                });
                lineA->addWidget(tallyCombo);
            }

            auto *presetLbl = new QLabel(i18n::tr("Shortcuts.LED.PresetLabel"), box);
            presetLbl->setObjectName(QStringLiteral("MutedLabel"));
            lineA->addWidget(presetLbl);

            auto *presetCombo = new QComboBox(box);
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.MonoBlink"), static_cast<int>(MidiLedPreset::MonoBlink));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.GenericOnOff"), static_cast<int>(MidiLedPreset::GenericOnOff));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.BehringerXTouchMini"), static_cast<int>(MidiLedPreset::BehringerXTouchMini));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.AkaiApcMini"), static_cast<int>(MidiLedPreset::AkaiApcMini));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.AkaiApcMiniMk2"), static_cast<int>(MidiLedPreset::AkaiApcMiniMk2));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.Launchpad"), static_cast<int>(MidiLedPreset::Launchpad));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.LaunchpadClassic"), static_cast<int>(MidiLedPreset::LaunchpadClassic));
            presetCombo->addItem(i18n::tr("Shortcuts.LED.Preset.Custom"), static_cast<int>(MidiLedPreset::Custom));
            const int pIdx = presetCombo->findData(static_cast<int>(fb.preset));
            if (pIdx >= 0) {
                presetCombo->setCurrentIndex(pIdx);
            }
            lineA->addWidget(presetCombo, 1);

            const bool showCombinedTally =
                (profile == MidiFeedbackProfile::InputTally && fb.tallyMode == MidiTallyMode::CombinedPvwPgm);

            auto *testLedBtn = new QPushButton(i18n::tr("Shortcuts.LED.TestBtn"), box);
            testLedBtn->setObjectName(QStringLiteral("LedTestBtn"));
            testLedBtn->setCursor(Qt::PointingHandCursor);
            testLedBtn->setFixedHeight(24);
            testLedBtn->setToolTip(i18n::tr("Shortcuts.LED.TestTip"));
            connect(testLedBtn, &QPushButton::clicked, box, [this, idx, showCombinedTally]() {
                if (idx >= rule_.midiFeedbacks.size() || !hotkeyManager_) {
                    return;
                }
                int &step = ledTestSteps_[idx];
                step = showCombinedTally ? ((step + 1) % 3) : ((step == 0) ? 1 : 0);
                hotkeyManager_->testLedFeedbackPreview(rule_, static_cast<int>(idx), step);
            });
            lineA->addWidget(testLedBtn);

            auto *advBtn = new QPushButton(i18n::tr("Shortcuts.LED.AdvancedBtn"), box);
            advBtn->setObjectName(QStringLiteral("LedAdvBtn"));
            advBtn->setCheckable(true);
            advBtn->setChecked(ledAdvancedExpanded_[idx]);
            advBtn->setCursor(Qt::PointingHandCursor);
            advBtn->setFixedHeight(24);
            lineA->addWidget(advBtn);

            if (rule_.midiFeedbacks.size() > 1) {
                auto *removeFbBtn = new QPushButton(QStringLiteral("X"), box);
                removeFbBtn->setObjectName(QStringLiteral("ClearKeyBtn"));
                removeFbBtn->setFixedSize(22, 24);
                removeFbBtn->setCursor(Qt::PointingHandCursor);
                removeFbBtn->setToolTip(i18n::tr("Shortcuts.LED.RemoveOutputTip"));
                connect(removeFbBtn, &QPushButton::clicked, box, [this, idx]() {
                    if (syncing_ || idx >= rule_.midiFeedbacks.size()) {
                        return;
                    }
                    rule_.midiFeedbacks.erase(rule_.midiFeedbacks.begin() + static_cast<ptrdiff_t>(idx));
                    if (idx < ledAdvancedExpanded_.size()) {
                        ledAdvancedExpanded_.erase(ledAdvancedExpanded_.begin() + static_cast<ptrdiff_t>(idx));
                    }
                    rebuildLedOutputsUi();
                });
                lineA->addWidget(removeFbBtn);
            }

            boxLayout->addLayout(lineA);

            // Linha de Velocities (3 dígitos visíveis) + Legenda compacta da paleta
            auto *lineVel = new QHBoxLayout();
            lineVel->setContentsMargins(0, 0, 0, 0);
            lineVel->setSpacing(6);

            auto makeVelSpin = [box](int initialVal) -> QSpinBox * {
                auto *sp = new QSpinBox(box);
                sp->setRange(0, 127);
                sp->setValue(std::clamp(initialVal, 0, 127));
                sp->setFixedWidth(70);
                sp->setToolTip(i18n::tr("Shortcuts.LED.VelocityTip"));
                return sp;
            };

            const QString offText = HotkeyManager::feedbackOffLabel(rule_.actionKind, fb.tallyMode);
            lineVel->addWidget(new QLabel(QStringLiteral("%1:").arg(offText), box));
            QSpinBox *velOffSpin = makeVelSpin(fb.velocityOff);
            lineVel->addWidget(velOffSpin);

            QSpinBox *velPvwSpin = nullptr;
            QSpinBox *velPgmSpin = nullptr;
            QSpinBox *velActSpin = nullptr;

            if (showCombinedTally) {
                lineVel->addWidget(new QLabel(QStringLiteral("%1:").arg(HotkeyManager::feedbackPvwLabel()), box));
                velPvwSpin = makeVelSpin(fb.velocityPvw);
                lineVel->addWidget(velPvwSpin);

                lineVel->addWidget(new QLabel(QStringLiteral("%1:").arg(HotkeyManager::feedbackPgmLabel()), box));
                velPgmSpin = makeVelSpin(fb.velocityPgm);
                lineVel->addWidget(velPgmSpin);
            } else {
                const QString activeText = HotkeyManager::feedbackActiveLabel(rule_.actionKind, fb.tallyMode);
                lineVel->addWidget(new QLabel(QStringLiteral("%1:").arg(activeText), box));
                int initActVal = fb.velocityActive;
                if (profile == MidiFeedbackProfile::InputTally) {
                    initActVal = (fb.tallyMode == MidiTallyMode::PvwOnly) ? fb.velocityPvw : fb.velocityPgm;
                }
                velActSpin = makeVelSpin(initActVal);
                lineVel->addWidget(velActSpin);
            }

            auto *legendLbl = new QLabel(HotkeyManager::ledPresetLegend(fb.preset), box);
            legendLbl->setObjectName(QStringLiteral("MutedLabel"));
            legendLbl->setWordWrap(true);
            lineVel->addWidget(legendLbl, 1);

            boxLayout->addLayout(lineVel);

            connect(presetCombo, &QComboBox::currentIndexChanged, box,
                    [this, idx, presetCombo, velOffSpin, velPvwSpin, velPgmSpin, velActSpin, legendLbl, profile]() {
                        if (syncing_ || idx >= rule_.midiFeedbacks.size()) {
                            return;
                        }
                        MidiFeedbackOutput &cur = rule_.midiFeedbacks[idx];
                        const auto chosen = static_cast<MidiLedPreset>(presetCombo->currentData().toInt());
                        HotkeyManager::applyLedPreset(cur, chosen, rule_.actionKind);
                        legendLbl->setText(HotkeyManager::ledPresetLegend(chosen));
                        if (chosen != MidiLedPreset::Custom) {
                            const QSignalBlocker bOff(velOffSpin);
                            velOffSpin->setValue(cur.velocityOff);
                            if (velPvwSpin) {
                                const QSignalBlocker bPvw(velPvwSpin);
                                velPvwSpin->setValue(cur.velocityPvw);
                            }
                            if (velPgmSpin) {
                                const QSignalBlocker bPgm(velPgmSpin);
                                velPgmSpin->setValue(cur.velocityPgm);
                            }
                            if (velActSpin) {
                                const QSignalBlocker bAct(velActSpin);
                                const int v = (profile == MidiFeedbackProfile::InputTally)
                                    ? ((cur.tallyMode == MidiTallyMode::PvwOnly) ? cur.velocityPvw : cur.velocityPgm)
                                    : cur.velocityActive;
                                velActSpin->setValue(v);
                            }
                        }
                    });

            auto switchPresetToCustom = [presetCombo, legendLbl](MidiFeedbackOutput &cur) {
                cur.preset = MidiLedPreset::Custom;
                const QSignalBlocker bPreset(presetCombo);
                const int customIdx = presetCombo->findData(static_cast<int>(MidiLedPreset::Custom));
                if (customIdx >= 0) {
                    presetCombo->setCurrentIndex(customIdx);
                }
                legendLbl->setText(HotkeyManager::ledPresetLegend(MidiLedPreset::Custom));
            };

            connect(velOffSpin, &QSpinBox::valueChanged, box, [this, idx, switchPresetToCustom](int val) {
                if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                    rule_.midiFeedbacks[idx].velocityOff = val;
                    switchPresetToCustom(rule_.midiFeedbacks[idx]);
                }
            });
            if (velPvwSpin) {
                connect(velPvwSpin, &QSpinBox::valueChanged, box, [this, idx, switchPresetToCustom](int val) {
                    if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                        rule_.midiFeedbacks[idx].velocityPvw = val;
                        switchPresetToCustom(rule_.midiFeedbacks[idx]);
                    }
                });
            }
            if (velPgmSpin) {
                connect(velPgmSpin, &QSpinBox::valueChanged, box, [this, idx, switchPresetToCustom](int val) {
                    if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                        rule_.midiFeedbacks[idx].velocityPgm = val;
                        switchPresetToCustom(rule_.midiFeedbacks[idx]);
                    }
                });
            }
            if (velActSpin) {
                connect(velActSpin, &QSpinBox::valueChanged, box, [this, idx, profile, switchPresetToCustom](int val) {
                    if (syncing_ || idx >= rule_.midiFeedbacks.size()) {
                        return;
                    }
                    MidiFeedbackOutput &cur = rule_.midiFeedbacks[idx];
                    if (profile == MidiFeedbackProfile::InputTally) {
                        if (cur.tallyMode == MidiTallyMode::PvwOnly) {
                            cur.velocityPvw = val;
                        } else {
                            cur.velocityPgm = val;
                        }
                    } else {
                        cur.velocityActive = val;
                    }
                    switchPresetToCustom(cur);
                });
            }

            // Linha B (Avançado)
            auto *advWidget = new QWidget(box);
            advWidget->setVisible(ledAdvancedExpanded_[idx]);
            auto *lineB = new QHBoxLayout(advWidget);
            lineB->setContentsMargins(0, 2, 0, 0);
            lineB->setSpacing(6);

            auto *inheritCheck = new QCheckBox(i18n::tr("Shortcuts.LED.InheritTrigger"), advWidget);
            inheritCheck->setChecked(fb.inheritTrigger);
            lineB->addWidget(inheritCheck);

            auto *portLbl = new QLabel(i18n::tr("Shortcuts.LED.OutputPortLabel"), advWidget);
            portLbl->setObjectName(QStringLiteral("MutedLabel"));
            lineB->addWidget(portLbl);

            auto *outPortCombo = new QComboBox(advWidget);
            outPortCombo->setMinimumWidth(160);
            outPortCombo->setMaximumWidth(230);
            outPortCombo->addItem(i18n::tr("Shortcuts.MIDI.DefaultOutputAuto"), QString());
            for (const MidiPortInfo &p : outPorts) {
                outPortCombo->addItem(p.displayName, p.id);
            }
            if (!fb.outputPortId.isEmpty() && outPortCombo->findData(fb.outputPortId) < 0) {
                outPortCombo->addItem(QStringLiteral("%1 (%2)").arg(fb.outputPortId, i18n::tr("Common.Offline")),
                                      fb.outputPortId);
            }
            const int portIdx = outPortCombo->findData(fb.outputPortId);
            if (portIdx >= 0) {
                outPortCombo->setCurrentIndex(portIdx);
            }
            connect(outPortCombo, &QComboBox::currentIndexChanged, advWidget, [this, idx, outPortCombo]() {
                if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                    rule_.midiFeedbacks[idx].outputPortId = outPortCombo->currentData().toString();
                }
            });
            lineB->addWidget(outPortCombo);

            auto *typeLbl = new QLabel(i18n::tr("Shortcuts.LED.TypeLabel"), advWidget);
            typeLbl->setObjectName(QStringLiteral("MutedLabel"));
            lineB->addWidget(typeLbl);

            auto *typeCombo = new QComboBox(advWidget);
            typeCombo->addItem(i18n::tr("Shortcuts.MIDI.TypeNote"), static_cast<int>(MidiMessageType::Note));
            typeCombo->addItem(i18n::tr("Shortcuts.MIDI.TypeCC"), static_cast<int>(MidiMessageType::ControlChange));
            lineB->addWidget(typeCombo);

            auto *chLbl = new QLabel(i18n::tr("Shortcuts.LED.ChannelLabel"), advWidget);
            chLbl->setObjectName(QStringLiteral("MutedLabel"));
            lineB->addWidget(chLbl);

            auto *chSpin = new QSpinBox(advWidget);
            chSpin->setRange(1, 16);
            chSpin->setFixedWidth(60);
            lineB->addWidget(chSpin);

            auto *numLbl = new QLabel(i18n::tr("Shortcuts.LED.NumberLabel"), advWidget);
            numLbl->setObjectName(QStringLiteral("MutedLabel"));
            lineB->addWidget(numLbl);

            auto *numSpin = new QSpinBox(advWidget);
            numSpin->setRange(0, 127);
            numSpin->setFixedWidth(70);
            lineB->addWidget(numSpin);

            lineB->addStretch(1);

            auto syncAddrFields = [this, idx, typeCombo, chSpin, numSpin](bool inherit) {
                const MidiFeedbackOutput &cur = rule_.midiFeedbacks[idx];
                const bool useTrigger = inherit && rule_.midi.isValid();
                const MidiMessageType showType = useTrigger ? rule_.midi.type : cur.type;
                const int showCh = useTrigger ? rule_.midi.channel : cur.channel;
                const int showNum = useTrigger ? rule_.midi.number : cur.number;
                {
                    const QSignalBlocker bType(typeCombo);
                    const int ti = typeCombo->findData(static_cast<int>(showType));
                    if (ti >= 0) {
                        typeCombo->setCurrentIndex(ti);
                    }
                }
                {
                    const QSignalBlocker bCh(chSpin);
                    chSpin->setValue(std::clamp(showCh, 1, 16));
                }
                {
                    const QSignalBlocker bNum(numSpin);
                    numSpin->setValue(std::clamp(showNum, 0, 127));
                }
                typeCombo->setEnabled(!inherit);
                chSpin->setEnabled(!inherit);
                numSpin->setEnabled(!inherit);
            };
            syncAddrFields(fb.inheritTrigger);

            connect(inheritCheck, &QCheckBox::toggled, advWidget, [this, idx, syncAddrFields](bool checked) {
                if (syncing_ || idx >= rule_.midiFeedbacks.size()) {
                    return;
                }
                MidiFeedbackOutput &cur = rule_.midiFeedbacks[idx];
                cur.inheritTrigger = checked;
                if (!checked && rule_.midi.isValid()) {
                    cur.type = rule_.midi.type;
                    cur.channel = rule_.midi.channel;
                    cur.number = rule_.midi.number;
                }
                syncAddrFields(checked);
            });
            connect(typeCombo, &QComboBox::currentIndexChanged, advWidget, [this, idx, typeCombo]() {
                if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                    rule_.midiFeedbacks[idx].type = static_cast<MidiMessageType>(typeCombo->currentData().toInt());
                }
            });
            connect(chSpin, &QSpinBox::valueChanged, advWidget, [this, idx](int val) {
                if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                    rule_.midiFeedbacks[idx].channel = val;
                }
            });
            connect(numSpin, &QSpinBox::valueChanged, advWidget, [this, idx](int val) {
                if (!syncing_ && idx < rule_.midiFeedbacks.size()) {
                    rule_.midiFeedbacks[idx].number = val;
                }
            });

            connect(advBtn, &QPushButton::toggled, box, [this, idx, advWidget](bool checked) {
                if (idx < ledAdvancedExpanded_.size()) {
                    ledAdvancedExpanded_[idx] = checked;
                }
                advWidget->setVisible(checked);
            });

            boxLayout->addWidget(advWidget);
            ledOutputsLayout_->addWidget(box);
        }

        ledOutputsLayout_->addStretch(1);
        syncing_ = wasSyncing;
    }

    ShortcutRule rule_;
    bool isNewRule_ = false;
    QPointer<HotkeyManager> hotkeyManager_;
    QPointer<InputManager> inputManager_;
    bool syncing_ = false;
    bool applyingTheme_ = false;

    QLabel *warningBanner_ = nullptr;
    QTimer *warningTimer_ = nullptr;

    QCheckBox *enabledCheck_ = nullptr;
    QComboBox *scopeCombo_ = nullptr;
    QLabel *keyLbl_ = nullptr;
    KeyCaptureButton *keyCaptureBtn_ = nullptr;
    QPushButton *clearKeyBtn_ = nullptr;
    MidiCaptureButton *midiCaptureBtn_ = nullptr;
    QPushButton *clearMidiBtn_ = nullptr;
    QLabel *edgeLbl_ = nullptr;
    QComboBox *triggerEdgeCombo_ = nullptr;

    QComboBox *actionCombo_ = nullptr;
    QLabel *targetLabel_ = nullptr;
    QComboBox *targetCombo_ = nullptr;
    QLabel *slotLabel_ = nullptr;
    QComboBox *slotCombo_ = nullptr;
    QLabel *durationLabel_ = nullptr;
    QSpinBox *durationSpin_ = nullptr;

    QFrame *secLed_ = nullptr;
    QCheckBox *feedbackOnlyCheck_ = nullptr;
    QPushButton *addLedBtn_ = nullptr;
    QWidget *ledOutputsContainer_ = nullptr;
    QVBoxLayout *ledOutputsLayout_ = nullptr;
    std::vector<bool> ledAdvancedExpanded_;
    std::vector<int> ledTestSteps_;

    QFrame *secAxis_ = nullptr;
    QFrame *secMidiProBanner_ = nullptr;
    QLabel *axisModeLabel_ = nullptr;
    QComboBox *axisModeCombo_ = nullptr;
    QCheckBox *axisInvertCheck_ = nullptr;
    QCheckBox *axisBidirTbarCheck_ = nullptr;
    QWidget *axisRangeWidget_ = nullptr;
    QSpinBox *axisMinSpin_ = nullptr;
    QSpinBox *axisMaxSpin_ = nullptr;
    QLabel *axisSensLabel_ = nullptr;
    QSpinBox *axisSensSpin_ = nullptr;
    QCheckBox *axisMotorCheck_ = nullptr;
    QComboBox *axisOutPortCombo_ = nullptr;

    QPushButton *confirmBtn_ = nullptr;
};

} // namespace

class ShortcutRuleCardWidget final : public QFrame {
public:
    struct Callbacks {
        std::function<void(const ShortcutRule &)> onQuickToggle;
        std::function<void(const QString &)> onEdit;
        std::function<void(const QString &)> onTest;
        std::function<void(const QString &)> onDelete;
        std::function<void(ShortcutRuleCardWidget *)> onDragStarted;
        std::function<void(ShortcutRuleCardWidget *, const QPoint &)> onDragMoved;
        std::function<void(ShortcutRuleCardWidget *, const QPoint &)> onDragFinished;
    };

    ShortcutRuleCardWidget(const ShortcutRule &rule,
                           HotkeyManager *hotkeyManager,
                           Callbacks callbacks,
                           QWidget *parent = nullptr)
        : QFrame(parent),
          rule_(rule),
          hotkeyManager_(hotkeyManager),
          callbacks_(std::move(callbacks))
    {
        setObjectName(QStringLiteral("ShortcutRuleCard"));
        setCursor(Qt::OpenHandCursor);
        setupUi();
        loadRuleToUi(rule);
    }

    const QString &ruleId() const { return rule_.id; }

    void setLocatedHighlight(bool highlighted)
    {
        if (property("located").toBool() == highlighted) {
            return;
        }
        setProperty("located", highlighted);
        ThemeStyle::repolish(this);
    }

    void setAltRow(bool altRow)
    {
        if (property("altRow").toBool() == altRow) {
            return;
        }
        setProperty("altRow", altRow);
        ThemeStyle::repolish(this);
    }

    void syncDynamicStatus()
    {
        if (!hotkeyManager_) {
            return;
        }

        const QString catProp = HotkeyManager::actionCategoryId(rule_.actionKind);
        if (property("cat").toString() != catProp) {
            setProperty("cat", catProp);
            ThemeStyle::repolish(this);
        }

        const bool disabledProp = !rule_.enabled;
        if (property("disabledRule").toBool() != disabledProp) {
            setProperty("disabledRule", disabledProp);
            ThemeStyle::repolish(this);
        }

        const QString scopeProp = (rule_.scope == ShortcutScope::Project)
            ? QStringLiteral("project")
            : QStringLiteral("global");
        if (scopeBadge_) {
            scopeBadge_->setText(i18n::tr(rule_.scope == ShortcutScope::Project ? "Common.Project" : "Common.Global"));
            if (scopeBadge_->property("scope").toString() != scopeProp) {
                scopeBadge_->setProperty("scope", scopeProp);
                ThemeStyle::repolish(scopeBadge_);
            }
        }

        const std::vector<QString> conflictIds = hotkeyManager_->conflictingRuleIds(rule_.id);
        const bool hasConflict = !conflictIds.empty();
        if (conflictBadge_) {
            conflictBadge_->setVisible(hasConflict);
            if (hasConflict) {
                QStringList names;
                for (const QString &cid : conflictIds) {
                    const ShortcutRule other = hotkeyManager_->ruleById(cid);
                    names << QStringLiteral("• %1").arg(hotkeyManager_->describeRuleAction(other));
                }
                conflictBadge_->setToolTip(
                    i18n::trFmt("Shortcuts.UI.DuplicateKeyTip", names.join(QLatin1Char('\n'))));
            } else {
                conflictBadge_->setToolTip(QString());
            }
        }

        if (overrideBadge_) {
            if (rule_.scope == ShortcutScope::Project && hotkeyManager_->doesProjectRuleOverrideGlobal(rule_.id)) {
                overrideBadge_->setText(i18n::tr("Shortcuts.UI.ProjectPriority"));
                overrideBadge_->setProperty("status", QStringLiteral("priority"));
                overrideBadge_->setToolTip(i18n::tr("Shortcuts.UI.ProjectPriorityTip"));
                overrideBadge_->setVisible(true);
            } else if (rule_.scope == ShortcutScope::Global && hotkeyManager_->isGlobalRuleOverriddenByProject(rule_.id)) {
                overrideBadge_->setText(i18n::tr("Shortcuts.UI.OverriddenByProject"));
                overrideBadge_->setProperty("status", QStringLiteral("suppressed"));
                overrideBadge_->setToolTip(i18n::tr("Shortcuts.UI.OverriddenByProjectTip"));
                overrideBadge_->setVisible(true);
            } else {
                overrideBadge_->setVisible(false);
            }
            ThemeStyle::repolish(overrideBadge_);
        }
    }

    bool matchesFilter(int scopeFilter, const QString &categoryFilter, const QString &searchText) const
    {
        if (scopeFilter >= 0 && static_cast<int>(rule_.scope) != scopeFilter) {
            return false;
        }
        if (!categoryFilter.isEmpty() && HotkeyManager::actionCategoryId(rule_.actionKind) != categoryFilter) {
            return false;
        }
        if (searchText.isEmpty()) {
            return true;
        }
        const QString keyStr = HotkeyManager::formatKeyCombo(rule_.qtKey, rule_.qtModifiers);
        const QString midiStr = rule_.midi.isValid() ? HotkeyManager::formatMidiTriggerForRule(rule_) : QString();
        const QString axisStr = HotkeyManager::formatAxisSummaryTag(rule_);
        const QString ledTag = HotkeyManager::ruleHasAnyLedFeedback(rule_) ? QStringLiteral("LED") : QString();
        const QString descStr = hotkeyManager_ ? hotkeyManager_->describeRuleAction(rule_) : QString();
        const QString scopeStr = (rule_.scope == ShortcutScope::Project)
            ? i18n::tr("Common.Project")
            : i18n::tr("Common.Global");
        return keyStr.contains(searchText, Qt::CaseInsensitive) ||
               midiStr.contains(searchText, Qt::CaseInsensitive) ||
               axisStr.contains(searchText, Qt::CaseInsensitive) ||
               ledTag.contains(searchText, Qt::CaseInsensitive) ||
               descStr.contains(searchText, Qt::CaseInsensitive) ||
               scopeStr.contains(searchText, Qt::CaseInsensitive) ||
               rule_.targetSceneName.contains(searchText, Qt::CaseInsensitive);
    }

protected:
    void mouseDoubleClickEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && callbacks_.onEdit) {
            callbacks_.onEdit(rule_.id);
            event->accept();
            return;
        }
        QFrame::mouseDoubleClickEvent(event);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton) {
            leftPressed_ = true;
            dragging_ = false;
            dragStartGlobalPos_ = event->globalPosition().toPoint();
            event->accept();
            return;
        }
        QFrame::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        if (leftPressed_ && (event->buttons() & Qt::LeftButton)) {
            const QPoint curGlobal = event->globalPosition().toPoint();
            if (!dragging_) {
                if ((curGlobal - dragStartGlobalPos_).manhattanLength() >= QApplication::startDragDistance()) {
                    dragging_ = true;
                    setCursor(Qt::ClosedHandCursor);
                    setProperty("dragging", true);
                    ThemeStyle::repolish(this);
                    if (callbacks_.onDragStarted) {
                        callbacks_.onDragStarted(this);
                    }
                }
            }
            if (dragging_ && callbacks_.onDragMoved) {
                callbacks_.onDragMoved(this, curGlobal);
            }
            event->accept();
            return;
        }
        QFrame::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (event->button() == Qt::LeftButton && leftPressed_) {
            const bool wasDragging = dragging_;
            leftPressed_ = false;
            dragging_ = false;
            setCursor(Qt::OpenHandCursor);
            if (wasDragging) {
                setProperty("dragging", false);
                ThemeStyle::repolish(this);
                if (callbacks_.onDragFinished) {
                    callbacks_.onDragFinished(this, event->globalPosition().toPoint());
                }
            }
            event->accept();
            return;
        }
        QFrame::mouseReleaseEvent(event);
    }

private:
    void setupUi()
    {
        auto *row = new QHBoxLayout(this);
        row->setContentsMargins(10, 7, 10, 7);
        row->setSpacing(8);

        dragGripLabel_ = new QLabel(QStringLiteral("\u22EE\u22EE"), this);
        dragGripLabel_->setObjectName(QStringLiteral("RuleDragGrip"));
        dragGripLabel_->setToolTip(i18n::tr("Shortcuts.UI.DragReorderTip"));
        dragGripLabel_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        row->addWidget(dragGripLabel_);

        enabledCheck_ = new QCheckBox(this);
        enabledCheck_->setToolTip(i18n::tr("Common.Active"));
        connect(enabledCheck_, &QCheckBox::toggled, this, [this](bool checked) {
            if (syncing_) {
                return;
            }
            rule_.enabled = checked;
            if (callbacks_.onQuickToggle) {
                callbacks_.onQuickToggle(rule_);
            }
        });
        row->addWidget(enabledCheck_);

        scopeBadge_ = new QLabel(this);
        scopeBadge_->setObjectName(QStringLiteral("ScopeBadge"));
        scopeBadge_->setAlignment(Qt::AlignCenter);
        scopeBadge_->setMinimumWidth(56);
        row->addWidget(scopeBadge_);

        keyChip_ = new QLabel(this);
        keyChip_->setObjectName(QStringLiteral("KeyChip"));
        row->addWidget(keyChip_);

        midiChip_ = new QLabel(this);
        midiChip_->setObjectName(QStringLiteral("MidiChip"));
        row->addWidget(midiChip_);

        unboundChip_ = new QLabel(i18n::tr("Shortcuts.UI.NoTriggerBadge"), this);
        unboundChip_->setObjectName(QStringLiteral("UnboundChip"));
        row->addWidget(unboundChip_);

        ledBadge_ = new QLabel(this);
        ledBadge_->setObjectName(QStringLiteral("LedStatusBadge"));
        row->addWidget(ledBadge_);

        axisBadge_ = new QLabel(this);
        axisBadge_->setObjectName(QStringLiteral("AxisModeBadge"));
        row->addWidget(axisBadge_);

        actionTitleLabel_ = new QLabel(this);
        actionTitleLabel_->setObjectName(QStringLiteral("RuleTitleLabel"));
        row->addWidget(actionTitleLabel_);

        actionDetailLabel_ = new QLabel(this);
        actionDetailLabel_->setObjectName(QStringLiteral("RuleDetailLabel"));
        row->addWidget(actionDetailLabel_, 1);

        conflictBadge_ = new QLabel(i18n::tr("Shortcuts.UI.DuplicateKeyBadge"), this);
        conflictBadge_->setObjectName(QStringLiteral("ConflictBadge"));
        conflictBadge_->setVisible(false);
        row->addWidget(conflictBadge_);

        overrideBadge_ = new QLabel(this);
        overrideBadge_->setObjectName(QStringLiteral("OverrideBadge"));
        overrideBadge_->setVisible(false);
        row->addWidget(overrideBadge_);

        editBtn_ = new QPushButton(i18n::tr("Shortcuts.UI.EditBtn"), this);
        editBtn_->setObjectName(QStringLiteral("RuleEditBtn"));
        editBtn_->setCursor(Qt::PointingHandCursor);
        editBtn_->setFixedHeight(25);
        editBtn_->setToolTip(i18n::tr("Shortcuts.UI.EditTip"));
        connect(editBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onEdit) {
                callbacks_.onEdit(rule_.id);
            }
        });
        row->addWidget(editBtn_);

        testBtn_ = new QPushButton(i18n::tr("Common.Test"), this);
        testBtn_->setObjectName(QStringLiteral("RuleTestBtn"));
        testBtn_->setCursor(Qt::PointingHandCursor);
        testBtn_->setFixedHeight(25);
        testBtn_->setToolTip(i18n::tr("Shortcuts.UI.TestTip"));
        connect(testBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onTest) {
                callbacks_.onTest(rule_.id);
            }
        });
        row->addWidget(testBtn_);

        deleteBtn_ = new QPushButton(i18n::tr("Common.Delete"), this);
        deleteBtn_->setObjectName(QStringLiteral("RuleDeleteBtn"));
        deleteBtn_->setCursor(Qt::PointingHandCursor);
        deleteBtn_->setFixedHeight(25);
        deleteBtn_->setToolTip(i18n::tr("Shortcuts.UI.DeleteTip"));
        connect(deleteBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onDelete) {
                callbacks_.onDelete(rule_.id);
            }
        });
        row->addWidget(deleteBtn_);
    }

    void loadRuleToUi(const ShortcutRule &r)
    {
        syncing_ = true;
        rule_ = r;

        enabledCheck_->setChecked(rule_.enabled);

        const bool isCont = HotkeyManager::actionIsContinuous(rule_.actionKind);
        const bool hasKey = !isCont && (rule_.qtKey != 0);
        const bool hasMidi = rule_.midi.isValid();
        int activeLeds = 0;
        if (!isCont) {
            for (const MidiFeedbackOutput &fb : rule_.midiFeedbacks) {
                if (fb.enabled) {
                    ++activeLeds;
                }
            }
        }
        const bool hasLed = !isCont && ((activeLeds > 0) || rule_.feedbackOnly);

        keyChip_->setVisible(hasKey);
        if (hasKey) {
            keyChip_->setText(HotkeyManager::formatKeyCombo(rule_.qtKey, rule_.qtModifiers));
        }

        midiChip_->setVisible(hasMidi);
        if (hasMidi) {
            midiChip_->setText(HotkeyManager::formatMidiTriggerForRule(rule_));
            midiChip_->setProperty("axis", isCont);
            midiChip_->setProperty("edge", (!isCont && rule_.midi.triggerEdge == MidiTriggerEdge::Release)
                                               ? QStringLiteral("off")
                                               : QStringLiteral("on"));
            ThemeStyle::repolish(midiChip_);
        }

        unboundChip_->setVisible(!hasKey && !hasMidi && !hasLed);

        ledBadge_->setVisible(hasLed);
        if (hasLed) {
            QString ledText;
            if (rule_.feedbackOnly && activeLeds <= 1) {
                ledText = i18n::tr("Shortcuts.LED.BadgeOnly");
            } else if (rule_.feedbackOnly) {
                ledText = QStringLiteral("%1 (%2)").arg(i18n::tr("Shortcuts.LED.BadgeOnly")).arg(activeLeds);
            } else if (activeLeds > 1) {
                ledText = i18n::trFmt("Shortcuts.LED.ToggleBtnCount", activeLeds);
            } else {
                ledText = i18n::tr("Shortcuts.LED.ToggleBtn");
            }
            ledBadge_->setText(ledText);
            ledBadge_->setProperty("feedbackOnly", rule_.feedbackOnly);
            ThemeStyle::repolish(ledBadge_);
        }

        if (axisBadge_) {
            axisBadge_->setVisible(isCont);
            if (isCont) {
                axisBadge_->setText(HotkeyManager::formatAxisSummaryTag(rule_));
            }
        }

        const QString title = HotkeyManager::actionDisplayName(rule_.actionKind);
        actionTitleLabel_->setText(title);

        const QString fullDesc = hotkeyManager_ ? hotkeyManager_->describeRuleAction(rule_) : title;
        QString detail;
        if (fullDesc.size() > title.size() + 2 && fullDesc.startsWith(title + QStringLiteral(" (")) &&
            fullDesc.endsWith(QLatin1Char(')'))) {
            detail = fullDesc.mid(title.size() + 2, fullDesc.size() - title.size() - 3);
        }
        actionDetailLabel_->setText(detail.isEmpty() ? QString() : QStringLiteral("— %1").arg(shortenText(detail, 52)));
        setToolTip(fullDesc);

        testBtn_->setEnabled(!rule_.feedbackOnly && !isCont);

        syncDynamicStatus();
        syncing_ = false;
    }

    ShortcutRule rule_;
    QPointer<HotkeyManager> hotkeyManager_;
    Callbacks callbacks_;
    bool syncing_ = false;

    QLabel *dragGripLabel_ = nullptr;
    QCheckBox *enabledCheck_ = nullptr;
    QLabel *scopeBadge_ = nullptr;
    QLabel *keyChip_ = nullptr;
    QLabel *midiChip_ = nullptr;
    QLabel *unboundChip_ = nullptr;
    QLabel *ledBadge_ = nullptr;
    QLabel *axisBadge_ = nullptr;
    QLabel *actionTitleLabel_ = nullptr;
    QLabel *actionDetailLabel_ = nullptr;
    QLabel *conflictBadge_ = nullptr;
    QLabel *overrideBadge_ = nullptr;
    QPushButton *editBtn_ = nullptr;
    QPushButton *testBtn_ = nullptr;
    QPushButton *deleteBtn_ = nullptr;

    bool leftPressed_ = false;
    bool dragging_ = false;
    QPoint dragStartGlobalPos_;
};

ShortcutsDialog::ShortcutsDialog(HotkeyManager *hotkeyManager,
                                 InputManager *inputManager,
                                 QWidget *parent)
    : QDialog(parent),
      hotkeyManager_(hotkeyManager),
      inputManager_(inputManager)
{
    setWindowTitle(i18n::tr("Shortcuts.UI.WindowTitle"));
    ThemeStyle::applyAppIcon(this);
    resize(1160, 720);
    setMinimumSize(960, 560);

    warningTimer_ = new QTimer(this);
    warningTimer_->setSingleShot(true);
    warningTimer_->setInterval(6000);
    connect(warningTimer_, &QTimer::timeout, this, [this]() {
        if (warningBanner_) {
            warningBanner_->setVisible(false);
        }
    });

    locateTimer_ = new QTimer(this);
    locateTimer_->setSingleShot(true);
    locateTimer_->setInterval(2000);
    connect(locateTimer_, &QTimer::timeout, this, [this]() {
        clearLocatedHighlight();
        if (locateBanner_) {
            locateBanner_->setVisible(false);
        }
    });

    setupUi();
    applyStyle();
    ThemeStyle::connectThemeChanged(this, [this]() { applyStyle(); });

    if (hotkeyManager_) {
        connect(hotkeyManager_, &HotkeyManager::shortcutsChanged, this, &ShortcutsDialog::onShortcutsChanged);
        connect(hotkeyManager_, &HotkeyManager::logsChanged, this, &ShortcutsDialog::onLogsChanged);
        if (MidiController *midiCtrl = hotkeyManager_->midiController()) {
            connect(midiCtrl, &MidiController::devicesChanged, this, &ShortcutsDialog::onMidiDevicesChanged);
            connect(midiCtrl, &MidiController::midiInputReceived, this, &ShortcutsDialog::onMidiInputReceived);
            connect(midiCtrl, &MidiController::midiActivity, this, &ShortcutsDialog::onMidiActivity);
        }
    }
    if (inputManager_) {
        connect(inputManager_, &InputManager::inputsChanged, this, &ShortcutsDialog::onShortcutsChanged);
    }
    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this, &ShortcutsDialog::refreshMidiBar);
    }

    refreshAll();
}

ShortcutsDialog::~ShortcutsDialog()
{
    removeAppEventFilter();
    if (hotkeyManager_) {
        hotkeyManager_->setDialogLocateActive(false);
    }
    endAnyCapture();
}

void ShortcutsDialog::setupUi()
{
    auto *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(12, 12, 12, 12);
    rootLayout->setSpacing(9);

    // Barra superior mestre
    auto *topBar = new QHBoxLayout();
    topBar->setSpacing(8);

    globalToggleBtn_ = new QPushButton(this);
    globalToggleBtn_->setObjectName(QStringLiteral("GlobalToggleBtn"));
    globalToggleBtn_->setCheckable(true);
    globalToggleBtn_->setCursor(Qt::PointingHandCursor);
    connect(globalToggleBtn_, &QPushButton::clicked, this, &ShortcutsDialog::onGlobalToggleClicked);
    topBar->addWidget(globalToggleBtn_);

    onlySwitcherCheck_ = new QCheckBox(i18n::tr("Shortcuts.UI.OnlySwitcherMode"), this);
    onlySwitcherCheck_->setToolTip(i18n::tr("Shortcuts.UI.OnlySwitcherModeTip"));
    connect(onlySwitcherCheck_, &QCheckBox::toggled, this, &ShortcutsDialog::onOnlySwitcherToggled);
    topBar->addWidget(onlySwitcherCheck_);

    summaryLabel_ = new QLabel(this);
    summaryLabel_->setObjectName(QStringLiteral("ShortcutsSummaryLabel"));
    summaryLabel_->setProperty("hasConflicts", false);
    topBar->addWidget(summaryLabel_);

    topBar->addStretch(1);

    presetsBtn_ = new QPushButton(i18n::tr("Shortcuts.Preset.Button"), this);
    presetsBtn_->setObjectName(QStringLiteral("PresetsBtn"));
    presetsBtn_->setCursor(Qt::PointingHandCursor);

    auto *presetMenu = new QMenu(presetsBtn_);
    auto populatePresetItems = [this](QMenu *subMenu, ShortcutScope scope, bool replace) {
        subMenu->addAction(
            i18n::tr("Shortcuts.Preset.FullSwitcher"),
            this, [this, scope, replace]() {
                if (hotkeyManager_) {
                    hotkeyManager_->applyPreset(ShortcutPresetKind::BroadcastStandard, replace, scope);
                }
            });
        subMenu->addAction(i18n::tr("Shortcuts.Preset.Preview1to9"), this, [this, scope, replace]() {
            if (hotkeyManager_) {
                hotkeyManager_->applyPreset(ShortcutPresetKind::QuickPreview1To9, replace, scope);
            }
        });
        subMenu->addAction(i18n::tr("Shortcuts.Preset.Numpad"), this, [this, scope, replace]() {
            if (hotkeyManager_) {
                hotkeyManager_->applyPreset(ShortcutPresetKind::NumpadDirectCut, replace, scope);
            }
        });
        subMenu->addAction(i18n::tr("Shortcuts.Preset.AudioPlaylist"), this, [this, scope, replace]() {
            if (hotkeyManager_) {
                hotkeyManager_->applyPreset(ShortcutPresetKind::AudioAndPlaylist, replace, scope);
            }
        });
    };

    QMenu *globalReplaceMenu = presetMenu->addMenu(i18n::tr("Shortcuts.Preset.ApplyGlobal"));
    populatePresetItems(globalReplaceMenu, ShortcutScope::Global, true);

    QMenu *globalMergeMenu = presetMenu->addMenu(i18n::tr("Shortcuts.Preset.AddGlobal"));
    populatePresetItems(globalMergeMenu, ShortcutScope::Global, false);

    presetMenu->addSeparator();

    QMenu *projectReplaceMenu = presetMenu->addMenu(i18n::tr("Shortcuts.Preset.ApplyProject"));
    populatePresetItems(projectReplaceMenu, ShortcutScope::Project, true);

    QMenu *projectMergeMenu = presetMenu->addMenu(i18n::tr("Shortcuts.Preset.AddProject"));
    populatePresetItems(projectMergeMenu, ShortcutScope::Project, false);

    presetMenu->addSeparator();
    presetMenu->addAction(i18n::tr("Shortcuts.Clear.ProjectAction"), this, [this]() {
        onClearScopeClicked(false, true, QString());
    });
    presetMenu->addAction(i18n::tr("Shortcuts.Clear.GlobalAction"), this, [this]() {
        onClearScopeClicked(true, false, QString());
    });
    presetMenu->addAction(i18n::tr("Shortcuts.Clear.AllAction"), this, [this]() {
        onClearScopeClicked(true, true, QString());
    });
    presetsBtn_->setMenu(presetMenu);
    topBar->addWidget(presetsBtn_);

    addShortcutBtn_ = new QPushButton(i18n::tr("Shortcuts.UI.NewShortcut"), this);
    addShortcutBtn_->setObjectName(QStringLiteral("AddRuleBtn"));
    addShortcutBtn_->setCursor(Qt::PointingHandCursor);
    connect(addShortcutBtn_, &QPushButton::clicked, this, &ShortcutsDialog::onAddShortcutClicked);
    topBar->addWidget(addShortcutBtn_);

    rootLayout->addLayout(topBar);

    // Barra compacta de Controladoras MIDI & Saída LED Padrão
    auto *midiBar = new QFrame(this);
    midiBar->setObjectName(QStringLiteral("MidiBar"));
    auto *midiBarLayout = new QHBoxLayout(midiBar);
    midiBarLayout->setContentsMargins(8, 5, 8, 5);
    midiBarLayout->setSpacing(8);

    midiStatusBadge_ = new QLabel(i18n::tr("Shortcuts.MIDI.StatusDisconnected"), midiBar);
    midiStatusBadge_->setObjectName(QStringLiteral("MidiStatusBadge"));
    midiStatusBadge_->setProperty("connected", false);
    midiBarLayout->addWidget(midiStatusBadge_);

    auto *outLbl = new QLabel(i18n::tr("Shortcuts.MIDI.DefaultOutputLabel"), midiBar);
    outLbl->setObjectName(QStringLiteral("MutedLabel"));
    midiBarLayout->addWidget(outLbl);

    midiDefaultOutCombo_ = new QComboBox(midiBar);
    midiDefaultOutCombo_->setMinimumWidth(210);
    midiDefaultOutCombo_->setMaximumWidth(300);
    connect(midiDefaultOutCombo_, &QComboBox::currentIndexChanged, this, [this]() {
        if (refreshingMidiCombo_ || !hotkeyManager_) {
            return;
        }
        if (MidiController *midiCtrl = hotkeyManager_->midiController()) {
            midiCtrl->setDefaultOutputPort(midiDefaultOutCombo_->currentData().toString());
            hotkeyManager_->refreshAllMidiFeedback(true);
        }
    });
    midiBarLayout->addWidget(midiDefaultOutCombo_);

    midiRefreshBtn_ = new QPushButton(i18n::tr("Shortcuts.MIDI.RefreshBtn"), midiBar);
    midiRefreshBtn_->setCursor(Qt::PointingHandCursor);
    midiRefreshBtn_->setFixedHeight(24);
    connect(midiRefreshBtn_, &QPushButton::clicked, this, [this]() {
        MidiController *midiCtrl = hotkeyManager_ ? hotkeyManager_->midiController() : nullptr;
        if (!midiCtrl || !midiCtrl->isMidiAllowedByLicense()) {
            LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Midi"));
            return;
        }
        midiCtrl->refreshPorts();
        hotkeyManager_->refreshAllMidiFeedback(true);
    });
    midiBarLayout->addWidget(midiRefreshBtn_);

    midiBarLayout->addStretch(1);

    midiActivityLabel_ = new QLabel(i18n::tr("Shortcuts.MIDI.NoActivity"), midiBar);
    midiActivityLabel_->setObjectName(QStringLiteral("MutedLabel"));
    midiBarLayout->addWidget(midiActivityLabel_);

    rootLayout->addWidget(midiBar);

    // Barra de Escopo (Todos | Globais | Projeto Atual) + Busca
    auto *scopeBar = new QHBoxLayout();
    scopeBar->setSpacing(6);

    auto *scopeLbl = new QLabel(i18n::tr("Shortcuts.UI.ScopeLabel"), this);
    scopeLbl->setObjectName(QStringLiteral("MutedLabel"));
    scopeBar->addWidget(scopeLbl);

    scopeGroup_ = new QButtonGroup(this);
    scopeGroup_->setExclusive(true);

    auto makeScopeBtn = [this, scopeBar](const QString &text, int scopeVal, bool checked) -> QPushButton * {
        auto *btn = new QPushButton(text, this);
        btn->setObjectName(QStringLiteral("ScopeFilterBtn"));
        btn->setCheckable(true);
        btn->setChecked(checked);
        btn->setCursor(Qt::PointingHandCursor);
        connect(btn, &QPushButton::clicked, this, [this, scopeVal]() {
            if (activeScopeFilter_ != scopeVal) {
                activeScopeFilter_ = scopeVal;
                refreshCardsArea();
            }
        });
        scopeGroup_->addButton(btn);
        scopeBar->addWidget(btn);
        return btn;
    };

    scopeAllBtn_ = makeScopeBtn(i18n::trFmt("Shortcuts.UI.ScopeAllCount", 0), -1, true);
    scopeGlobalBtn_ = makeScopeBtn(i18n::trFmt("Shortcuts.UI.ScopeGlobalCount", 0), static_cast<int>(ShortcutScope::Global), false);
    scopeProjectBtn_ = makeScopeBtn(i18n::trFmt("Shortcuts.UI.ScopeProjectDefaultCount", 0), static_cast<int>(ShortcutScope::Project), false);

    scopeBar->addStretch(1);

    searchEdit_ = new QLineEdit(this);
    searchEdit_->setObjectName(QStringLiteral("SearchEdit"));
    searchEdit_->setPlaceholderText(i18n::tr("Shortcuts.UI.FilterPlaceholder"));
    searchEdit_->setClearButtonEnabled(true);
    searchEdit_->setMinimumWidth(260);
    connect(searchEdit_, &QLineEdit::textChanged, this, [this](const QString &txt) {
        searchQuery_ = txt.trimmed();
        refreshCardsArea();
    });
    scopeBar->addWidget(searchEdit_);

    rootLayout->addLayout(scopeBar);

    // Barra de filtros por categoria
    auto *filterBar = new QHBoxLayout();
    filterBar->setSpacing(6);

    categoryGroup_ = new QButtonGroup(this);
    categoryGroup_->setExclusive(true);

    struct FilterItem {
        QString label;
        QString catId;
    };
    const std::vector<FilterItem> filters = {
        {i18n::tr("Shortcuts.Cat.All"), QString()},
        {i18n::tr("Shortcuts.Cat.Transitions"), QStringLiteral("transitions")},
        {i18n::tr("Shortcuts.Cat.Inputs"), QStringLiteral("inputs")},
        {i18n::tr("Shortcuts.Cat.Dsk"), QStringLiteral("dsk")},
        {i18n::tr("Shortcuts.Cat.AudioBuses"), QStringLiteral("audio")},
        {i18n::tr("Shortcuts.Cat.MediaPlaylist"), QStringLiteral("media")},
        {i18n::tr("Shortcuts.Cat.FadersKnobs"), QStringLiteral("faders")},
        {i18n::tr("Shortcuts.Cat.OutputsObs"), QStringLiteral("system")},
    };

    for (size_t i = 0; i < filters.size(); ++i) {
        auto *btn = new QPushButton(filters[i].label, this);
        btn->setObjectName(QStringLiteral("CategoryFilterBtn"));
        btn->setCheckable(true);
        btn->setChecked(i == 0);
        btn->setCursor(Qt::PointingHandCursor);
        const QString catId = filters[i].catId;
        connect(btn, &QPushButton::clicked, this, [this, catId]() {
            if (activeCategoryFilter_ != catId) {
                activeCategoryFilter_ = catId;
                refreshCardsArea();
            }
        });
        categoryGroup_->addButton(btn);
        filterBar->addWidget(btn);
    }
    filterBar->addStretch(1);

    auto *locateHintLabel = new QLabel(i18n::tr("Shortcuts.UI.LocateHint"), this);
    locateHintLabel->setObjectName(QStringLiteral("LocateHintLabel"));
    filterBar->addWidget(locateHintLabel);

    rootLayout->addLayout(filterBar);

    // Banner de alerta
    warningBanner_ = new QLabel(this);
    warningBanner_->setObjectName(QStringLiteral("WarningBanner"));
    warningBanner_->setWordWrap(true);
    warningBanner_->setVisible(false);
    rootLayout->addWidget(warningBanner_);

    // Banner de localização rápida / confirmação
    locateBanner_ = new QLabel(this);
    locateBanner_->setObjectName(QStringLiteral("LocateBanner"));
    locateBanner_->setWordWrap(true);
    locateBanner_->setVisible(false);
    rootLayout->addWidget(locateBanner_);

    // Área central com scroll dos cards
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    cardsScrollArea_ = scroll;

    cardsContainer_ = new QWidget(scroll);
    cardsLayout_ = new QVBoxLayout(cardsContainer_);
    cardsLayout_->setContentsMargins(2, 2, 2, 4);
    cardsLayout_->setSpacing(5);

    emptyLabel_ = new QLabel(i18n::tr("Shortcuts.UI.EmptyFilterHint"), cardsContainer_);
    emptyLabel_->setObjectName(QStringLiteral("EmptyShortcutsLabel"));
    emptyLabel_->setAlignment(Qt::AlignCenter);
    cardsLayout_->addWidget(emptyLabel_);
    cardsLayout_->addStretch(1);

    dropIndicator_ = new QFrame(cardsContainer_);
    dropIndicator_->setObjectName(QStringLiteral("ShortcutDropIndicator"));
    dropIndicator_->setFixedHeight(3);
    dropIndicator_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    dropIndicator_->hide();

    scroll->setWidget(cardsContainer_);
    rootLayout->addWidget(scroll, 1);

    // Nota OBS + Log ao vivo
    auto *noteLabel = new QLabel(i18n::tr("Shortcuts.UI.FooterTip"), this);
    noteLabel->setObjectName(QStringLiteral("MutedLabel"));
    noteLabel->setWordWrap(true);
    rootLayout->addWidget(noteLabel);

    auto *logHeader = new QHBoxLayout();
    auto *logTitle = new QLabel(i18n::tr("Shortcuts.UI.LiveHistoryLabel"), this);
    logTitle->setObjectName(QStringLiteral("MutedLabel"));
    logHeader->addWidget(logTitle);
    logHeader->addStretch(1);

    clearLogBtn_ = new QPushButton(i18n::tr("Common.ClearLog"), this);
    clearLogBtn_->setCursor(Qt::PointingHandCursor);
    clearLogBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    connect(clearLogBtn_, &QPushButton::clicked, this, [this]() {
        if (hotkeyManager_) {
            hotkeyManager_->clearLogs();
        }
    });
    logHeader->addWidget(clearLogBtn_);
    rootLayout->addLayout(logHeader);

    logList_ = new QListWidget(this);
    logList_->setObjectName(QStringLiteral("ShortcutLogList"));
    logList_->setFixedHeight(74);
    rootLayout->addWidget(logList_);

    auto *footerRow = new QHBoxLayout();
    footerRow->addStretch(1);
    auto *closeBtn = new QPushButton(i18n::tr("Common.Close"), this);
    closeBtn->setFixedSize(96, ThemeStyle::kBtnHeightDefault);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footerRow->addWidget(closeBtn);
    rootLayout->addLayout(footerRow);
}

void ShortcutsDialog::applyStyle()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors ok = ThemeStyle::badge(t, ThemeStyle::Tone::Success);
    const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
    const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
    const ThemeStyle::BadgeColors danger = ThemeStyle::badge(t, ThemeStyle::Tone::Danger);

    QString qss = ThemeStyle::dialogBaseQss(t);
    qss += QStringLiteral(
        "QLabel#ShortcutsSummaryLabel { color: %1; font-size: 12px; font-weight: 600; }"
        "QLabel#ShortcutsSummaryLabel[hasConflicts=\"true\"] { color: %2; font-weight: 700; }"
        "QLabel#LocateHintLabel { color: %1; font-size: 11px; font-style: italic; }"
        "QLabel#EmptyShortcutsLabel { color: %3; font-size: 12px; padding: 36px; border: 1px dashed %4; border-radius: 6px; }"
        "QLabel#WarningBanner { background-color: %5; color: %6; border: 1px solid %7; border-radius: 5px; padding: 6px 10px; font-size: 11px; font-weight: bold; }"
        "QListWidget#ShortcutLogList { font-family: monospace; font-size: 11px; }"
    ).arg(t.textSecondary, t.logWarnColor.name(), t.textMuted, t.borderDefault,
          danger.bg, danger.fg, danger.border);

    // Cartões escaneáveis com zebra alternada + faixa lateral por categoria + hover + destaque localizado
    qss += QStringLiteral(
        "QFrame#ShortcutRuleCard { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
        "QFrame#ShortcutRuleCard[altRow=\"true\"] { background-color: %3; }"
        "QFrame#ShortcutRuleCard:hover { border-color: %4; }"
        "QFrame#ShortcutRuleCard[cat=\"inputs\"] { border-left: 3px solid #2ecc71; }"
        "QFrame#ShortcutRuleCard[cat=\"transitions\"] { border-left: 3px solid #e53935; }"
        "QFrame#ShortcutRuleCard[cat=\"dsk\"] { border-left: 3px solid #a855f7; }"
        "QFrame#ShortcutRuleCard[cat=\"audio\"] { border-left: 3px solid #0ea5e9; }"
        "QFrame#ShortcutRuleCard[cat=\"media\"] { border-left: 3px solid #f59e0b; }"
        "QFrame#ShortcutRuleCard[cat=\"faders\"] { border-left: 3px solid #14b8a6; }"
        "QFrame#ShortcutRuleCard[cat=\"system\"] { border-left: 3px solid %5; }"
        "QFrame#ShortcutRuleCard[dragging=\"true\"] { border: 1px dashed %5; }"
        "QFrame#ShortcutRuleCard[located=\"true\"] { background-color: %6; border: 2px solid %7; }"
    ).arg(t.bgSurface, t.borderSubtle, t.bgSurfaceRaised, t.borderStrong, t.accentBorder,
          info.bg, t.accent);

    qss += QStringLiteral(
        "QLabel#RuleDragGrip { color: %1; font-size: 13px; font-weight: bold; padding-right: 2px; background: transparent; }"
        "QLabel#LocateBanner { background-color: %2; color: %3; border: 1px solid %4; border-radius: 5px; padding: 5px 10px; font-size: 11px; font-weight: bold; }"
        "QFrame#ShortcutDropIndicator { background-color: %5; border-radius: 1px; }"
        "QLabel#RuleTitleLabel { color: %6; font-size: 12px; font-weight: 700; }"
        "QLabel#RuleDetailLabel { color: %7; font-size: 11px; }"
        "QFrame#ShortcutRuleCard[disabledRule=\"true\"] QLabel#RuleTitleLabel { color: %1; }"
        "QFrame#ShortcutRuleCard[disabledRule=\"true\"] QLabel#RuleDetailLabel { color: %1; }"
    ).arg(t.textMuted, info.bg, info.fg, info.border, t.accent, t.textPrimary, t.textSecondary);

    qss += QStringLiteral(
        "QLabel#ScopeBadge { background-color: %1; color: %2; border: 1px solid %3; border-radius: 4px; padding: 2px 6px; font-size: 10px; font-weight: 600; }"
        "QLabel#ScopeBadge[scope=\"project\"] { background-color: %4; color: %5; border-color: %6; }"
        "QLabel#KeyChip { background-color: %7; color: %8; border: 1px solid %3; border-radius: 4px; padding: 2px 7px; font-family: monospace; font-size: 11px; font-weight: 700; }"
        "QLabel#MidiChip { background-color: %9; color: %10; border: 1px solid %11; border-radius: 4px; padding: 2px 7px; font-family: monospace; font-size: 11px; font-weight: 700; }"
        "QLabel#MidiChip[edge=\"off\"] { background-color: %12; color: %13; border-color: %14; }"
    ).arg(t.bgButton, t.textSecondary, t.borderDefault,
          t.accentSubtleBg, t.accentSubtleFg, t.accentSubtleBorder,
          t.bgInput, t.textPrimary)
     .arg(info.bg, info.fg, info.border, warn.bg, warn.fg, warn.border);

    qss += QStringLiteral(
        "QLabel#UnboundChip { background-color: %1; color: %2; border: 1px dashed %3; border-radius: 4px; padding: 2px 7px; font-size: 10px; }"
        "QLabel#LedStatusBadge { background-color: %4; color: %5; border: 1px solid %6; border-radius: 4px; padding: 2px 6px; font-size: 10px; font-weight: 700; }"
        "QLabel#LedStatusBadge[feedbackOnly=\"true\"] { background-color: %7; color: %8; border-color: %9; }"
        "QLabel#AxisModeBadge { background-color: %10; color: %11; border: 1px solid %12; border-radius: 4px; padding: 2px 6px; font-size: 10px; font-weight: 700; }"
    ).arg(t.bgInput, t.textMuted, t.borderDefault,
          ok.bg, ok.fg, ok.border,
          warn.bg, warn.fg, warn.border,
          t.accentSubtleBg, t.accentSubtleFg, t.accentSubtleBorder);

    qss += QStringLiteral(
        "QPushButton#GlobalToggleBtn { padding: 5px 12px; font-weight: bold; }"
        "QPushButton#GlobalToggleBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#GlobalToggleBtn:!checked { background-color: %4; border-color: %5; color: %6; }"
        "QPushButton#PresetsBtn { background-color: %7; border-color: %8; color: %9; padding: 5px 12px; }"
        "QPushButton#PresetsBtn:hover { background-color: %10; color: %11; }"
    ).arg(ok.bg, ok.border, ok.fg, warn.bg, warn.border, warn.fg,
          t.accentSubtleBg, t.accentSubtleBorder, t.accentSubtleFg)
     .arg(t.accent, t.accentText);

    qss += QStringLiteral(
        "QPushButton#AddRuleBtn { background-color: %1; border-color: %2; color: %3; font-weight: bold; padding: 5px 12px; }"
        "QPushButton#AddRuleBtn:hover { background-color: %4; }"
        "QPushButton#ScopeFilterBtn { background-color: %5; border-color: %6; border-radius: 4px; padding: 4px 12px; font-size: 11px; }"
        "QPushButton#ScopeFilterBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#CategoryFilterBtn { background-color: %5; border-color: %6; border-radius: 10px; padding: 3px 11px; font-size: 11px; }"
        "QPushButton#CategoryFilterBtn:checked { background-color: %1; border-color: %2; color: %3; }"
    ).arg(t.accent, t.accentBorder, t.accentText, t.accentHover, t.bgSurface, t.borderDefault);

    qss += QStringLiteral(
        "QLabel#ConflictBadge { background-color: %1; color: %2; border: 1px solid %3; border-radius: 4px; padding: 2px 7px; font-size: 10px; font-weight: bold; }"
        "QLabel#OverrideBadge { border-radius: 4px; padding: 2px 7px; font-size: 10px; font-weight: bold; }"
        "QLabel#OverrideBadge[status=\"priority\"] { background-color: %4; color: %5; border: 1px solid %6; }"
        "QLabel#OverrideBadge[status=\"suppressed\"] { background-color: %1; color: %2; border: 1px solid %3; }"
        "QPushButton#RuleEditBtn { background-color: %11; border-color: %12; color: %13; padding: 3px 10px; font-weight: 600; }"
        "QPushButton#RuleTestBtn { background-color: %4; border-color: %6; color: %5; padding: 3px 9px; }"
        "QPushButton#RuleDeleteBtn { background-color: %7; border-color: %8; color: %9; padding: 3px 8px; }"
        "QPushButton#RuleDeleteBtn:hover:enabled { background-color: %8; color: %10; }"
    ).arg(warn.bg, warn.fg, warn.border, info.bg, info.fg, info.border,
          danger.bg, danger.border, danger.fg)
     .arg(t.accentText, t.bgButton, t.borderDefault, t.textPrimary);

    qss += QStringLiteral(
        "QFrame#MidiBar { background-color: %1; border: 1px solid %2; border-radius: 5px; }"
        "QLabel#MidiStatusBadge { background-color: %3; color: %4; border: 1px solid %2; border-radius: 4px; padding: 2px 8px; font-size: 11px; font-weight: 600; }"
        "QLabel#MidiStatusBadge[connected=\"true\"] { background-color: %5; color: %6; border-color: %7; }"
    ).arg(t.bgSurface, t.borderDefault, t.bgButton, t.textMuted, ok.bg, ok.fg, ok.border);

    setStyleSheet(qss);
    refreshLogsArea();
}

void ShortcutsDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyStyle();
    }
}

void ShortcutsDialog::openDialog()
{
    refreshAll();
    installAppEventFilter();
    if (hotkeyManager_) {
        hotkeyManager_->setDialogLocateActive(true);
    }
    show();
    raise();
    activateWindow();
}

void ShortcutsDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    installAppEventFilter();
    if (hotkeyManager_) {
        hotkeyManager_->setDialogLocateActive(true);
    }
}

void ShortcutsDialog::hideEvent(QHideEvent *event)
{
    removeAppEventFilter();
    if (hotkeyManager_) {
        hotkeyManager_->setDialogLocateActive(false);
    }
    endAnyCapture();
    QDialog::hideEvent(event);
}

void ShortcutsDialog::closeEvent(QCloseEvent *event)
{
    removeAppEventFilter();
    if (hotkeyManager_) {
        hotkeyManager_->setDialogLocateActive(false);
    }
    endAnyCapture();
    QDialog::closeEvent(event);
}

void ShortcutsDialog::installAppEventFilter()
{
    if (!appFilterInstalled_ && qApp) {
        qApp->installEventFilter(this);
        appFilterInstalled_ = true;
    }
}

void ShortcutsDialog::removeAppEventFilter()
{
    if (appFilterInstalled_ && qApp) {
        qApp->removeEventFilter(this);
        appFilterInstalled_ = false;
    }
}

bool ShortcutsDialog::eventFilter(QObject *watched, QEvent *event)
{
    Q_UNUSED(watched);
    if (!event || !isVisible() || !isActiveWindow() || editorOpen_ || !hotkeyManager_ ||
        hotkeyManager_->isCapturingKey() || hotkeyManager_->isCapturingMidi() || isTextEntryFocusedInWidget()) {
        return QDialog::eventFilter(watched, event);
    }

    if (event->type() == QEvent::ShortcutOverride) {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        int key = 0;
        int mods = 0;
        if (HotkeyManager::normalizeKeyEvent(keyEvent, key, mods) &&
            !hotkeyManager_->findRuleIdsByKey(key, mods).empty()) {
            event->accept();
            return true;
        }
        return QDialog::eventFilter(watched, event);
    }

    if (event->type() != QEvent::KeyPress) {
        return QDialog::eventFilter(watched, event);
    }

    auto *keyEvent = static_cast<QKeyEvent *>(event);
    if (keyEvent->isAutoRepeat() || keyEvent->key() == Qt::Key_Escape) {
        return QDialog::eventFilter(watched, event);
    }

    int key = 0;
    int mods = 0;
    if (!HotkeyManager::normalizeKeyEvent(keyEvent, key, mods)) {
        return QDialog::eventFilter(watched, event);
    }

    const std::vector<QString> matches = hotkeyManager_->findRuleIdsByKey(key, mods);
    if (matches.empty()) {
        return QDialog::eventFilter(watched, event);
    }

    const quint64 combo = (static_cast<quint64>(static_cast<uint32_t>(mods)) << 32) |
                          static_cast<uint32_t>(key);
    if (combo == lastLocateCombo_) {
        lastLocateCycleIdx_ = (lastLocateCycleIdx_ + 1) % static_cast<int>(matches.size());
    } else {
        lastLocateCombo_ = combo;
        lastLocateCycleIdx_ = 0;
    }

    const QString targetId = matches[static_cast<size_t>(lastLocateCycleIdx_)];
    const QString keyText = HotkeyManager::formatKeyCombo(key, mods);
    const QString bannerNormal = i18n::trFmt(
        "Shortcuts.UI.LocatedBanner", keyText, lastLocateCycleIdx_ + 1, static_cast<int>(matches.size()));
    const QString bannerCleared = i18n::trFmt(
        "Shortcuts.UI.LocatedFilterCleared", keyText, lastLocateCycleIdx_ + 1, static_cast<int>(matches.size()));

    QPointer<ShortcutsDialog> guard(this);
    QTimer::singleShot(0, this, [guard, targetId, bannerNormal, bannerCleared]() {
        if (!guard) {
            return;
        }
        bool cleared = false;
        for (ShortcutRuleCardWidget *c : guard->ruleCards_) {
            if (c && c->ruleId() == targetId) {
                cleared = !c->isVisible();
                break;
            }
        }
        guard->locateAndRevealRule(targetId, cleared ? bannerCleared : bannerNormal);
    });

    keyEvent->accept();
    return true;
}

void ShortcutsDialog::locateAndRevealRule(const QString &ruleId, const QString &bannerText)
{
    if (ruleId.isEmpty()) {
        return;
    }

    ShortcutRuleCardWidget *foundCard = nullptr;
    for (ShortcutRuleCardWidget *c : ruleCards_) {
        if (c && c->ruleId() == ruleId) {
            foundCard = c;
            break;
        }
    }

    if (!foundCard || !foundCard->isVisible()) {
        if (activeScopeFilter_ != -1 || !activeCategoryFilter_.isEmpty() || !searchQuery_.isEmpty()) {
            activeScopeFilter_ = -1;
            activeCategoryFilter_.clear();
            searchQuery_.clear();
            if (scopeAllBtn_) {
                const QSignalBlocker b(scopeAllBtn_);
                scopeAllBtn_->setChecked(true);
            }
            if (categoryGroup_) {
                const auto btns = categoryGroup_->buttons();
                if (!btns.isEmpty()) {
                    const QSignalBlocker b(btns.first());
                    btns.first()->setChecked(true);
                }
            }
            if (searchEdit_) {
                const QSignalBlocker b(searchEdit_);
                searchEdit_->clear();
            }
            refreshCardsArea();
        }
    }

    showLocatedRule(ruleId, bannerText);
}

void ShortcutsDialog::clearLocatedHighlight()
{
    highlightedRuleId_.clear();
    for (ShortcutRuleCardWidget *c : ruleCards_) {
        if (c) {
            c->setLocatedHighlight(false);
        }
    }
}

void ShortcutsDialog::showLocatedRule(const QString &ruleId, const QString &bannerText)
{
    clearLocatedHighlight();
    highlightedRuleId_ = ruleId;

    for (ShortcutRuleCardWidget *c : ruleCards_) {
        if (c && c->ruleId() == ruleId) {
            c->setLocatedHighlight(true);
            if (cardsScrollArea_) {
                cardsScrollArea_->ensureWidgetVisible(c, 16, 40);
            }
            break;
        }
    }

    if (locateBanner_ && !bannerText.isEmpty()) {
        locateBanner_->setText(bannerText);
        locateBanner_->setVisible(true);
    }
    if (locateTimer_) {
        locateTimer_->start();
    }
}

void ShortcutsDialog::openRuleEditor(const QString &existingRuleId)
{
    if (!hotkeyManager_ || editorOpen_) {
        return;
    }

    const bool isNew = existingRuleId.isEmpty();
    ShortcutRule draft;
    if (isNew) {
        draft.enabled = true;
        draft.scope = (activeScopeFilter_ == static_cast<int>(ShortcutScope::Project))
            ? ShortcutScope::Project
            : ShortcutScope::Global;
        draft.actionKind = ShortcutActionKind::PreviewInput;
        draft.targetMode = ShortcutTargetMode::ByPosition;
        draft.targetIndex = 1;
    } else {
        draft = hotkeyManager_->ruleById(existingRuleId);
        if (draft.id.isEmpty()) {
            return;
        }
    }

    editorOpen_ = true;
    ShortcutRuleEditorDialog dlg(draft, isNew, hotkeyManager_.data(), inputManager_.data(), this);
    const int execResult = dlg.exec();
    editorOpen_ = false;
    endAnyCapture();

    if (execResult != QDialog::Accepted) {
        hotkeyManager_->refreshAllMidiFeedback(false);
        return;
    }

    const ShortcutRule edited = dlg.resultRule();
    if (isNew) {
        const QString newId = hotkeyManager_->addRule(edited);
        const QString banner = i18n::trFmt("Shortcuts.UI.CreatedBanner", hotkeyManager_->describeRuleAction(edited));
        QPointer<ShortcutsDialog> guard(this);
        QTimer::singleShot(0, this, [guard, newId, banner]() {
            if (guard) {
                guard->locateAndRevealRule(newId, banner);
            }
        });
    } else {
        hotkeyManager_->updateRule(edited);
        QPointer<ShortcutsDialog> guard(this);
        QTimer::singleShot(0, this, [guard, id = edited.id]() {
            if (guard) {
                guard->showLocatedRule(id, QString());
            }
        });
    }
}

void ShortcutsDialog::updateRuleDropTarget(ShortcutRuleCardWidget *dragged,
                                           const QPoint &globalPos,
                                           bool commitDrop)
{
    if (!dragged || !cardsContainer_ || ruleCards_.size() < 2) {
        if (dropIndicator_) {
            dropIndicator_->hide();
        }
        return;
    }

    if (!commitDrop && cardsScrollArea_ && cardsScrollArea_->viewport()) {
        const QPoint vpPos = cardsScrollArea_->viewport()->mapFromGlobal(globalPos);
        const int vpH = cardsScrollArea_->viewport()->height();
        constexpr int kEdgeMargin = 36;
        if (QScrollBar *vbar = cardsScrollArea_->verticalScrollBar()) {
            if (vpPos.y() < kEdgeMargin) {
                vbar->setValue(vbar->value() - 18);
            } else if (vpPos.y() > vpH - kEdgeMargin) {
                vbar->setValue(vbar->value() + 18);
            }
        }
    }

    const QPoint localPos = cardsContainer_->mapFromGlobal(globalPos);
    ShortcutRuleCardWidget *targetCard = nullptr;
    bool insertAfter = false;

    for (ShortcutRuleCardWidget *card : ruleCards_) {
        if (!card || !card->isVisible()) {
            continue;
        }
        const QRect g = card->geometry();
        if (localPos.y() <= g.bottom()) {
            targetCard = card;
            insertAfter = (localPos.y() >= g.center().y());
            break;
        }
    }
    if (!targetCard) {
        for (auto it = ruleCards_.rbegin(); it != ruleCards_.rend(); ++it) {
            if (*it && (*it)->isVisible()) {
                targetCard = *it;
                insertAfter = true;
                break;
            }
        }
    }

    if (!targetCard || targetCard == dragged) {
        if (dropIndicator_) {
            dropIndicator_->hide();
        }
        return;
    }

    int draggedIdx = -1;
    int targetIdx = -1;
    for (int i = 0; i < static_cast<int>(ruleCards_.size()); ++i) {
        if (ruleCards_[static_cast<size_t>(i)] == dragged) {
            draggedIdx = i;
        } else if (ruleCards_[static_cast<size_t>(i)] == targetCard) {
            targetIdx = i;
        }
    }
    if (draggedIdx >= 0 && targetIdx >= 0) {
        const int desiredIdx = insertAfter ? (targetIdx + 1) : targetIdx;
        if (desiredIdx == draggedIdx || desiredIdx == draggedIdx + 1) {
            if (dropIndicator_) {
                dropIndicator_->hide();
            }
            return;
        }
    }

    if (!commitDrop) {
        if (dropIndicator_) {
            const QRect g = targetCard->geometry();
            const int y = insertAfter ? (g.bottom() + 2) : std::max(0, g.top() - 4);
            dropIndicator_->setGeometry(g.x(), y, g.width(), 3);
            dropIndicator_->show();
            dropIndicator_->raise();
        }
        return;
    }

    if (dropIndicator_) {
        dropIndicator_->hide();
    }
    if (hotkeyManager_) {
        const QString draggedId = dragged->ruleId();
        const QString targetId = targetCard->ruleId();
        QTimer::singleShot(0, this, [this, draggedId, targetId, insertAfter]() {
            if (hotkeyManager_) {
                hotkeyManager_->moveRule(draggedId, targetId, insertAfter);
            }
        });
    }
}

void ShortcutsDialog::endAnyCapture()
{
    if (hotkeyManager_) {
        hotkeyManager_->setCapturingKey(false);
        hotkeyManager_->setCapturingMidi(false);
    }
}

void ShortcutsDialog::showForbiddenKeyWarning(const QString &keyText, const QString &reason)
{
    if (!warningBanner_) {
        return;
    }
    warningBanner_->setText(i18n::trFmt("Shortcuts.UI.ForbiddenWarning", keyText, reason));
    warningBanner_->setVisible(true);
    if (warningTimer_) {
        warningTimer_->start();
    }
}

void ShortcutsDialog::onShortcutsChanged()
{
    if (!hotkeyManager_) {
        return;
    }
    if (localEditInProgress_) {
        refreshHeader();
        refreshCardStatusesAndVisibility();
        return;
    }
    refreshAll();
}

void ShortcutsDialog::onLogsChanged()
{
    refreshLogsArea();
}

void ShortcutsDialog::onGlobalToggleClicked(bool checked)
{
    if (hotkeyManager_) {
        hotkeyManager_->setGlobalEnabled(checked);
    }
}

void ShortcutsDialog::onOnlySwitcherToggled(bool checked)
{
    if (hotkeyManager_) {
        hotkeyManager_->setOnlyInSwitcherMode(checked);
    }
}

void ShortcutsDialog::onAddShortcutClicked()
{
    openRuleEditor(QString());
}

void ShortcutsDialog::onClearScopeClicked(bool clearGlobal, bool clearProject, const QString &confirmTitle)
{
    Q_UNUSED(confirmTitle);
    if (!hotkeyManager_) {
        return;
    }
    const int countToRemove =
        (clearGlobal ? hotkeyManager_->countByScope(ShortcutScope::Global) : 0) +
        (clearProject ? hotkeyManager_->countByScope(ShortcutScope::Project) : 0);
    if (countToRemove <= 0) {
        return;
    }
    QString confirmMsg;
    if (clearGlobal && clearProject) {
        confirmMsg = i18n::trPluralFmt(
            countToRemove, "Shortcuts.Confirm.ClearAll.One", "Shortcuts.Confirm.ClearAll.Many", countToRemove);
    } else if (clearGlobal) {
        confirmMsg = i18n::trPluralFmt(
            countToRemove, "Shortcuts.Confirm.ClearGlobal.One", "Shortcuts.Confirm.ClearGlobal.Many", countToRemove);
    } else {
        confirmMsg = i18n::trPluralFmt(
            countToRemove, "Shortcuts.Confirm.ClearProject.One", "Shortcuts.Confirm.ClearProject.Many", countToRemove);
    }
    const auto res = QMessageBox::question(
        this,
        i18n::tr("Shortcuts.Clear.DialogTitle"),
        confirmMsg,
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (res == QMessageBox::Yes) {
        hotkeyManager_->clearRules(clearGlobal, clearProject);
    }
}

void ShortcutsDialog::onMidiDevicesChanged()
{
    refreshMidiBar();
}

void ShortcutsDialog::onMidiActivity(const QString &summary)
{
    if (midiActivityLabel_) {
        midiActivityLabel_->setText(i18n::trFmt("Shortcuts.MIDI.LastActivity", shortenText(summary, 42)));
    }
}

void ShortcutsDialog::onMidiInputReceived(const MidiMessage &message)
{
    if (!isVisible() || editorOpen_ || !hotkeyManager_) {
        return;
    }
    if (hotkeyManager_->isCapturingKey() || hotkeyManager_->isCapturingMidi()) {
        return;
    }

    const bool isContMsg = message.isContinuous();
    if (!message.pressed && !isContMsg) {
        return;
    }

    const std::vector<QString> matches = hotkeyManager_->findRuleIdsByMidi(
        message.type, message.channel, message.number, message.portId);
    if (matches.empty()) {
        return;
    }

    const int effNum = (message.type == MidiMessageType::PitchBend) ? 0 : message.number;
    const quint64 midiComboKey = (static_cast<quint64>(static_cast<uint32_t>(message.type)) << 16) |
                                 (static_cast<quint64>(static_cast<uint32_t>(message.channel)) << 8) |
                                 static_cast<uint32_t>(effNum);

    if (isContMsg && !message.pressed) {
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
        if (midiComboKey == lastLocateMidiKey_ && (nowMs - lastLocateContinuousMs_) < 500) {
            return;
        }
        lastLocateContinuousMs_ = nowMs;
    }

    if (midiComboKey == lastLocateMidiKey_ && !isContMsg) {
        lastLocateMidiCycleIdx_ = (lastLocateMidiCycleIdx_ + 1) % static_cast<int>(matches.size());
    } else if (midiComboKey != lastLocateMidiKey_) {
        lastLocateMidiKey_ = midiComboKey;
        lastLocateMidiCycleIdx_ = 0;
    }

    const QString targetId = matches[static_cast<size_t>(lastLocateMidiCycleIdx_)];
    const QString midiText = MidiController::formatMidiBinding(message.type, message.channel, message.number);
    const QString bannerNormal = i18n::trFmt(
        "Shortcuts.UI.LocatedBanner", midiText, lastLocateMidiCycleIdx_ + 1, static_cast<int>(matches.size()));
    const QString bannerCleared = i18n::trFmt(
        "Shortcuts.UI.LocatedFilterCleared", midiText, lastLocateMidiCycleIdx_ + 1, static_cast<int>(matches.size()));

    QPointer<ShortcutsDialog> guard(this);
    QTimer::singleShot(0, this, [guard, targetId, bannerNormal, bannerCleared]() {
        if (!guard) {
            return;
        }
        bool cleared = false;
        for (ShortcutRuleCardWidget *c : guard->ruleCards_) {
            if (c && c->ruleId() == targetId) {
                cleared = !c->isVisible();
                break;
            }
        }
        guard->locateAndRevealRule(targetId, cleared ? bannerCleared : bannerNormal);
    });
}

void ShortcutsDialog::refreshMidiBar()
{
    MidiController *midiCtrl = hotkeyManager_ ? hotkeyManager_->midiController() : nullptr;
    if (midiCtrl && !midiCtrl->isMidiAllowedByLicense()) {
        if (midiStatusBadge_) {
            midiStatusBadge_->setText(i18n::tr("License.MidiProBadge"));
            midiStatusBadge_->setToolTip(i18n::tr("License.ProLock.Midi"));
            midiStatusBadge_->setProperty("connected", false);
            ThemeStyle::repolish(midiStatusBadge_);
        }
        if (midiDefaultOutCombo_) {
            midiDefaultOutCombo_->setEnabled(false);
            midiDefaultOutCombo_->setToolTip(i18n::tr("License.ProLock.Midi"));
        }
        if (midiActivityLabel_) {
            midiActivityLabel_->setText(i18n::tr("License.ProLock.Midi"));
        }
        return;
    }
    if (!midiCtrl || !midiCtrl->isBackendAvailable()) {
        if (midiStatusBadge_) {
            midiStatusBadge_->setText(i18n::tr("Shortcuts.MIDI.StatusUnavailable"));
            midiStatusBadge_->setProperty("connected", false);
            ThemeStyle::repolish(midiStatusBadge_);
        }
        if (midiDefaultOutCombo_) {
            midiDefaultOutCombo_->setEnabled(false);
        }
        return;
    }

    const int inCount = midiCtrl->connectedInputCount();
    const int outCount = midiCtrl->connectedOutputCount();
    const bool anyConnected = (inCount > 0 || outCount > 0);
    if (midiStatusBadge_) {
        midiStatusBadge_->setText(anyConnected
            ? i18n::trFmt("Shortcuts.MIDI.StatusConnected", inCount, outCount)
            : i18n::tr("Shortcuts.MIDI.StatusDisconnected"));
        midiStatusBadge_->setProperty("connected", anyConnected);
        ThemeStyle::repolish(midiStatusBadge_);
    }

    if (midiDefaultOutCombo_) {
        refreshingMidiCombo_ = true;
        const QSignalBlocker b(midiDefaultOutCombo_);
        const QString currentDefault = midiCtrl->defaultOutputPort();
        midiDefaultOutCombo_->setEnabled(true);
        midiDefaultOutCombo_->clear();
        midiDefaultOutCombo_->addItem(i18n::tr("Shortcuts.MIDI.DefaultOutputAuto"), QString());
        for (const MidiPortInfo &p : midiCtrl->outputPorts()) {
            midiDefaultOutCombo_->addItem(p.displayName, p.id);
        }
        if (!currentDefault.isEmpty() && midiDefaultOutCombo_->findData(currentDefault) < 0) {
            midiDefaultOutCombo_->addItem(
                QStringLiteral("%1 (%2)").arg(currentDefault, i18n::tr("Common.Offline")),
                currentDefault);
        }
        const int idx = midiDefaultOutCombo_->findData(currentDefault);
        if (idx >= 0) {
            midiDefaultOutCombo_->setCurrentIndex(idx);
        }
        refreshingMidiCombo_ = false;
    }
}

void ShortcutsDialog::refreshAll()
{
    refreshHeader();
    refreshMidiBar();
    refreshCardsArea();
    refreshLogsArea();
}

void ShortcutsDialog::refreshHeader()
{
    if (!hotkeyManager_) {
        return;
    }

    const bool globalOn = hotkeyManager_->globalEnabled();
    {
        const QSignalBlocker blocker(globalToggleBtn_);
        globalToggleBtn_->setChecked(globalOn);
        globalToggleBtn_->setText(globalOn ? i18n::tr("Shortcuts.UI.GlobalActive") : i18n::tr("Shortcuts.UI.GlobalPaused"));
    }

    {
        const QSignalBlocker blocker(onlySwitcherCheck_);
        onlySwitcherCheck_->setChecked(hotkeyManager_->onlyInSwitcherMode());
    }

    const int globalTotal = hotkeyManager_->countByScope(ShortcutScope::Global);
    const int projectTotal = hotkeyManager_->countByScope(ShortcutScope::Project);
    const int allTotal = static_cast<int>(hotkeyManager_->rules().size());
    const QString projectName = shortenText(HotkeyManager::currentProjectName(), 22);

    if (scopeAllBtn_) {
        scopeAllBtn_->setText(i18n::trFmt("Shortcuts.UI.ScopeAllCount", allTotal));
    }
    if (scopeGlobalBtn_) {
        scopeGlobalBtn_->setText(i18n::trFmt("Shortcuts.UI.ScopeGlobalCount", globalTotal));
    }
    if (scopeProjectBtn_) {
        scopeProjectBtn_->setText(i18n::trFmt("Shortcuts.UI.ScopeProjectNamedCount", projectName, projectTotal));
    }

    const int activeCount = hotkeyManager_->activeEnabledRuleCount();
    const int conflicts = hotkeyManager_->conflictCount();
    const bool hasConflicts = (conflicts > 0);
    if (summaryLabel_->property("hasConflicts").toBool() != hasConflicts) {
        summaryLabel_->setProperty("hasConflicts", hasConflicts);
        ThemeStyle::repolish(summaryLabel_);
    }
    const QString activePart = i18n::trPluralFmt(
        activeCount, "Shortcuts.UI.ActiveCount.One", "Shortcuts.UI.ActiveCount.Many", activeCount);
    const QString conflictPart = i18n::trPluralFmt(
        conflicts, "Shortcuts.UI.ConflictCount.One", "Shortcuts.UI.ConflictCount.Many", conflicts);
    summaryLabel_->setText(i18n::trFmt("Shortcuts.UI.SummaryPair", activePart, conflictPart));
}

void ShortcutsDialog::refreshCardStatusesAndVisibility()
{
    int visibleCount = 0;
    for (ShortcutRuleCardWidget *c : ruleCards_) {
        if (!c) {
            continue;
        }
        c->syncDynamicStatus();
        const bool vis = c->matchesFilter(activeScopeFilter_, activeCategoryFilter_, searchQuery_);
        c->setVisible(vis);
        if (vis) {
            c->setAltRow((visibleCount % 2) == 1);
            ++visibleCount;
        }
    }
    if (emptyLabel_) {
        emptyLabel_->setVisible(visibleCount == 0);
    }
}

void ShortcutsDialog::refreshCardsArea()
{
    if (!hotkeyManager_ || !cardsLayout_) {
        return;
    }

    endAnyCapture();

    for (ShortcutRuleCardWidget *c : ruleCards_) {
        cardsLayout_->removeWidget(c);
        c->hide();
        c->deleteLater();
    }
    ruleCards_.clear();

    const std::vector<ShortcutRule> &allRules = hotkeyManager_->rules();
    int shown = 0;

    for (const ShortcutRule &r : allRules) {
        ShortcutRuleCardWidget::Callbacks cb;
        cb.onQuickToggle = [this](const ShortcutRule &edited) {
            if (!hotkeyManager_) {
                return;
            }
            localEditInProgress_ = true;
            hotkeyManager_->updateRule(edited);
            localEditInProgress_ = false;
            refreshHeader();
            refreshCardStatusesAndVisibility();
        };
        cb.onEdit = [this](const QString &id) {
            openRuleEditor(id);
        };
        cb.onTest = [this](const QString &id) {
            if (hotkeyManager_) {
                hotkeyManager_->testRuleNow(id);
            }
        };
        cb.onDelete = [this](const QString &id) {
            if (hotkeyManager_) {
                hotkeyManager_->removeRule(id);
            }
        };
        cb.onDragStarted = [this](ShortcutRuleCardWidget *) {
            if (dropIndicator_) {
                dropIndicator_->hide();
            }
        };
        cb.onDragMoved = [this](ShortcutRuleCardWidget *dragged, const QPoint &globalPos) {
            updateRuleDropTarget(dragged, globalPos, false);
        };
        cb.onDragFinished = [this](ShortcutRuleCardWidget *dragged, const QPoint &globalPos) {
            updateRuleDropTarget(dragged, globalPos, true);
        };

        auto *card = new ShortcutRuleCardWidget(r, hotkeyManager_.data(), std::move(cb), cardsContainer_);
        card->setLocatedHighlight(!highlightedRuleId_.isEmpty() && r.id == highlightedRuleId_);
        const bool vis = card->matchesFilter(activeScopeFilter_, activeCategoryFilter_, searchQuery_);
        card->setVisible(vis);
        if (vis) {
            card->setAltRow((shown % 2) == 1);
            ++shown;
        }
        cardsLayout_->insertWidget(static_cast<int>(ruleCards_.size()), card);
        ruleCards_.push_back(card);
    }

    emptyLabel_->setVisible(shown == 0);
}

void ShortcutsDialog::refreshLogsArea()
{
    if (!logList_ || !hotkeyManager_) {
        return;
    }
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    logList_->clear();
    for (const auto &entry : hotkeyManager_->recentLogs()) {
        const QString line = QStringLiteral("[%1] %2  |  %3")
                                 .arg(entry.timestampText, entry.keyText, entry.actionSummary);
        auto *item = new QListWidgetItem(line, logList_);
        item->setForeground(t.logInfoColor);
    }
}
