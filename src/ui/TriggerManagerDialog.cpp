#include "ui/TriggerManagerDialog.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/InputLayerManager.hpp"
#include "core/InputManager.hpp"
#include "core/MultistreamManager.hpp"
#include "core/PlaylistController.hpp"
#include "core/VerticalProgramManager.hpp"
#include "core/VideoOutputManager.hpp"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMouseEvent>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
#include <QSplitter>
#include <QStandardItemModel>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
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

QString shortenLabel(const QString &text, int maxLen = 28)
{
    if (text.size() <= maxLen) {
        return text;
    }
    return text.left(maxLen - 3) + QStringLiteral("...");
}

QStringList collectAllInputNames(InputManager *inputMgr)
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

bool isSourcePlaylistInput(InputManager *inputMgr, const QString &sceneName)
{
    if (!inputMgr || sceneName.isEmpty()) {
        return false;
    }
    if (PlaylistController *pl = inputMgr->playlistController()) {
        if (pl->isPlaylistScene(sceneName)) {
            return true;
        }
    }
    for (const auto &entry : inputMgr->cachedEntries()) {
        if (entry.name == sceneName && entry.isPlaylist) {
            return true;
        }
    }
    return false;
}

QStringList collectPlaylistInputNames(InputManager *inputMgr)
{
    QStringList names;
    if (!inputMgr) {
        return names;
    }
    PlaylistController *pl = inputMgr->playlistController();
    for (const auto &entry : inputMgr->cachedEntries()) {
        if (entry.isPlaylist || (pl && pl->isPlaylistScene(entry.name))) {
            names.append(entry.name);
        }
    }
    return names;
}

bool isPlaylistOnlyAction(TriggerActionKind action)
{
    return action == TriggerActionKind::PlaylistNextItem ||
           action == TriggerActionKind::PlaylistPrevItem ||
           action == TriggerActionKind::PlaylistJumpToItem;
}

bool isPlaylistOnlyCondition(TriggerConditionKind cond)
{
    return cond == TriggerConditionKind::IfPlaylistPlaying ||
           cond == TriggerConditionKind::IfPlaylistStopped;
}

struct TriggerActionCategoryGroup {
    const char *headerKey;
    std::vector<TriggerActionKind> actions;
};

const std::vector<TriggerActionCategoryGroup> &categorizedTriggerActions()
{
    static const std::vector<TriggerActionCategoryGroup> groups = {
        { "Triggers.Cat.Transitions", {
            TriggerActionKind::CutToTarget,
            TriggerActionKind::FadeToTarget,
            TriggerActionKind::MergeToTarget,
            TriggerActionKind::ReturnToPreviousPgmCut,
            TriggerActionKind::ReturnToPreviousPgmFade,
            TriggerActionKind::SendToPreview,
            TriggerActionKind::QuickPlayInput,
        }},
        { "Triggers.Cat.Dsk", {
            TriggerActionKind::DskOnAir,
            TriggerActionKind::DskOffAir,
            TriggerActionKind::DskToggle,
            TriggerActionKind::DskClearAll,
            TriggerActionKind::DskAssignInput,
        }},
        { "Triggers.Cat.Audio", {
            TriggerActionKind::AudioMuteInput,
            TriggerActionKind::AudioUnmuteInput,
            TriggerActionKind::AudioToggleMuteInput,
            TriggerActionKind::AudioVolumeFadeInput,
            TriggerActionKind::AudioBusMute,
            TriggerActionKind::AudioRouteInputToBus,
            TriggerActionKind::AudioSetAfv,
        }},
        { "Triggers.Cat.Media", {
            TriggerActionKind::MediaPlay,
            TriggerActionKind::MediaPause,
            TriggerActionKind::MediaRestart,
            TriggerActionKind::MediaCueFirstFrame,
            TriggerActionKind::MediaSetLoop,
        }},
        { "Triggers.Cat.Playlist", {
            TriggerActionKind::PlaylistNextItem,
            TriggerActionKind::PlaylistPrevItem,
            TriggerActionKind::PlaylistJumpToItem,
        }},
        { "Triggers.Cat.Layers", {
            TriggerActionKind::LayerSetVisible,
            TriggerActionKind::LayerSetSource,
        }},
        { "Triggers.Cat.VideoOutputs", {
            TriggerActionKind::VideoOutputSetSource,
            TriggerActionKind::VideoOutputSetDsk,
        }},
        { "Triggers.Cat.Triggers", {
            TriggerActionKind::TriggerSetInputEnabled,
            TriggerActionKind::TriggerResetInputCounts,
        }},
        { "Triggers.Cat.Obs", {
            TriggerActionKind::ObsSetRecording,
            TriggerActionKind::ObsSetStreaming,
            TriggerActionKind::MultistreamStartAll,
            TriggerActionKind::MultistreamStopAll,
            TriggerActionKind::MultistreamSetTarget,
        }},
        { "Triggers.Cat.Vertical", {
            TriggerActionKind::VerticalSetRecording,
            TriggerActionKind::VerticalSetOverlay,
            TriggerActionKind::VerticalSetFraming,
            TriggerActionKind::VerticalSetSourceMode,
        }},
    };
    return groups;
}

void populateCategorizedTriggerActionCombo(QComboBox *combo)
{
    if (!combo) {
        return;
    }
    const ThemeStyle::Tokens initTokens = ThemeStyle::tokens();
    auto *actionModel = new QStandardItemModel(combo);
    QFont headerFont = combo->font();
    headerFont.setBold(true);
    for (const TriggerActionCategoryGroup &group : categorizedTriggerActions()) {
        auto *hdrItem = new QStandardItem(
            QStringLiteral("— %1 —").arg(i18n::tr(group.headerKey).toUpper()));
        hdrItem->setFlags(Qt::NoItemFlags);
        hdrItem->setData(QVariant(), Qt::UserRole);
        hdrItem->setFont(headerFont);
        hdrItem->setForeground(initTokens.comboHeaderFgColor);
        hdrItem->setBackground(initTokens.comboHeaderBgColor);
        actionModel->appendRow(hdrItem);

        for (TriggerActionKind ak : group.actions) {
            auto *actItem = new QStandardItem(TriggerManager::actionDisplayName(ak));
            actItem->setData(static_cast<int>(ak), Qt::UserRole);
            actionModel->appendRow(actItem);
        }
    }
    combo->setModel(actionModel);
}

OBSWeakSource findSceneWeakByName(const QString &name)
{
    if (name.isEmpty()) {
        return {};
    }
    const QByteArray utf8 = name.toUtf8();
    OBSSourceAutoRelease src = obs_get_source_by_name(utf8.constData());
    return src ? OBSGetWeakRef(src.Get()) : OBSWeakSource();
}

void setComboData(QComboBox *combo, int value)
{
    if (!combo) {
        return;
    }
    const int idx = combo->findData(value);
    if (idx >= 0) {
        combo->setCurrentIndex(idx);
    }
}

void setComboStringData(QComboBox *combo, const QString &value)
{
    if (!combo) {
        return;
    }
    const int idx = combo->findData(value);
    if (idx >= 0) {
        combo->setCurrentIndex(idx);
    }
}

QString eventCategoryId(TriggerEventKind kind)
{
    switch (kind) {
    case TriggerEventKind::OnPreviewIn:
    case TriggerEventKind::OnPreviewOut:
        return QStringLiteral("pvw");
    case TriggerEventKind::OnMediaEnded:
    case TriggerEventKind::OnMediaTimeRemaining:
    case TriggerEventKind::OnMediaTimestamp:
    case TriggerEventKind::OnPlaylistCompleted:
        return QStringLiteral("media");
    case TriggerEventKind::OnAudioAboveDb:
    case TriggerEventKind::OnAudioBelowDb:
        return QStringLiteral("audio");
    case TriggerEventKind::OnProgramIn:
    case TriggerEventKind::OnTransitionIn:
    case TriggerEventKind::OnProgramOut:
    case TriggerEventKind::OnTransitionOut:
    case TriggerEventKind::OnProgramDuration:
    default:
        return QStringLiteral("pgm");
    }
}

QString formatDurationCompact(int ms)
{
    if (ms < 1000) {
        return QStringLiteral("%1ms").arg(std::max(0, ms));
    }
    if (ms < 60000 && (ms % 1000) != 0) {
        return QString::number(static_cast<double>(ms) / 1000.0, 'f', 1) + i18n::tr("Common.SecondsSuffix");
    }
    if (ms >= 60000) {
        return TriggerManager::formatSecondsText(ms);
    }
    return QString::number(ms / 1000) + i18n::tr("Common.SecondsSuffix");
}

QString resolveTargetDisplay(const QString &sceneName, bool allowPreview)
{
    if (sceneName.isEmpty() && allowPreview) {
        return i18n::tr("Triggers.UI.CurrentPreview");
    }
    if (sceneName == QLatin1String(TriggerManager::kSelfSceneToken)) {
        return i18n::tr("Triggers.UI.ThisInput");
    }
    return sceneName;
}

QString actionModeDisplayName(TriggerActionKind kind, int mode)
{
    if (kind == TriggerActionKind::AudioBusMute) {
        if (mode == 1) {
            return i18n::tr("Triggers.UI.Op.MuteBus");
        }
        return i18n::tr(mode == 0 ? "Triggers.UI.Op.UnmuteBus" : "Triggers.UI.Op.ToggleMute");
    }
    if (kind == TriggerActionKind::TriggerSetInputEnabled) {
        if (mode == 1) {
            return i18n::tr("Triggers.UI.Op.EnableTriggers");
        }
        return i18n::tr(mode == 0 ? "Triggers.UI.Op.PauseTriggers" : "Triggers.UI.Op.ToggleState");
    }
    if (kind == TriggerActionKind::LayerSetVisible) {
        if (mode == 1) {
            return i18n::tr("Triggers.UI.Op.ShowLayer");
        }
        return i18n::tr(mode == 0 ? "Triggers.UI.Op.HideLayer" : "Common.Toggle");
    }
    if (kind == TriggerActionKind::ObsSetRecording ||
        kind == TriggerActionKind::ObsSetStreaming ||
        kind == TriggerActionKind::MultistreamSetTarget ||
        kind == TriggerActionKind::VerticalSetRecording) {
        if (mode == 1) {
            return i18n::tr("Common.Start");
        }
        return i18n::tr(mode == 0 ? "Common.Stop" : "Common.Toggle");
    }
    if (mode == 1) {
        return i18n::tr("Common.Enable");
    }
    return i18n::tr(mode == 0 ? "Common.Disable" : "Common.Toggle");
}

QString formatEventSummary(const TriggerRule &r, InputManager *inputMgr)
{
    QString text = TriggerManager::eventDisplayName(r.eventKind);
    QStringList extras;

    PlaylistController *pl = inputMgr ? inputMgr->playlistController() : nullptr;
    if (pl && pl->isPlaylistScene(r.sourceSceneName) &&
        TriggerManager::eventUsesPlaylistScope(r.eventKind)) {
        if (r.playlistScope == PlaylistTriggerScope::SpecificItem) {
            QString itemName = r.playlistItemName;
            if (itemName.isEmpty() && !r.playlistItemId.isEmpty()) {
                const PlaylistSnapshot snap = pl->snapshot(r.sourceSceneName);
                for (const PlaylistItem &it : snap.items) {
                    if (it.id == r.playlistItemId) {
                        itemName = it.displayName;
                        break;
                    }
                }
            }
            extras << (itemName.isEmpty()
                           ? i18n::tr("Triggers.UI.PlaylistSpecificItem")
                           : shortenLabel(itemName, 20));
        } else if (r.playlistScope == PlaylistTriggerScope::LastItemOnly) {
            extras << i18n::tr("Triggers.UI.PlaylistLastItem");
        }
    }

    if (TriggerManager::eventUsesTimeParam(r.eventKind)) {
        extras << formatDurationCompact(r.timeParamMs);
    }

    if (TriggerManager::eventUsesAudioParams(r.eventKind)) {
        extras << QStringLiteral("%1%2 / %3ms")
                      .arg(r.audioThresholdDb, 0, 'f', 1)
                      .arg(i18n::tr("Common.DbSuffix"))
                      .arg(r.audioHoldMs);
    }

    if (!extras.isEmpty()) {
        text += QStringLiteral(" (%1)").arg(extras.join(QStringLiteral(", ")));
    }
    return text;
}

void formatActionSummary(const TriggerRule &r,
                         TriggerManager *triggerMgr,
                         InputManager *inputMgr,
                         QString &titleOut,
                         QString &detailOut)
{
    titleOut = TriggerManager::actionDisplayName(r.actionKind);

    bool allowPreview = false;
    const bool usesTarget = TriggerManager::actionUsesTargetInput(r.actionKind, &allowPreview);
    const QString targetText = shortenLabel(resolveTargetDisplay(r.targetSceneName, allowPreview), 24);
    const QString modeText = TriggerManager::actionUsesModeToggle(r.actionKind)
        ? actionModeDisplayName(r.actionKind, r.actionMode)
        : QString();

    QStringList parts;
    switch (r.actionKind) {
    case TriggerActionKind::FadeToTarget:
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        parts << QStringLiteral("%1ms").arg(r.actionDurationMs);
        break;

    case TriggerActionKind::ReturnToPreviousPgmFade:
        parts << QStringLiteral("%1ms").arg(r.actionDurationMs);
        break;

    case TriggerActionKind::ReturnToPreviousPgmCut:
    case TriggerActionKind::DskClearAll:
        break;

    case TriggerActionKind::DskOnAir:
    case TriggerActionKind::DskOffAir:
    case TriggerActionKind::DskToggle:
        parts << i18n::trFmt("Common.DskN", r.actionSlot + 1);
        break;

    case TriggerActionKind::DskAssignInput:
        parts << i18n::trFmt("Common.DskN", r.actionSlot + 1);
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        break;

    case TriggerActionKind::AudioVolumeFadeInput:
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        parts << QStringLiteral("%1%2 (%3ms)")
                     .arg(r.actionValueDb, 0, 'f', 1)
                     .arg(i18n::tr("Common.DbSuffix"))
                     .arg(r.actionDurationMs);
        break;

    case TriggerActionKind::AudioBusMute:
        parts << AudioBusManager::busFullLabel(r.actionSlot) << modeText;
        break;

    case TriggerActionKind::AudioRouteInputToBus:
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        parts << AudioBusManager::busFullLabel(r.actionSlot) << modeText;
        break;

    case TriggerActionKind::LayerSetVisible:
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        parts << i18n::trFmt("Common.LayerN", r.actionSlot + 1) << modeText;
        break;

    case TriggerActionKind::LayerSetSource: {
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        parts << i18n::trFmt("Common.LayerN", r.actionSlot + 1);
        parts << (r.actionSecondaryName.isEmpty()
                      ? i18n::tr("Triggers.UI.EmptyRemoveOption")
                      : shortenLabel(r.actionSecondaryName, 20));
        break;
    }

    case TriggerActionKind::PlaylistJumpToItem: {
        if (!targetText.isEmpty()) {
            parts << targetText;
        }
        QString itemDesc = i18n::trFmt("Triggers.UI.PlaylistItemShort", r.actionSlot + 1);
        const QString resolvedScene = (r.targetSceneName == QLatin1String(TriggerManager::kSelfSceneToken))
            ? r.sourceSceneName
            : r.targetSceneName;
        PlaylistController *pl = inputMgr ? inputMgr->playlistController() : nullptr;
        if (pl && pl->isPlaylistScene(resolvedScene)) {
            const PlaylistSnapshot snap = pl->snapshot(resolvedScene);
            if (r.actionSlot >= 0 && r.actionSlot < static_cast<int>(snap.items.size())) {
                itemDesc = i18n::trFmt("Triggers.UI.PlaylistItemChoice",
                                       r.actionSlot + 1,
                                       shortenLabel(snap.items[static_cast<size_t>(r.actionSlot)].displayName, 18));
            }
        }
        parts << itemDesc;
        break;
    }

    case TriggerActionKind::VideoOutputSetSource: {
        VideoOutputManager *vo = triggerMgr ? triggerMgr->videoOutputManager() : nullptr;
        const int resolvedSlot = vo ? vo->resolveSlotIndex(r.actionSlot) : r.actionSlot;
        const QString outLabel = vo
            ? vo->slotDisplayLabel(resolvedSlot)
            : (VideoOutputManager::isVirtualCamSlot(resolvedSlot)
                   ? i18n::tr("VideoOutputs.VirtualCamera")
                   : i18n::trFmt("Common.OutputN", resolvedSlot + 1));
        parts << outLabel;
        const auto srcKind = static_cast<VideoOutputSourceKind>(r.actionSubSlot);
        if (srcKind == VideoOutputSourceKind::Program) {
            parts << i18n::tr("Common.ProgramShort");
        } else if (srcKind == VideoOutputSourceKind::Preview) {
            parts << i18n::tr("Common.Preview");
        } else if (srcKind == VideoOutputSourceKind::MultiView) {
            parts << i18n::tr("Common.MultiView");
        } else if (srcKind == VideoOutputSourceKind::VerticalProgram) {
            parts << i18n::tr("Common.VerticalProgram");
        } else {
            parts << (targetText.isEmpty() ? i18n::tr("Common.SpecificInput") : targetText);
        }
        break;
    }

    case TriggerActionKind::VideoOutputSetDsk: {
        VideoOutputManager *vo = triggerMgr ? triggerMgr->videoOutputManager() : nullptr;
        const int resolvedSlot = vo ? vo->resolveSlotIndex(r.actionSlot) : r.actionSlot;
        const QString outLabel = vo
            ? vo->slotDisplayLabel(resolvedSlot)
            : (VideoOutputManager::isVirtualCamSlot(resolvedSlot)
                   ? i18n::tr("VideoOutputs.VirtualCamera")
                   : i18n::trFmt("Common.OutputN", resolvedSlot + 1));
        parts << outLabel
              << i18n::trFmt("Common.DskN", r.actionSubSlot + 1)
              << modeText;
        break;
    }

    case TriggerActionKind::ObsSetRecording:
    case TriggerActionKind::ObsSetStreaming:
    case TriggerActionKind::VerticalSetRecording:
    case TriggerActionKind::VerticalSetOverlay:
        parts << modeText;
        break;

    case TriggerActionKind::VerticalSetFraming: {
        const auto fm = static_cast<VerticalFramingMode>(r.actionSubSlot);
        const char *modeKey = (fm == VerticalFramingMode::FitBlur)
            ? "Vertical.Framing.FitBlur"
            : (fm == VerticalFramingMode::FitSolid ? "Vertical.Framing.FitSolid" : "Vertical.Framing.CropFill");
        parts << i18n::tr(modeKey);
        break;
    }

    case TriggerActionKind::VerticalSetSourceMode: {
        const auto sm = static_cast<VerticalSourceMode>(r.actionSubSlot);
        if (sm == VerticalSourceMode::FixedInput) {
            parts << i18n::tr("Vertical.Source.FixedInput");
            if (!targetText.isEmpty()) {
                parts << targetText;
            }
        } else {
            parts << i18n::tr("Vertical.Source.FollowPgm");
        }
        break;
    }

    case TriggerActionKind::MultistreamStartAll:
    case TriggerActionKind::MultistreamStopAll:
        break;

    case TriggerActionKind::MultistreamSetTarget: {
        MultistreamManager *ms = triggerMgr ? triggerMgr->multistreamManager() : nullptr;
        const int idx = std::clamp(r.actionSlot, 0, MultistreamManager::kMaxTargets - 1);
        const QString targetLabel = (ms && ms->isValidTargetIndex(idx))
            ? ms->targetDisplayLabel(idx)
            : i18n::trFmt("Common.MultistreamTargetN", idx + 1);
        parts << targetLabel << modeText;
        break;
    }

    default:
        if (usesTarget && !targetText.isEmpty()) {
            parts << targetText;
        }
        if (!modeText.isEmpty()) {
            parts << modeText;
        }
        break;
    }

    detailOut = parts.join(QStringLiteral(" • "));
}

std::vector<TriggerConditionItem> normalizedConditionsForRule(const TriggerRule &r)
{
    std::vector<TriggerConditionItem> list = r.conditions;
    if (list.empty() && r.conditionKind != TriggerConditionKind::None) {
        TriggerConditionItem migrated;
        migrated.joinOp = TriggerConditionJoin::And;
        migrated.kind = r.conditionKind;
        migrated.sceneName = r.conditionSceneName;
        migrated.slot = r.conditionSlot;
        list.push_back(std::move(migrated));
    }
    return list;
}

QString formatConditionsTooltip(const TriggerRule &r)
{
    const std::vector<TriggerConditionItem> list = normalizedConditionsForRule(r);
    if (list.empty()) {
        return {};
    }

    struct CondBlock {
        size_t start = 0;
        size_t end = 0;
    };
    std::vector<CondBlock> blocks;
    for (size_t i = 0; i < list.size();) {
        size_t j = i + 1;
        while (j < list.size() && list[j].joinOp == TriggerConditionJoin::And) {
            ++j;
        }
        blocks.push_back({i, j});
        i = j;
    }

    QStringList lines;
    for (size_t b = 0; b < blocks.size(); ++b) {
        if (b > 0) {
            lines << QStringLiteral("── %1 ──").arg(i18n::tr("Triggers.Cond.JoinOr"));
        }
        if (blocks.size() > 1) {
            lines << QStringLiteral("[%1]").arg(
                i18n::trFmt("Triggers.Cond.BlockShort", static_cast<int>(b + 1)));
        }
        for (size_t i = blocks[b].start; i < blocks[b].end; ++i) {
            const TriggerConditionItem &cond = list[i];
            QString prefix = (i == blocks[b].start)
                ? QStringLiteral("  • ")
                : QStringLiteral("  %1 ").arg(i18n::tr("Triggers.Cond.JoinAnd"));
            QString line = prefix + TriggerManager::conditionDisplayName(cond.kind);
            if (TriggerManager::conditionNeedsScene(cond.kind)) {
                const QString sceneDisp = resolveTargetDisplay(cond.sceneName, false);
                if (!sceneDisp.isEmpty()) {
                    line += QStringLiteral(" (%1)").arg(sceneDisp);
                }
            }
            if (TriggerManager::conditionNeedsDskSlot(cond.kind)) {
                line += QStringLiteral(" (%1)").arg(i18n::trFmt("Common.DskN", cond.slot + 1));
            }
            lines << line;
        }
    }
    return lines.join(QLatin1Char('\n'));
}

void applyCounterBadgeState(QLabel *badge, const TriggerRule &rule)
{
    if (!badge) {
        return;
    }
    QString tone;
    if (rule.maxActivations <= 0) {
        badge->setText(i18n::trFmt("Triggers.UI.Badge.Unlimited", rule.activationCount));
        tone = QStringLiteral("info");
    } else if (rule.isExhausted()) {
        badge->setText(i18n::trFmt("Triggers.UI.Badge.Done", rule.activationCount, rule.maxActivations));
        tone = QStringLiteral("warning");
    } else {
        badge->setText(i18n::trFmt("Triggers.UI.Badge.Armed", rule.activationCount, rule.maxActivations));
        tone = QStringLiteral("success");
    }
    if (badge->property("badgeTone").toString() != tone) {
        badge->setProperty("badgeTone", tone);
        ThemeStyle::repolish(badge);
    }
}

class TriggerRuleEditorDialog final : public QDialog {
public:
    TriggerRuleEditorDialog(const TriggerRule &initialRule,
                            bool isNewRule,
                            TriggerManager *triggerManager,
                            InputManager *inputManager,
                            QWidget *parent = nullptr)
        : QDialog(parent),
          rule_(initialRule),
          isNewRule_(isNewRule),
          triggerManager_(triggerManager),
          inputManager_(inputManager)
    {
        setWindowTitle(i18n::tr(isNewRule_ ? "Triggers.Editor.TitleNew" : "Triggers.Editor.TitleEdit"));
        ThemeStyle::applyAppIcon(this);
        setModal(true);
        resize(800, 660);
        setMinimumSize(680, 540);

        setupUi();
        applyStyle();
        ThemeStyle::connectThemeChanged(this, [this]() { applyStyle(); });
        loadRuleToUi();
    }

    const TriggerRule &resultRule() const { return rule_; }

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

private:
    static constexpr int kLimitModeCustom = -1;

    struct ConditionRowWidgets {
        QWidget *rowWidget = nullptr;
        QComboBox *kindCombo = nullptr;
        QComboBox *sceneCombo = nullptr;
        QComboBox *slotCombo = nullptr;
        QPushButton *removeBtn = nullptr;
    };

    void setupUi()
    {
        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        // Seção 1: Origem & Limite de Execução
        auto *secSource = new QFrame(this);
        secSource->setObjectName(QStringLiteral("EditorSection"));
        auto *srcLay = new QVBoxLayout(secSource);
        srcLay->setContentsMargins(12, 10, 12, 10);
        srcLay->setSpacing(8);

        auto *srcTitle = new QLabel(i18n::tr("Triggers.Editor.SectionSource"), secSource);
        srcTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        srcLay->addWidget(srcTitle);

        auto *srcRow = new QHBoxLayout();
        srcRow->setSpacing(8);

        enabledCheck_ = new QCheckBox(i18n::tr("Common.Active"), secSource);
        connect(enabledCheck_, &QCheckBox::toggled, secSource, [this](bool checked) {
            if (!syncing_) {
                rule_.enabled = checked;
            }
        });
        srcRow->addWidget(enabledCheck_);

        srcRow->addSpacing(6);

        auto *srcLabel = new QLabel(i18n::tr("Triggers.UI.InputLabel"), secSource);
        srcLabel->setObjectName(QStringLiteral("MutedLabel"));
        srcRow->addWidget(srcLabel);

        sourceCombo_ = new QComboBox(secSource);
        sourceCombo_->setMinimumWidth(180);
        sourceCombo_->setMaximumWidth(250);
        configureBoundedComboPopup(sourceCombo_);
        connect(sourceCombo_, &QComboBox::currentIndexChanged, secSource, [this]() {
            if (syncing_) {
                return;
            }
            rule_.sourceSceneName = sourceCombo_->currentData().toString();
            populateEventComboForSource();
            populatePlaylistItemsCombo();
            populateActionContextualCombos();
            populateConditionRowScenes();
            updateContextualVisibility();
        });
        srcRow->addWidget(sourceCombo_);

        auto *limitLabel = new QLabel(i18n::tr("Triggers.UI.LimitLabel"), secSource);
        limitLabel->setObjectName(QStringLiteral("MutedLabel"));
        srcRow->addWidget(limitLabel);

        limitCombo_ = new QComboBox(secSource);
        limitCombo_->addItem(i18n::tr("Triggers.UI.Unlimited"), 0);
        limitCombo_->addItem(i18n::tr("Triggers.UI.OneShot"), 1);
        limitCombo_->addItem(i18n::tr("Triggers.UI.CustomLimit"), kLimitModeCustom);
        connect(limitCombo_, &QComboBox::currentIndexChanged, secSource, [this]() {
            if (syncing_) {
                return;
            }
            const int mode = limitCombo_->currentData().toInt();
            if (mode == 0) {
                rule_.maxActivations = 0;
                customLimitSpin_->hide();
            } else if (mode == 1) {
                rule_.maxActivations = 1;
                customLimitSpin_->hide();
            } else {
                if (customLimitSpin_->value() < 2 && rule_.maxActivations < 2) {
                    const QSignalBlocker b(customLimitSpin_);
                    customLimitSpin_->setValue(2);
                }
                customLimitSpin_->show();
                rule_.maxActivations = std::max(1, customLimitSpin_->value());
            }
            applyCounterBadgeState(counterBadge_, rule_);
        });
        srcRow->addWidget(limitCombo_);

        customLimitSpin_ = new QSpinBox(secSource);
        customLimitSpin_->setRange(1, 999999);
        customLimitSpin_->setSingleStep(1);
        customLimitSpin_->setValue(2);
        customLimitSpin_->setMinimumWidth(82);
        customLimitSpin_->setSuffix(QStringLiteral("x"));
        customLimitSpin_->setToolTip(i18n::tr("Triggers.UI.CustomLimitTip"));
        connect(customLimitSpin_, &QSpinBox::valueChanged, secSource, [this](int val) {
            if (!syncing_ && limitCombo_->currentData().toInt() == kLimitModeCustom) {
                rule_.maxActivations = std::max(1, val);
                applyCounterBadgeState(counterBadge_, rule_);
            }
        });
        customLimitSpin_->hide();
        srcRow->addWidget(customLimitSpin_);

        srcRow->addStretch(1);

        counterBadge_ = new QLabel(secSource);
        counterBadge_->setObjectName(QStringLiteral("TriggerCounterBadge"));
        counterBadge_->setAlignment(Qt::AlignCenter);
        counterBadge_->setMinimumWidth(98);
        counterBadge_->setVisible(!isNewRule_);
        srcRow->addWidget(counterBadge_);

        srcLay->addLayout(srcRow);
        root->addWidget(secSource);

        // Seção 2: Quando (Evento Ativador)
        auto *secEvent = new QFrame(this);
        secEvent->setObjectName(QStringLiteral("EditorSection"));
        auto *evtLay = new QVBoxLayout(secEvent);
        evtLay->setContentsMargins(12, 10, 12, 10);
        evtLay->setSpacing(8);

        auto *evtTitle = new QLabel(i18n::tr("Triggers.Editor.SectionEvent"), secEvent);
        evtTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        evtLay->addWidget(evtTitle);

        auto *evtRow = new QHBoxLayout();
        evtRow->setSpacing(8);

        auto *whenLbl = new QLabel(i18n::tr("Triggers.UI.WhenLabel"), secEvent);
        whenLbl->setObjectName(QStringLiteral("MutedLabel"));
        evtRow->addWidget(whenLbl);

        eventCombo_ = new QComboBox(secEvent);
        eventCombo_->setMinimumWidth(260);
        configureBoundedComboPopup(eventCombo_);
        connect(eventCombo_, &QComboBox::currentIndexChanged, secEvent, [this]() {
            if (syncing_) {
                return;
            }
            rule_.eventKind = static_cast<TriggerEventKind>(eventCombo_->currentData().toInt());
            updateContextualVisibility();
        });
        evtRow->addWidget(eventCombo_, 1);
        evtLay->addLayout(evtRow);

        eventParamsWidget_ = new QWidget(secEvent);
        auto *evtParamRow = new QHBoxLayout(eventParamsWidget_);
        evtParamRow->setContentsMargins(0, 0, 0, 0);
        evtParamRow->setSpacing(8);

        playlistScopeCombo_ = new QComboBox(eventParamsWidget_);
        playlistScopeCombo_->setMinimumWidth(130);
        playlistScopeCombo_->addItem(i18n::tr("Triggers.UI.PlaylistAnyItem"),
                                     static_cast<int>(PlaylistTriggerScope::AnyItem));
        playlistScopeCombo_->addItem(i18n::tr("Triggers.UI.PlaylistSpecificItem"),
                                     static_cast<int>(PlaylistTriggerScope::SpecificItem));
        playlistScopeCombo_->addItem(i18n::tr("Triggers.UI.PlaylistLastItem"),
                                     static_cast<int>(PlaylistTriggerScope::LastItemOnly));
        connect(playlistScopeCombo_, &QComboBox::currentIndexChanged, eventParamsWidget_, [this]() {
            if (syncing_) {
                return;
            }
            rule_.playlistScope = static_cast<PlaylistTriggerScope>(playlistScopeCombo_->currentData().toInt());
            populatePlaylistItemsCombo();
            updateContextualVisibility();
        });
        evtParamRow->addWidget(playlistScopeCombo_);

        playlistItemCombo_ = new QComboBox(eventParamsWidget_);
        playlistItemCombo_->setMinimumWidth(180);
        playlistItemCombo_->setMaximumWidth(280);
        connect(playlistItemCombo_, &QComboBox::currentIndexChanged, eventParamsWidget_, [this]() {
            if (syncing_) {
                return;
            }
            rule_.playlistItemId = playlistItemCombo_->currentData(Qt::UserRole).toString();
            rule_.playlistItemName = playlistItemCombo_->currentData(Qt::UserRole + 1).toString();
        });
        evtParamRow->addWidget(playlistItemCombo_);

        timeParamLabel_ = new QLabel(i18n::tr("Triggers.UI.TimeSecLabel"), eventParamsWidget_);
        timeParamLabel_->setObjectName(QStringLiteral("MutedLabel"));
        evtParamRow->addWidget(timeParamLabel_);

        timeParamSpin_ = new QDoubleSpinBox(eventParamsWidget_);
        timeParamSpin_->setRange(0.2, 3600.0);
        timeParamSpin_->setDecimals(1);
        timeParamSpin_->setSingleStep(1.0);
        timeParamSpin_->setMinimumWidth(92);
        timeParamSpin_->setSuffix(i18n::tr("Common.SecondsSuffix"));
        connect(timeParamSpin_, &QDoubleSpinBox::valueChanged, eventParamsWidget_, [this](double val) {
            if (!syncing_) {
                rule_.timeParamMs = static_cast<int>(std::lround(val * 1000.0));
            }
        });
        evtParamRow->addWidget(timeParamSpin_);

        audioDbLabel_ = new QLabel(i18n::tr("Triggers.UI.LevelLabel"), eventParamsWidget_);
        audioDbLabel_->setObjectName(QStringLiteral("MutedLabel"));
        evtParamRow->addWidget(audioDbLabel_);

        audioDbSpin_ = new QDoubleSpinBox(eventParamsWidget_);
        audioDbSpin_->setRange(-60.0, 0.0);
        audioDbSpin_->setDecimals(1);
        audioDbSpin_->setSingleStep(1.0);
        audioDbSpin_->setMinimumWidth(96);
        audioDbSpin_->setSuffix(i18n::tr("Common.DbSuffix"));
        connect(audioDbSpin_, &QDoubleSpinBox::valueChanged, eventParamsWidget_, [this](double val) {
            if (!syncing_) {
                rule_.audioThresholdDb = val;
            }
        });
        evtParamRow->addWidget(audioDbSpin_);

        audioHoldLabel_ = new QLabel(i18n::tr("Triggers.UI.AudioHoldLabel"), eventParamsWidget_);
        audioHoldLabel_->setObjectName(QStringLiteral("MutedLabel"));
        evtParamRow->addWidget(audioHoldLabel_);

        audioHoldSpin_ = new QSpinBox(eventParamsWidget_);
        audioHoldSpin_->setRange(40, 15000);
        audioHoldSpin_->setSingleStep(50);
        audioHoldSpin_->setMinimumWidth(96);
        audioHoldSpin_->setSuffix(QStringLiteral(" ms"));
        connect(audioHoldSpin_, &QSpinBox::valueChanged, eventParamsWidget_, [this](int val) {
            if (!syncing_) {
                rule_.audioHoldMs = val;
            }
        });
        evtParamRow->addWidget(audioHoldSpin_);

        evtParamRow->addStretch(1);
        evtLay->addWidget(eventParamsWidget_);
        root->addWidget(secEvent);

        // Seção 3: Fazer (Ação & Alvo)
        auto *secAction = new QFrame(this);
        secAction->setObjectName(QStringLiteral("EditorSection"));
        auto *actLay = new QVBoxLayout(secAction);
        actLay->setContentsMargins(12, 10, 12, 10);
        actLay->setSpacing(8);

        auto *actTitle = new QLabel(i18n::tr("Triggers.Editor.SectionAction"), secAction);
        actTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        actLay->addWidget(actTitle);

        auto *actRow1 = new QHBoxLayout();
        actRow1->setSpacing(8);

        auto *doLbl = new QLabel(i18n::tr("Triggers.UI.ActionLabel"), secAction);
        doLbl->setObjectName(QStringLiteral("MutedLabel"));
        actRow1->addWidget(doLbl);

        actionCombo_ = new QComboBox(secAction);
        actionCombo_->setMinimumWidth(260);
        configureBoundedComboPopup(actionCombo_);
        populateCategorizedTriggerActionCombo(actionCombo_);
        connect(actionCombo_, &QComboBox::currentIndexChanged, secAction, [this]() {
            if (syncing_ || !actionCombo_->currentData().isValid()) {
                return;
            }
            rule_.actionKind = static_cast<TriggerActionKind>(actionCombo_->currentData().toInt());
            populateActionContextualCombos();
            updateContextualVisibility();
        });
        actRow1->addWidget(actionCombo_, 1);
        actLay->addLayout(actRow1);

        actionMainParamsWidget_ = new QWidget(secAction);
        auto *actRow2 = new QHBoxLayout(actionMainParamsWidget_);
        actRow2->setContentsMargins(0, 0, 0, 0);
        actRow2->setSpacing(8);

        targetCombo_ = new QComboBox(actionMainParamsWidget_);
        targetCombo_->setMinimumWidth(180);
        targetCombo_->setMaximumWidth(280);
        configureBoundedComboPopup(targetCombo_);
        connect(targetCombo_, &QComboBox::currentIndexChanged, actionMainParamsWidget_, [this]() {
            if (syncing_) {
                return;
            }
            rule_.targetSceneName = targetCombo_->currentData().toString();
            if (rule_.actionKind == TriggerActionKind::LayerSetSource) {
                populateSecondaryLayerSourceCombo();
            } else if (rule_.actionKind == TriggerActionKind::PlaylistJumpToItem) {
                populateSlotComboForAction();
            }
        });
        actRow2->addWidget(targetCombo_);

        slotCombo_ = new QComboBox(actionMainParamsWidget_);
        slotCombo_->setMinimumWidth(110);
        connect(slotCombo_, &QComboBox::currentIndexChanged, actionMainParamsWidget_, [this]() {
            if (!syncing_) {
                rule_.actionSlot = slotCombo_->currentData().toInt();
            }
        });
        actRow2->addWidget(slotCombo_);

        modeCombo_ = new QComboBox(actionMainParamsWidget_);
        modeCombo_->setMinimumWidth(130);
        connect(modeCombo_, &QComboBox::currentIndexChanged, actionMainParamsWidget_, [this]() {
            if (!syncing_) {
                rule_.actionMode = modeCombo_->currentData().toInt();
            }
        });
        actRow2->addWidget(modeCombo_);
        actRow2->addStretch(1);
        actLay->addWidget(actionMainParamsWidget_);

        actionExtraWidget_ = new QWidget(secAction);
        auto *actRow3 = new QHBoxLayout(actionExtraWidget_);
        actRow3->setContentsMargins(0, 0, 0, 0);
        actRow3->setSpacing(8);

        subSlotCombo_ = new QComboBox(actionExtraWidget_);
        subSlotCombo_->setMinimumWidth(140);
        connect(subSlotCombo_, &QComboBox::currentIndexChanged, actionExtraWidget_, [this]() {
            if (syncing_) {
                return;
            }
            rule_.actionSubSlot = subSlotCombo_->currentData().toInt();
            updateContextualVisibility();
        });
        actRow3->addWidget(subSlotCombo_);

        secondaryCombo_ = new QComboBox(actionExtraWidget_);
        secondaryCombo_->setMinimumWidth(180);
        secondaryCombo_->setMaximumWidth(280);
        connect(secondaryCombo_, &QComboBox::currentIndexChanged, actionExtraWidget_, [this]() {
            if (!syncing_) {
                rule_.actionSecondaryName = secondaryCombo_->currentData().toString();
            }
        });
        actRow3->addWidget(secondaryCombo_);

        valueDbSpin_ = new QDoubleSpinBox(actionExtraWidget_);
        valueDbSpin_->setRange(-60.0, 0.0);
        valueDbSpin_->setDecimals(1);
        valueDbSpin_->setSingleStep(1.0);
        valueDbSpin_->setMinimumWidth(98);
        valueDbSpin_->setSuffix(i18n::tr("Common.DbSuffix"));
        connect(valueDbSpin_, &QDoubleSpinBox::valueChanged, actionExtraWidget_, [this](double val) {
            if (!syncing_) {
                rule_.actionValueDb = val;
            }
        });
        actRow3->addWidget(valueDbSpin_);

        durationSpin_ = new QSpinBox(actionExtraWidget_);
        durationSpin_->setRange(50, 15000);
        durationSpin_->setSingleStep(100);
        durationSpin_->setMinimumWidth(104);
        durationSpin_->setSuffix(QStringLiteral(" ms"));
        connect(durationSpin_, &QSpinBox::valueChanged, actionExtraWidget_, [this](int val) {
            if (!syncing_) {
                rule_.actionDurationMs = val;
            }
        });
        actRow3->addWidget(durationSpin_);
        actRow3->addStretch(1);
        actLay->addWidget(actionExtraWidget_);

        root->addWidget(secAction);

        // Seção 4: Atraso & Condições (E / OU)
        auto *secAdv = new QFrame(this);
        secAdv->setObjectName(QStringLiteral("EditorSection"));
        auto *advLay = new QVBoxLayout(secAdv);
        advLay->setContentsMargins(12, 10, 12, 10);
        advLay->setSpacing(8);

        auto *advTitle = new QLabel(i18n::tr("Triggers.Editor.SectionAdvanced"), secAdv);
        advTitle->setObjectName(QStringLiteral("EditorSectionTitle"));
        advLay->addWidget(advTitle);

        auto *delayRow = new QHBoxLayout();
        delayRow->setSpacing(8);

        delayEnabledCheck_ = new QCheckBox(i18n::tr("Triggers.Editor.EnableDelay"), secAdv);
        connect(delayEnabledCheck_, &QCheckBox::toggled, secAdv, [this](bool checked) {
            if (syncing_) {
                return;
            }
            if (checked) {
                if (delaySpin_->value() <= 0) {
                    const QSignalBlocker b(delaySpin_);
                    delaySpin_->setValue(1000);
                }
                rule_.delayMs = std::max(1, delaySpin_->value());
            } else {
                rule_.delayMs = 0;
                rule_.cancelDelayOnLeavePgm = false;
                const QSignalBlocker bCheck(cancelOnLeavePgmCheck_);
                cancelOnLeavePgmCheck_->setChecked(false);
            }
            updateContextualVisibility();
        });
        delayRow->addWidget(delayEnabledCheck_);

        delaySpin_ = new QSpinBox(secAdv);
        delaySpin_->setRange(0, 120000);
        delaySpin_->setSingleStep(100);
        delaySpin_->setMinimumWidth(106);
        delaySpin_->setSuffix(QStringLiteral(" ms"));
        connect(delaySpin_, &QSpinBox::valueChanged, secAdv, [this](int val) {
            if (syncing_) {
                return;
            }
            if (delayEnabledCheck_->isChecked()) {
                rule_.delayMs = val;
            }
        });
        delayRow->addWidget(delaySpin_);

        cancelOnLeavePgmCheck_ = new QCheckBox(i18n::tr("Triggers.UI.CancelOnLeavePgm"), secAdv);
        cancelOnLeavePgmCheck_->setToolTip(i18n::tr("Triggers.UI.CancelOnLeavePgmTip"));
        connect(cancelOnLeavePgmCheck_, &QCheckBox::toggled, secAdv, [this](bool checked) {
            if (!syncing_) {
                rule_.cancelDelayOnLeavePgm = checked;
            }
        });
        delayRow->addWidget(cancelOnLeavePgmCheck_);
        delayRow->addStretch(1);
        advLay->addLayout(delayRow);

        auto *condHeaderRow = new QHBoxLayout();
        condHeaderRow->setSpacing(8);

        auto *condSubLbl = new QLabel(i18n::tr("Triggers.Editor.ConditionsSubTitle"), secAdv);
        condSubLbl->setObjectName(QStringLiteral("MutedLabel"));
        condHeaderRow->addWidget(condSubLbl);
        condHeaderRow->addStretch(1);

        addCondBtn_ = new QPushButton(i18n::tr("Triggers.UI.AddConditionBtn"), secAdv);
        addCondBtn_->setObjectName(QStringLiteral("AddConditionBtn"));
        addCondBtn_->setCursor(Qt::PointingHandCursor);
        addCondBtn_->setFixedHeight(26);
        connect(addCondBtn_, &QPushButton::clicked, secAdv, [this]() {
            if (triggerManager_ && !triggerManager_->areConditionalsAllowedByLicense()) {
                LicenseDialog::showForFeature(
                    this, i18n::tr("License.ProLock.TriggerConditionals"));
                return;
            }
            if (static_cast<int>(rule_.conditions.size()) >= TriggerManager::kMaxConditionsPerRule) {
                return;
            }
            TriggerConditionItem next;
            next.joinOp = rule_.conditions.empty() ? TriggerConditionJoin::And : TriggerConditionJoin::Or;
            next.kind = TriggerConditionKind::IfInputInPgm;
            next.sceneName = QString::fromLatin1(TriggerManager::kSelfSceneToken);
            next.slot = 0;
            rule_.conditions.push_back(std::move(next));
            syncLegacyConditionFields();
            rebuildConditionRows();
            updateContextualVisibility();
        });
        condHeaderRow->addWidget(addCondBtn_);
        advLay->addLayout(condHeaderRow);

        auto *condScroll = new QScrollArea(secAdv);
        condScroll->setWidgetResizable(true);
        condScroll->setFrameShape(QFrame::NoFrame);
        condScroll->setMinimumHeight(140);

        condRowsContainer_ = new QWidget(condScroll);
        auto *condContainerLay = new QVBoxLayout(condRowsContainer_);
        condContainerLay->setContentsMargins(0, 0, 0, 0);
        condContainerLay->setSpacing(5);

        condListLayout_ = new QVBoxLayout();
        condListLayout_->setContentsMargins(0, 0, 0, 0);
        condListLayout_->setSpacing(5);
        condContainerLay->addLayout(condListLayout_);

        noCondHintLabel_ = new QLabel(i18n::tr("Triggers.Editor.NoConditionsHint"), condRowsContainer_);
        noCondHintLabel_->setObjectName(QStringLiteral("MutedLabel"));
        noCondHintLabel_->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        condContainerLay->addWidget(noCondHintLabel_);
        condContainerLay->addStretch(1);

        condScroll->setWidget(condRowsContainer_);
        advLay->addWidget(condScroll, 1);

        root->addWidget(secAdv, 1);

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
            i18n::tr(isNewRule_ ? "Triggers.Editor.AddConfirm" : "Triggers.Editor.SaveConfirm"),
            this);
        confirmBtn_->setObjectName(QStringLiteral("AddRuleBtn"));
        confirmBtn_->setDefault(true);
        confirmBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        confirmBtn_->setMinimumWidth(150);
        confirmBtn_->setCursor(Qt::PointingHandCursor);
        connect(confirmBtn_, &QPushButton::clicked, this, [this]() {
            if (delayEnabledCheck_ && !delayEnabledCheck_->isChecked()) {
                rule_.delayMs = 0;
                rule_.cancelDelayOnLeavePgm = false;
            }
            syncLegacyConditionFields();
            accept();
        });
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
        const ThemeStyle::BadgeColors ok = ThemeStyle::badge(t, ThemeStyle::Tone::Success);
        const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
        const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
        const ThemeStyle::BadgeColors danger = ThemeStyle::badge(t, ThemeStyle::Tone::Danger);

        QString qss = ThemeStyle::dialogBaseQss(t);
        qss += QStringLiteral(
            "QFrame#EditorSection { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
            "QLabel#EditorSectionTitle { color: %3; font-size: 12px; font-weight: 700; }"
            "QPushButton#AddRuleBtn { background-color: %4; border-color: %5; color: %6; font-weight: bold; padding: 5px 14px; }"
            "QPushButton#AddRuleBtn:hover { background-color: %7; }"
            "QPushButton#AddConditionBtn { background-color: %8; border: 1px solid %9; color: %10; font-size: 11px; padding: 2px 10px; font-weight: 600; }"
            "QPushButton#RuleCondRemoveBtn { background-color: %11; border: 1px solid %12; color: %13; font-size: 10px; font-weight: bold; padding: 0px; }"
        ).arg(t.bgSurface, t.borderDefault, t.textPrimary,
              t.accent, t.accentBorder, t.accentText, t.accentHover,
              t.bgSurfaceRaised, t.borderDefault, t.textSecondary)
         .arg(danger.bg, danger.border, danger.fg);

        qss += QStringLiteral(
            "QLabel#TriggerCounterBadge { border-radius: 4px; font-size: 11px; font-weight: bold; padding: 2px 8px; }"
            "QLabel#TriggerCounterBadge[badgeTone=\"info\"] { background-color: %1; color: %2; border: 1px solid %3; }"
            "QLabel#TriggerCounterBadge[badgeTone=\"warning\"] { background-color: %4; color: %5; border: 1px solid %6; }"
            "QLabel#TriggerCounterBadge[badgeTone=\"success\"] { background-color: %7; color: %8; border: 1px solid %9; }"
        ).arg(info.bg, info.fg, info.border, warn.bg, warn.fg, warn.border, ok.bg, ok.fg, ok.border);

        qss += QStringLiteral(
            "QFrame#CondGroupBlock { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
            "QLabel#CondBlockTitle { color: %3; font-size: 11px; font-weight: 700; }"
            "QPushButton#CondBlockAddAndBtn { background-color: %4; border: 1px solid %5; color: %6; font-size: 10px; font-weight: bold; padding: 0px 8px; border-radius: 4px; }"
            "QPushButton#CondBlockAddAndBtn:hover:enabled { background-color: %7; color: %8; }"
            "QLabel#CondIfPill { background-color: %9; color: %10; border: 1px solid %11; border-radius: 4px; font-size: 10px; font-weight: bold; padding: 1px 4px; }"
            "QLabel#CondAndPill { background-color: %4; color: %6; border: 1px solid %5; border-radius: 4px; font-size: 10px; font-weight: bold; padding: 1px 4px; }"
            "QLabel#CondOrDividerBadge { background-color: %12; color: %13; border: 1px solid %14; border-radius: 9px; font-size: 10px; font-weight: bold; padding: 1px 10px; }"
            "QFrame#CondOrDividerLine { background-color: %14; max-height: 1px; border: none; }"
        ).arg(t.bgSurfaceRaised, t.borderDefault, t.textSecondary,
              t.bgInput, t.borderDefault, t.textPrimary, t.accent, t.accentText,
              info.bg, info.fg, info.border)
         .arg(warn.bg, warn.fg, warn.border);

        setStyleSheet(qss);
        if (actionCombo_) {
            if (auto *model = qobject_cast<QStandardItemModel *>(actionCombo_->model())) {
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
    }

    void populateSourceCombo()
    {
        const QStringList inputs = collectAllInputNames(inputManager_.data());
        const QSignalBlocker b(sourceCombo_);
        sourceCombo_->clear();
        for (const QString &name : inputs) {
            sourceCombo_->addItem(shortenLabel(name), name);
        }
        if (!rule_.sourceSceneName.isEmpty() && !inputs.contains(rule_.sourceSceneName)) {
            sourceCombo_->addItem(i18n::trFmt("Common.UnavailableSuffix", rule_.sourceSceneName),
                                  rule_.sourceSceneName);
        }
        setComboStringData(sourceCombo_, rule_.sourceSceneName);
        if (sourceCombo_->currentIndex() < 0 && sourceCombo_->count() > 0) {
            sourceCombo_->setCurrentIndex(0);
            rule_.sourceSceneName = sourceCombo_->currentData().toString();
        }
    }

    void syncLegacyConditionFields()
    {
        if (rule_.conditions.empty()) {
            rule_.conditionKind = TriggerConditionKind::None;
            rule_.conditionSceneName.clear();
            rule_.conditionSlot = 0;
        } else {
            rule_.conditionKind = rule_.conditions.front().kind;
            rule_.conditionSceneName = rule_.conditions.front().sceneName;
            rule_.conditionSlot = rule_.conditions.front().slot;
        }
    }

    void populateConditionRowScenes()
    {
        const QStringList allInputs = collectAllInputNames(inputManager_.data());
        const QStringList playlistInputs = collectPlaylistInputNames(inputManager_.data());
        const bool ownerIsPlaylist = isSourcePlaylistInput(inputManager_.data(), rule_.sourceSceneName);

        for (size_t idx = 0; idx < condRows_.size() && idx < rule_.conditions.size(); ++idx) {
            QComboBox *combo = condRows_[idx].sceneCombo;
            if (!combo) {
                continue;
            }
            const bool playlistOnly = isPlaylistOnlyCondition(rule_.conditions[idx].kind);
            const QStringList &inputs = playlistOnly ? playlistInputs : allInputs;
            const bool includeSelf = !playlistOnly || ownerIsPlaylist;

            QString &targetScene = rule_.conditions[idx].sceneName;
            const QSignalBlocker b(combo);
            combo->clear();
            if (includeSelf) {
                combo->addItem(i18n::tr("Triggers.UI.ThisInput"),
                               QString::fromLatin1(TriggerManager::kSelfSceneToken));
            }
            for (const QString &name : inputs) {
                combo->addItem(shortenLabel(name), name);
            }
            if (playlistOnly && !syncing_) {
                const bool allowed =
                    (targetScene == QLatin1String(TriggerManager::kSelfSceneToken) && includeSelf) ||
                    inputs.contains(targetScene);
                if (!allowed) {
                    targetScene = includeSelf
                        ? QString::fromLatin1(TriggerManager::kSelfSceneToken)
                        : (inputs.isEmpty() ? QString() : inputs.first());
                }
            }
            if (playlistOnly && inputs.isEmpty() && !includeSelf && targetScene.isEmpty()) {
                combo->addItem(i18n::tr("Triggers.UI.NoPlaylistsAvailable"), QString());
                combo->setCurrentIndex(0);
                continue;
            }
            if (!targetScene.isEmpty() &&
                targetScene != QLatin1String(TriggerManager::kSelfSceneToken) &&
                !inputs.contains(targetScene)) {
                combo->addItem(targetScene, targetScene);
            }
            setComboStringData(combo, targetScene);
        }
    }

    void rebuildConditionRows()
    {
        if (!condListLayout_) {
            return;
        }
        for (QWidget *w : condBlockWidgets_) {
            if (w) {
                condListLayout_->removeWidget(w);
                w->hide();
                w->deleteLater();
            }
        }
        condBlockWidgets_.clear();
        condRows_.clear();

        static constexpr TriggerConditionKind kConditionKinds[] = {
            TriggerConditionKind::IfInputInPgm,
            TriggerConditionKind::IfInputNotInPgm,
            TriggerConditionKind::IfInputInPvw,
            TriggerConditionKind::IfDskActive,
            TriggerConditionKind::IfDskInactive,
            TriggerConditionKind::IfPlaylistPlaying,
            TriggerConditionKind::IfPlaylistStopped,
            TriggerConditionKind::IfInputMuted,
            TriggerConditionKind::IfInputUnmuted,
            TriggerConditionKind::IfRecordingActive,
            TriggerConditionKind::IfRecordingInactive,
            TriggerConditionKind::IfStreamingActive,
            TriggerConditionKind::IfStreamingInactive,
            TriggerConditionKind::IfVerticalRecordingActive,
            TriggerConditionKind::IfVerticalRecordingInactive,
            TriggerConditionKind::IfVerticalOverlayActive,
            TriggerConditionKind::IfVerticalOverlayInactive,
        };

        struct CondBlock {
            size_t start = 0;
            size_t end = 0;
        };
        std::vector<CondBlock> blocks;
        for (size_t i = 0; i < rule_.conditions.size();) {
            size_t j = i + 1;
            while (j < rule_.conditions.size() && rule_.conditions[j].joinOp == TriggerConditionJoin::And) {
                ++j;
            }
            blocks.push_back({i, j});
            i = j;
        }

        const bool atLimit = static_cast<int>(rule_.conditions.size()) >= TriggerManager::kMaxConditionsPerRule;

        for (size_t b = 0; b < blocks.size(); ++b) {
            if (b > 0) {
                auto *divW = new QWidget(condRowsContainer_);
                auto *divLay = new QHBoxLayout(divW);
                divLay->setContentsMargins(12, 1, 12, 1);
                divLay->setSpacing(8);

                auto *leftLine = new QFrame(divW);
                leftLine->setObjectName(QStringLiteral("CondOrDividerLine"));
                leftLine->setFrameShape(QFrame::HLine);
                divLay->addWidget(leftLine, 1);

                auto *orBadge = new QLabel(i18n::tr("Triggers.Cond.JoinOr"), divW);
                orBadge->setObjectName(QStringLiteral("CondOrDividerBadge"));
                orBadge->setAlignment(Qt::AlignCenter);
                divLay->addWidget(orBadge);

                auto *rightLine = new QFrame(divW);
                rightLine->setObjectName(QStringLiteral("CondOrDividerLine"));
                rightLine->setFrameShape(QFrame::HLine);
                divLay->addWidget(rightLine, 1);

                condListLayout_->addWidget(divW);
                condBlockWidgets_.push_back(divW);
            }

            const size_t blockStart = blocks[b].start;
            const size_t blockEnd = blocks[b].end;

            auto *blockFrame = new QFrame(condRowsContainer_);
            blockFrame->setObjectName(QStringLiteral("CondGroupBlock"));
            auto *blockLay = new QVBoxLayout(blockFrame);
            blockLay->setContentsMargins(8, 6, 8, 6);
            blockLay->setSpacing(5);

            auto *blockHdr = new QHBoxLayout();
            blockHdr->setSpacing(6);

            auto *blockTitle = new QLabel(
                i18n::trFmt("Triggers.Cond.BlockHeader", static_cast<int>(b + 1)),
                blockFrame);
            blockTitle->setObjectName(QStringLiteral("CondBlockTitle"));
            blockHdr->addWidget(blockTitle);
            blockHdr->addStretch(1);

            auto *addAndBtn = new QPushButton(i18n::tr("Triggers.Cond.AddAndInBlock"), blockFrame);
            addAndBtn->setObjectName(QStringLiteral("CondBlockAddAndBtn"));
            addAndBtn->setFixedHeight(22);
            addAndBtn->setCursor(Qt::PointingHandCursor);
            addAndBtn->setToolTip(i18n::tr("Triggers.Cond.AddAndInBlockTip"));
            addAndBtn->setEnabled(!atLimit);
            connect(addAndBtn, &QPushButton::clicked, blockFrame, [this, blockEnd]() {
                if (static_cast<int>(rule_.conditions.size()) >= TriggerManager::kMaxConditionsPerRule) {
                    return;
                }
                TriggerConditionItem next;
                next.joinOp = TriggerConditionJoin::And;
                next.kind = TriggerConditionKind::IfInputInPgm;
                next.sceneName = QString::fromLatin1(TriggerManager::kSelfSceneToken);
                next.slot = 0;
                const ptrdiff_t insertPos = static_cast<ptrdiff_t>(std::min(blockEnd, rule_.conditions.size()));
                rule_.conditions.insert(rule_.conditions.begin() + insertPos, std::move(next));
                syncLegacyConditionFields();
                rebuildConditionRows();
                updateContextualVisibility();
            });
            blockHdr->addWidget(addAndBtn);
            blockLay->addLayout(blockHdr);

            for (size_t i = blockStart; i < blockEnd; ++i) {
                const TriggerConditionItem &cond = rule_.conditions[i];
                auto *rowW = new QWidget(blockFrame);
                auto *rowLay = new QHBoxLayout(rowW);
                rowLay->setContentsMargins(0, 0, 0, 0);
                rowLay->setSpacing(6);

                ConditionRowWidgets rw;
                rw.rowWidget = rowW;

                auto *opPill = new QLabel(
                    i18n::tr(i == blockStart ? "Triggers.Cond.PillIf" : "Triggers.Cond.JoinAnd"),
                    rowW);
                opPill->setObjectName(i == blockStart ? QStringLiteral("CondIfPill") : QStringLiteral("CondAndPill"));
                opPill->setFixedWidth(34);
                opPill->setFixedHeight(22);
                opPill->setAlignment(Qt::AlignCenter);
                rowLay->addWidget(opPill);

                rw.kindCombo = new QComboBox(rowW);
                for (TriggerConditionKind ck : kConditionKinds) {
                    rw.kindCombo->addItem(TriggerManager::conditionDisplayName(ck), static_cast<int>(ck));
                }
                setComboData(rw.kindCombo, static_cast<int>(cond.kind));
                connect(rw.kindCombo, &QComboBox::currentIndexChanged, rowW, [this, i, combo = rw.kindCombo]() {
                    if (syncing_ || i >= rule_.conditions.size() || !combo) {
                        return;
                    }
                    rule_.conditions[i].kind = static_cast<TriggerConditionKind>(combo->currentData().toInt());
                    if (TriggerManager::conditionNeedsScene(rule_.conditions[i].kind) &&
                        rule_.conditions[i].sceneName.isEmpty()) {
                        rule_.conditions[i].sceneName = QString::fromLatin1(TriggerManager::kSelfSceneToken);
                    }
                    syncLegacyConditionFields();
                    populateConditionRowScenes();
                    updateContextualVisibility();
                });
                rowLay->addWidget(rw.kindCombo);

                rw.sceneCombo = new QComboBox(rowW);
                rw.sceneCombo->setMinimumWidth(160);
                connect(rw.sceneCombo, &QComboBox::currentIndexChanged, rowW, [this, i, combo = rw.sceneCombo]() {
                    if (!syncing_ && i < rule_.conditions.size() && combo) {
                        rule_.conditions[i].sceneName = combo->currentData().toString();
                        syncLegacyConditionFields();
                    }
                });
                rowLay->addWidget(rw.sceneCombo);

                rw.slotCombo = new QComboBox(rowW);
                for (int s = 0; s < DskEngine::kSlotCount; ++s) {
                    rw.slotCombo->addItem(i18n::trFmt("Common.DskN", s + 1), s);
                }
                setComboData(rw.slotCombo, cond.slot);
                connect(rw.slotCombo, &QComboBox::currentIndexChanged, rowW, [this, i, combo = rw.slotCombo]() {
                    if (!syncing_ && i < rule_.conditions.size() && combo) {
                        rule_.conditions[i].slot = combo->currentData().toInt();
                        syncLegacyConditionFields();
                    }
                });
                rowLay->addWidget(rw.slotCombo);

                rw.removeBtn = new QPushButton(QStringLiteral("X"), rowW);
                rw.removeBtn->setObjectName(QStringLiteral("RuleCondRemoveBtn"));
                rw.removeBtn->setFixedSize(24, 24);
                rw.removeBtn->setCursor(Qt::PointingHandCursor);
                rw.removeBtn->setToolTip(i18n::tr("Triggers.UI.RemoveConditionTip"));
                connect(rw.removeBtn, &QPushButton::clicked, rowW, [this, i]() {
                    if (i >= rule_.conditions.size()) {
                        return;
                    }
                    const TriggerConditionJoin removedOp = rule_.conditions[i].joinOp;
                    if (removedOp == TriggerConditionJoin::Or &&
                        i + 1 < rule_.conditions.size() &&
                        rule_.conditions[i + 1].joinOp == TriggerConditionJoin::And) {
                        rule_.conditions[i + 1].joinOp = TriggerConditionJoin::Or;
                    }
                    rule_.conditions.erase(rule_.conditions.begin() + static_cast<ptrdiff_t>(i));
                    if (!rule_.conditions.empty()) {
                        rule_.conditions[0].joinOp = TriggerConditionJoin::And;
                    }
                    syncLegacyConditionFields();
                    rebuildConditionRows();
                    updateContextualVisibility();
                });
                rowLay->addWidget(rw.removeBtn);
                rowLay->addStretch(1);

                blockLay->addWidget(rowW);
                condRows_.push_back(rw);
            }

            condListLayout_->addWidget(blockFrame);
            condBlockWidgets_.push_back(blockFrame);
        }

        populateConditionRowScenes();
        if (noCondHintLabel_) {
            noCondHintLabel_->setVisible(rule_.conditions.empty());
        }
        if (addCondBtn_) {
            addCondBtn_->setText(i18n::tr(rule_.conditions.empty()
                                              ? "Triggers.UI.AddConditionBtn"
                                              : "Triggers.Cond.AddOrBlockBtn"));
            addCondBtn_->setToolTip(rule_.conditions.empty() ? QString() : i18n::tr("Triggers.Cond.AddOrBlockTip"));
            addCondBtn_->setEnabled(!atLimit);
        }
    }

    void populateEventComboForSource()
    {
        const QSignalBlocker b(eventCombo_);
        eventCombo_->clear();

        std::vector<TriggerEventKind> supported;
        if (triggerManager_) {
            supported = triggerManager_->supportedEventsForScene(rule_.sourceSceneName);
        }
        if (supported.empty()) {
            supported = {
                TriggerEventKind::OnProgramIn,
                TriggerEventKind::OnTransitionIn,
                TriggerEventKind::OnProgramOut,
                TriggerEventKind::OnTransitionOut,
                TriggerEventKind::OnProgramDuration,
                TriggerEventKind::OnPreviewIn,
                TriggerEventKind::OnPreviewOut,
            };
        }

        for (TriggerEventKind ek : supported) {
            eventCombo_->addItem(TriggerManager::eventDisplayName(ek), static_cast<int>(ek));
        }

        const int idx = eventCombo_->findData(static_cast<int>(rule_.eventKind));
        if (idx >= 0) {
            eventCombo_->setCurrentIndex(idx);
        } else if (eventCombo_->count() > 0) {
            eventCombo_->setCurrentIndex(0);
            rule_.eventKind = static_cast<TriggerEventKind>(eventCombo_->currentData().toInt());
        }
    }

    void populatePlaylistItemsCombo()
    {
        const QSignalBlocker b(playlistItemCombo_);
        playlistItemCombo_->clear();

        PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
        if (pl && pl->isPlaylistScene(rule_.sourceSceneName)) {
            const PlaylistSnapshot snap = pl->snapshot(rule_.sourceSceneName);
            for (size_t i = 0; i < snap.items.size(); ++i) {
                const PlaylistItem &item = snap.items[i];
                const QString label = QStringLiteral("#%1 - %2")
                                          .arg(static_cast<int>(i) + 1)
                                          .arg(shortenLabel(item.displayName, 26));
                playlistItemCombo_->addItem(label, item.id);
                playlistItemCombo_->setItemData(playlistItemCombo_->count() - 1,
                                                item.displayName,
                                                Qt::UserRole + 1);
            }
        }

        if (!rule_.playlistItemId.isEmpty() &&
            playlistItemCombo_->findData(rule_.playlistItemId) < 0) {
            const QString fallbackName = rule_.playlistItemName.isEmpty()
                ? i18n::tr("Triggers.UI.SavedItem")
                : rule_.playlistItemName;
            playlistItemCombo_->addItem(i18n::trFmt("Common.OfflineSuffix", shortenLabel(fallbackName, 24)),
                                        rule_.playlistItemId);
            playlistItemCombo_->setItemData(playlistItemCombo_->count() - 1,
                                            fallbackName,
                                            Qt::UserRole + 1);
        }

        const int idxById = !rule_.playlistItemId.isEmpty()
            ? playlistItemCombo_->findData(rule_.playlistItemId)
            : -1;
        if (idxById >= 0) {
            playlistItemCombo_->setCurrentIndex(idxById);
        } else if (playlistItemCombo_->count() > 0) {
            playlistItemCombo_->setCurrentIndex(0);
            if (!syncing_) {
                rule_.playlistItemId = playlistItemCombo_->currentData(Qt::UserRole).toString();
                rule_.playlistItemName = playlistItemCombo_->currentData(Qt::UserRole + 1).toString();
            }
        }
    }

    void populateTargetCombo()
    {
        bool allowPreview = false;
        TriggerManager::actionUsesTargetInput(rule_.actionKind, &allowPreview);

        const bool playlistOnly = isPlaylistOnlyAction(rule_.actionKind);
        const bool ownerIsPlaylist = isSourcePlaylistInput(inputManager_.data(), rule_.sourceSceneName);
        const bool includeSelf = !playlistOnly || ownerIsPlaylist;
        const QStringList inputs = playlistOnly
            ? collectPlaylistInputNames(inputManager_.data())
            : collectAllInputNames(inputManager_.data());

        const QSignalBlocker b(targetCombo_);
        targetCombo_->clear();
        if (allowPreview) {
            targetCombo_->addItem(i18n::tr("Triggers.UI.CurrentPreview"), QString());
        }
        if (includeSelf) {
            targetCombo_->addItem(i18n::tr("Triggers.UI.ThisInput"),
                                  QString::fromLatin1(TriggerManager::kSelfSceneToken));
        }
        for (const QString &name : inputs) {
            targetCombo_->addItem(shortenLabel(name), name);
        }
        if (playlistOnly && !syncing_) {
            const bool allowed =
                (rule_.targetSceneName == QLatin1String(TriggerManager::kSelfSceneToken) && includeSelf) ||
                inputs.contains(rule_.targetSceneName);
            if (!allowed) {
                rule_.targetSceneName = inputs.isEmpty()
                    ? (includeSelf ? QString::fromLatin1(TriggerManager::kSelfSceneToken) : QString())
                    : inputs.first();
            }
        }
        if (playlistOnly && inputs.isEmpty() && !includeSelf && rule_.targetSceneName.isEmpty()) {
            targetCombo_->addItem(i18n::tr("Triggers.UI.NoPlaylistsAvailable"), QString());
            targetCombo_->setCurrentIndex(0);
            return;
        }
        if (!rule_.targetSceneName.isEmpty() &&
            rule_.targetSceneName != QLatin1String(TriggerManager::kSelfSceneToken) &&
            !inputs.contains(rule_.targetSceneName)) {
            targetCombo_->addItem(rule_.targetSceneName, rule_.targetSceneName);
        }
        if (rule_.targetSceneName.isEmpty() && !allowPreview) {
            rule_.targetSceneName = inputs.isEmpty()
                ? (includeSelf ? QString::fromLatin1(TriggerManager::kSelfSceneToken) : QString())
                : inputs.first();
        }
        setComboStringData(targetCombo_, rule_.targetSceneName);
    }

    void populateSlotComboForAction()
    {
        const QSignalBlocker b(slotCombo_);
        slotCombo_->clear();

        switch (rule_.actionKind) {
        case TriggerActionKind::DskOnAir:
        case TriggerActionKind::DskOffAir:
        case TriggerActionKind::DskToggle:
        case TriggerActionKind::DskAssignInput:
            for (int i = 0; i < DskEngine::kSlotCount; ++i) {
                slotCombo_->addItem(i18n::trFmt("Common.DskN", i + 1), i);
            }
            break;

        case TriggerActionKind::AudioBusMute:
        case TriggerActionKind::AudioRouteInputToBus:
            for (int i = 0; i < AudioBusManager::kBusCount; ++i) {
                slotCombo_->addItem(AudioBusManager::busFullLabel(i), i);
            }
            break;

        case TriggerActionKind::LayerSetVisible:
        case TriggerActionKind::LayerSetSource:
            for (int i = 0; i < InputLayerManager::kLayerSlotCount; ++i) {
                slotCombo_->addItem(i18n::trFmt("Common.LayerN", i + 1), i);
            }
            break;

        case TriggerActionKind::VideoOutputSetSource:
        case TriggerActionKind::VideoOutputSetDsk: {
            VideoOutputManager *vo = triggerManager_ ? triggerManager_->videoOutputManager() : nullptr;
            if (vo) {
                for (const VideoOutputSlotConfig &cfg : vo->allConfiguredSlots()) {
                    slotCombo_->addItem(vo->slotDisplayLabel(cfg.index), cfg.index);
                }
                rule_.actionSlot = vo->resolveSlotIndex(rule_.actionSlot);
            } else {
                for (int i = 0; i < VideoOutputManager::kDefaultConfigurableSlotCount; ++i) {
                    slotCombo_->addItem(i18n::trFmt("Common.OutputN", i + 1), i);
                }
                slotCombo_->addItem(i18n::tr("VideoOutputs.VirtualCamera"), VideoOutputManager::kVirtualCamSlotIndex);
            }
            break;
        }

        case TriggerActionKind::MultistreamSetTarget: {
            MultistreamManager *ms = triggerManager_ ? triggerManager_->multistreamManager() : nullptr;
            const int count = (ms && ms->targetCount() > 0) ? ms->targetCount() : MultistreamManager::kMaxTargets;
            for (int i = 0; i < count; ++i) {
                const QString label = (ms && ms->isValidTargetIndex(i))
                    ? ms->targetDisplayLabel(i)
                    : i18n::trFmt("Common.MultistreamTargetN", i + 1);
                slotCombo_->addItem(label, i);
            }
            rule_.actionSlot = std::clamp(rule_.actionSlot, 0, std::max(0, count - 1));
            break;
        }

        case TriggerActionKind::PlaylistJumpToItem: {
            const QString targetName = (rule_.targetSceneName == QLatin1String(TriggerManager::kSelfSceneToken))
                ? rule_.sourceSceneName
                : rule_.targetSceneName;
            PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
            if (pl && pl->isPlaylistScene(targetName)) {
                const PlaylistSnapshot snap = pl->snapshot(targetName);
                for (size_t i = 0; i < snap.items.size(); ++i) {
                    slotCombo_->addItem(
                        i18n::trFmt("Triggers.UI.PlaylistItemChoice",
                                    static_cast<int>(i) + 1,
                                    shortenLabel(snap.items[i].displayName, 20)),
                        static_cast<int>(i));
                }
            }
            if (slotCombo_->count() == 0) {
                for (int i = 0; i < 15; ++i) {
                    slotCombo_->addItem(i18n::trFmt("Triggers.UI.PlaylistItemShort", i + 1), i);
                }
            }
            break;
        }

        default:
            break;
        }

        setComboData(slotCombo_, rule_.actionSlot);
    }

    void populateSubSlotComboForAction()
    {
        const QSignalBlocker b(subSlotCombo_);
        subSlotCombo_->clear();
        if (rule_.actionKind == TriggerActionKind::VideoOutputSetSource) {
            subSlotCombo_->addItem(i18n::tr("Common.ProgramShort"), static_cast<int>(VideoOutputSourceKind::Program));
            subSlotCombo_->addItem(i18n::tr("Common.Preview"), static_cast<int>(VideoOutputSourceKind::Preview));
            subSlotCombo_->addItem(i18n::tr("Common.MultiView"), static_cast<int>(VideoOutputSourceKind::MultiView));
            subSlotCombo_->addItem(i18n::tr("Common.VerticalProgram"), static_cast<int>(VideoOutputSourceKind::VerticalProgram));
            subSlotCombo_->addItem(i18n::tr("Common.SpecificInput"), static_cast<int>(VideoOutputSourceKind::Input));
            setComboData(subSlotCombo_, rule_.actionSubSlot);
        } else if (rule_.actionKind == TriggerActionKind::VideoOutputSetDsk) {
            for (int i = 0; i < DskEngine::kSlotCount; ++i) {
                subSlotCombo_->addItem(i18n::trFmt("Common.DskN", i + 1), i);
            }
            setComboData(subSlotCombo_, rule_.actionSubSlot);
        } else if (rule_.actionKind == TriggerActionKind::VerticalSetFraming) {
            subSlotCombo_->addItem(i18n::tr("Vertical.Framing.CropFill"), static_cast<int>(VerticalFramingMode::CropFill));
            subSlotCombo_->addItem(i18n::tr("Vertical.Framing.FitBlur"), static_cast<int>(VerticalFramingMode::FitBlur));
            subSlotCombo_->addItem(i18n::tr("Vertical.Framing.FitSolid"), static_cast<int>(VerticalFramingMode::FitSolid));
            setComboData(subSlotCombo_, rule_.actionSubSlot);
        } else if (rule_.actionKind == TriggerActionKind::VerticalSetSourceMode) {
            subSlotCombo_->addItem(i18n::tr("Vertical.Source.FollowPgm"), static_cast<int>(VerticalSourceMode::FollowProgram));
            subSlotCombo_->addItem(i18n::tr("Vertical.Source.FixedInput"), static_cast<int>(VerticalSourceMode::FixedInput));
            setComboData(subSlotCombo_, rule_.actionSubSlot);
        }
    }

    void populateModeComboForAction()
    {
        const QSignalBlocker b(modeCombo_);
        modeCombo_->clear();
        static constexpr int kModeValues[] = {1, 0, 2};
        for (int modeVal : kModeValues) {
            modeCombo_->addItem(actionModeDisplayName(rule_.actionKind, modeVal), modeVal);
        }
        setComboData(modeCombo_, rule_.actionMode);
    }

    void populateSecondaryLayerSourceCombo()
    {
        const QSignalBlocker b(secondaryCombo_);
        secondaryCombo_->clear();
        if (rule_.actionKind != TriggerActionKind::LayerSetSource) {
            return;
        }
        const QString targetName = (rule_.targetSceneName == QLatin1String(TriggerManager::kSelfSceneToken))
            ? rule_.sourceSceneName
            : rule_.targetSceneName;
        const OBSWeakSource targetWeak = findSceneWeakByName(targetName);
        secondaryCombo_->addItem(i18n::tr("Triggers.UI.EmptyRemoveOption"), QString());
        if (targetWeak) {
            InputLayerManager layerMgr(targetWeak);
            for (const auto &opt : layerMgr.availableSources()) {
                secondaryCombo_->addItem(QStringLiteral("%1 (%2)").arg(shortenLabel(opt.name, 20), opt.typeLabel),
                                         opt.name);
            }
        }
        if (!rule_.actionSecondaryName.isEmpty() &&
            secondaryCombo_->findData(rule_.actionSecondaryName) < 0) {
            secondaryCombo_->addItem(rule_.actionSecondaryName, rule_.actionSecondaryName);
        }
        setComboStringData(secondaryCombo_, rule_.actionSecondaryName);
    }

    void populateActionContextualCombos()
    {
        populateTargetCombo();
        populateSlotComboForAction();
        populateSubSlotComboForAction();
        populateModeComboForAction();
        populateSecondaryLayerSourceCombo();
    }

    void loadRuleToUi()
    {
        syncing_ = true;
        rule_.conditions = normalizedConditionsForRule(rule_);
        syncLegacyConditionFields();

        enabledCheck_->setChecked(rule_.enabled);
        if (rule_.maxActivations <= 0) {
            setComboData(limitCombo_, 0);
            customLimitSpin_->setValue(2);
            customLimitSpin_->hide();
        } else if (rule_.maxActivations == 1) {
            setComboData(limitCombo_, 1);
            customLimitSpin_->setValue(2);
            customLimitSpin_->hide();
        } else {
            setComboData(limitCombo_, kLimitModeCustom);
            customLimitSpin_->setValue(std::clamp(rule_.maxActivations, 1, 999999));
            customLimitSpin_->show();
        }
        applyCounterBadgeState(counterBadge_, rule_);

        populateSourceCombo();
        populateEventComboForSource();
        setComboData(playlistScopeCombo_, static_cast<int>(rule_.playlistScope));
        populatePlaylistItemsCombo();

        timeParamSpin_->setValue(std::clamp(static_cast<double>(rule_.timeParamMs) / 1000.0, 0.2, 3600.0));
        audioDbSpin_->setValue(std::clamp(rule_.audioThresholdDb, -60.0, 0.0));
        audioHoldSpin_->setValue(std::clamp(rule_.audioHoldMs, 40, 15000));

        setComboData(actionCombo_, static_cast<int>(rule_.actionKind));
        populateActionContextualCombos();

        valueDbSpin_->setValue(std::clamp(rule_.actionValueDb, -60.0, 0.0));
        durationSpin_->setValue(std::clamp(rule_.actionDurationMs, 50, 15000));

        const bool hasDelay = (rule_.delayMs > 0);
        delayEnabledCheck_->setChecked(hasDelay);
        delaySpin_->setValue(std::max(0, rule_.delayMs));
        cancelOnLeavePgmCheck_->setChecked(rule_.cancelDelayOnLeavePgm);

        rebuildConditionRows();
        updateContextualVisibility();
        syncing_ = false;
    }

    void updateContextualVisibility()
    {
        PlaylistController *pl = inputManager_ ? inputManager_->playlistController() : nullptr;
        const bool isPlaylistInput = (pl != nullptr) && pl->isPlaylistScene(rule_.sourceSceneName);

        const bool showPlScope = isPlaylistInput && TriggerManager::eventUsesPlaylistScope(rule_.eventKind);
        playlistScopeCombo_->setVisible(showPlScope);
        playlistItemCombo_->setVisible(showPlScope && rule_.playlistScope == PlaylistTriggerScope::SpecificItem);

        const bool showTime = TriggerManager::eventUsesTimeParam(rule_.eventKind);
        timeParamLabel_->setVisible(showTime);
        timeParamSpin_->setVisible(showTime);
        if (showTime) {
            if (rule_.eventKind == TriggerEventKind::OnMediaTimeRemaining) {
                timeParamLabel_->setText(i18n::tr("Triggers.UI.TimeRemainingLabel"));
            } else if (rule_.eventKind == TriggerEventKind::OnMediaTimestamp) {
                timeParamLabel_->setText(i18n::tr("Triggers.UI.TimeAtLabel"));
            } else {
                timeParamLabel_->setText(i18n::tr("Triggers.UI.TimeAfterLabel"));
            }
        }

        const bool showAudio = TriggerManager::eventUsesAudioParams(rule_.eventKind);
        audioDbLabel_->setVisible(showAudio);
        audioDbSpin_->setVisible(showAudio);
        audioHoldLabel_->setVisible(showAudio);
        audioHoldSpin_->setVisible(showAudio);
        if (showAudio) {
            audioDbLabel_->setText(rule_.eventKind == TriggerEventKind::OnAudioAboveDb
                                       ? i18n::tr("Triggers.UI.LevelAboveLabel")
                                       : i18n::tr("Triggers.UI.LevelBelowLabel"));
        }

        if (eventParamsWidget_) {
            eventParamsWidget_->setVisible(showPlScope || showTime || showAudio);
        }

        bool showTarget = TriggerManager::actionUsesTargetInput(rule_.actionKind);
        if (rule_.actionKind == TriggerActionKind::VideoOutputSetSource) {
            showTarget = (rule_.actionSubSlot == static_cast<int>(VideoOutputSourceKind::Input));
        } else if (rule_.actionKind == TriggerActionKind::VerticalSetSourceMode) {
            showTarget = (rule_.actionSubSlot == static_cast<int>(VerticalSourceMode::FixedInput));
        }
        targetCombo_->setVisible(showTarget);

        const bool showSlot = TriggerManager::actionUsesDskSlot(rule_.actionKind) ||
                              rule_.actionKind == TriggerActionKind::AudioBusMute ||
                              rule_.actionKind == TriggerActionKind::AudioRouteInputToBus ||
                              rule_.actionKind == TriggerActionKind::LayerSetVisible ||
                              rule_.actionKind == TriggerActionKind::LayerSetSource ||
                              rule_.actionKind == TriggerActionKind::PlaylistJumpToItem ||
                              rule_.actionKind == TriggerActionKind::VideoOutputSetSource ||
                              rule_.actionKind == TriggerActionKind::VideoOutputSetDsk ||
                              rule_.actionKind == TriggerActionKind::MultistreamSetTarget;
        slotCombo_->setVisible(showSlot);

        const bool showMode = TriggerManager::actionUsesModeToggle(rule_.actionKind);
        modeCombo_->setVisible(showMode);

        if (actionMainParamsWidget_) {
            actionMainParamsWidget_->setVisible(showTarget || showSlot || showMode);
        }

        const bool showSubSlot = (rule_.actionKind == TriggerActionKind::VideoOutputSetSource ||
                                  rule_.actionKind == TriggerActionKind::VideoOutputSetDsk ||
                                  rule_.actionKind == TriggerActionKind::VerticalSetFraming ||
                                  rule_.actionKind == TriggerActionKind::VerticalSetSourceMode);
        subSlotCombo_->setVisible(showSubSlot);

        const bool showSecondary = (rule_.actionKind == TriggerActionKind::LayerSetSource);
        secondaryCombo_->setVisible(showSecondary);

        const bool showValueDb = (rule_.actionKind == TriggerActionKind::AudioVolumeFadeInput);
        valueDbSpin_->setVisible(showValueDb);

        const bool showDur = (rule_.actionKind == TriggerActionKind::FadeToTarget ||
                              rule_.actionKind == TriggerActionKind::ReturnToPreviousPgmFade ||
                              rule_.actionKind == TriggerActionKind::AudioVolumeFadeInput);
        durationSpin_->setVisible(showDur);

        if (actionExtraWidget_) {
            actionExtraWidget_->setVisible(showSubSlot || showSecondary || showValueDb || showDur);
        }

        const bool delayChecked = delayEnabledCheck_ && delayEnabledCheck_->isChecked();
        if (delaySpin_) {
            delaySpin_->setEnabled(delayChecked);
        }
        if (cancelOnLeavePgmCheck_) {
            cancelOnLeavePgmCheck_->setEnabled(delayChecked);
        }

        for (size_t idx = 0; idx < condRows_.size() && idx < rule_.conditions.size(); ++idx) {
            const TriggerConditionItem &cond = rule_.conditions[idx];
            const ConditionRowWidgets &rw = condRows_[idx];
            if (rw.sceneCombo) {
                rw.sceneCombo->setVisible(TriggerManager::conditionNeedsScene(cond.kind));
            }
            if (rw.slotCombo) {
                rw.slotCombo->setVisible(TriggerManager::conditionNeedsDskSlot(cond.kind));
            }
        }
    }

    TriggerRule rule_;
    bool isNewRule_ = false;
    QPointer<TriggerManager> triggerManager_;
    QPointer<InputManager> inputManager_;
    bool syncing_ = false;
    bool applyingTheme_ = false;

    QCheckBox *enabledCheck_ = nullptr;
    QComboBox *sourceCombo_ = nullptr;
    QComboBox *limitCombo_ = nullptr;
    QSpinBox *customLimitSpin_ = nullptr;
    QLabel *counterBadge_ = nullptr;

    QComboBox *eventCombo_ = nullptr;
    QWidget *eventParamsWidget_ = nullptr;
    QComboBox *playlistScopeCombo_ = nullptr;
    QComboBox *playlistItemCombo_ = nullptr;
    QLabel *timeParamLabel_ = nullptr;
    QDoubleSpinBox *timeParamSpin_ = nullptr;
    QLabel *audioDbLabel_ = nullptr;
    QDoubleSpinBox *audioDbSpin_ = nullptr;
    QLabel *audioHoldLabel_ = nullptr;
    QSpinBox *audioHoldSpin_ = nullptr;

    QComboBox *actionCombo_ = nullptr;
    QWidget *actionMainParamsWidget_ = nullptr;
    QComboBox *targetCombo_ = nullptr;
    QComboBox *slotCombo_ = nullptr;
    QComboBox *modeCombo_ = nullptr;

    QWidget *actionExtraWidget_ = nullptr;
    QComboBox *subSlotCombo_ = nullptr;
    QComboBox *secondaryCombo_ = nullptr;
    QDoubleSpinBox *valueDbSpin_ = nullptr;
    QSpinBox *durationSpin_ = nullptr;

    QCheckBox *delayEnabledCheck_ = nullptr;
    QSpinBox *delaySpin_ = nullptr;
    QCheckBox *cancelOnLeavePgmCheck_ = nullptr;

    QPushButton *addCondBtn_ = nullptr;
    QWidget *condRowsContainer_ = nullptr;
    QVBoxLayout *condListLayout_ = nullptr;
    QLabel *noCondHintLabel_ = nullptr;
    std::vector<QWidget *> condBlockWidgets_;
    std::vector<ConditionRowWidgets> condRows_;

    QPushButton *confirmBtn_ = nullptr;
};

} // namespace

class TriggerRuleCardWidget final : public QFrame {
public:
    struct Callbacks {
        std::function<void(const TriggerRule &)> onQuickToggle;
        std::function<void(const QString &)> onEdit;
        std::function<void(const QString &)> onReset;
        std::function<void(const QString &)> onTest;
        std::function<void(const QString &)> onDelete;
        std::function<void(const QString &, bool)> onSetCycleLoopAllowed;
        std::function<void(TriggerRuleCardWidget *)> onDragStarted;
        std::function<void(TriggerRuleCardWidget *, const QPoint &)> onDragMoved;
        std::function<void(TriggerRuleCardWidget *, const QPoint &)> onDragFinished;
    };

    TriggerRuleCardWidget(const TriggerRule &rule,
                          bool showSourceChip,
                          TriggerManager *triggerManager,
                          InputManager *inputManager,
                          Callbacks callbacks,
                          QWidget *parent = nullptr)
        : QFrame(parent),
          rule_(rule),
          showSourceChip_(showSourceChip),
          triggerManager_(triggerManager),
          inputManager_(inputManager),
          callbacks_(std::move(callbacks))
    {
        setObjectName(QStringLiteral("TriggerRuleCard"));
        setCursor(Qt::OpenHandCursor);
        setupUi();
        syncRule(rule);
    }

    const QString &ruleId() const { return rule_.id; }

    void setAltRow(bool altRow)
    {
        if (property("altRow").toBool() == altRow) {
            return;
        }
        setProperty("altRow", altRow);
        ThemeStyle::repolish(this);
    }

    void setLocatedHighlight(bool highlighted)
    {
        if (property("located").toBool() == highlighted) {
            return;
        }
        setProperty("located", highlighted);
        ThemeStyle::repolish(this);
    }

    void setShowSourceChip(bool show)
    {
        if (showSourceChip_ == show) {
            return;
        }
        showSourceChip_ = show;
        if (sourceChip_) {
            sourceChip_->setVisible(showSourceChip_);
        }
    }

    void syncRule(const TriggerRule &liveRule)
    {
        syncing_ = true;
        rule_ = liveRule;

        if (enabledCheck_) {
            const QSignalBlocker blocker(enabledCheck_);
            enabledCheck_->setChecked(rule_.enabled);
        }

        const QString catProp = eventCategoryId(rule_.eventKind);
        if (property("cat").toString() != catProp) {
            setProperty("cat", catProp);
            ThemeStyle::repolish(this);
        }

        const bool disabledProp = !rule_.enabled;
        if (property("disabledRule").toBool() != disabledProp) {
            setProperty("disabledRule", disabledProp);
            ThemeStyle::repolish(this);
        }

        if (sourceChip_) {
            sourceChip_->setText(shortenLabel(rule_.sourceSceneName, 20));
            sourceChip_->setToolTip(rule_.sourceSceneName);
            sourceChip_->setVisible(showSourceChip_);
        }

        const QString eventSummary = formatEventSummary(rule_, inputManager_.data());
        if (eventChip_) {
            eventChip_->setText(shortenLabel(eventSummary, 34));
            eventChip_->setToolTip(eventSummary);
            if (eventChip_->property("cat").toString() != catProp) {
                eventChip_->setProperty("cat", catProp);
                ThemeStyle::repolish(eventChip_);
            }
        }

        QString actionTitle;
        QString actionDetail;
        formatActionSummary(rule_, triggerManager_.data(), inputManager_.data(), actionTitle, actionDetail);
        if (actionTitleLabel_) {
            actionTitleLabel_->setText(shortenLabel(actionTitle, 32));
        }
        if (actionDetailLabel_) {
            actionDetailLabel_->setText(
                actionDetail.isEmpty() ? QString() : shortenLabel(actionDetail, 44));
        }

        if (delayChip_) {
            const bool hasDelay = (rule_.delayMs > 0);
            delayChip_->setVisible(hasDelay);
            if (hasDelay) {
                delayChip_->setText(i18n::trFmt("Triggers.UI.DelayChip", formatDurationCompact(rule_.delayMs)));
                delayChip_->setToolTip(rule_.cancelDelayOnLeavePgm
                                           ? i18n::tr("Triggers.UI.CancelOnLeavePgmTip")
                                           : i18n::tr("Triggers.UI.DelayLabel"));
            } else {
                delayChip_->setToolTip(QString());
            }
        }

        const std::vector<TriggerConditionItem> conds = normalizedConditionsForRule(rule_);
        if (condChip_) {
            const bool hasConds = !conds.empty();
            condChip_->setVisible(hasConds);
            if (hasConds) {
                condChip_->setText(i18n::trFmt("Triggers.UI.CondChip", static_cast<int>(conds.size())));
                condChip_->setToolTip(formatConditionsTooltip(rule_));
            } else {
                condChip_->setToolTip(QString());
            }
        }

        applyCounterBadgeState(counterBadge_, rule_);
        if (resetBtn_) {
            resetBtn_->setEnabled(rule_.activationCount > 0);
        }

        QString cardTip = QStringLiteral("[%1] %2 -> %3").arg(rule_.sourceSceneName, eventSummary, actionTitle);
        if (!actionDetail.isEmpty()) {
            cardTip += QStringLiteral(" (%1)").arg(actionDetail);
        }
        setToolTip(cardTip);

        updateLoopBanner();
        syncing_ = false;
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
        auto *mainLayout = new QVBoxLayout(this);
        mainLayout->setContentsMargins(10, 7, 10, 7);
        mainLayout->setSpacing(6);

        // Linha única escaneável: [⋮⋮] [✓] [Input?] [Quando] → Ação · Alvo [Delay] [Cond ×N] [Contador] [Editar] [↺] [Testar] [Excluir]
        auto *row = new QHBoxLayout();
        row->setContentsMargins(0, 0, 0, 0);
        row->setSpacing(7);

        dragGripLabel_ = new QLabel(QStringLiteral("\u22EE\u22EE"), this);
        dragGripLabel_->setObjectName(QStringLiteral("RuleDragGrip"));
        dragGripLabel_->setToolTip(i18n::tr("Triggers.UI.DragReorderTip"));
        dragGripLabel_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        row->addWidget(dragGripLabel_);

        enabledCheck_ = new QCheckBox(this);
        enabledCheck_->setToolTip(i18n::tr("Common.Active"));
        connect(enabledCheck_, &QCheckBox::toggled, this, [this](bool checked) {
            if (syncing_) {
                return;
            }
            rule_.enabled = checked;
            setProperty("disabledRule", !rule_.enabled);
            ThemeStyle::repolish(this);
            if (callbacks_.onQuickToggle) {
                callbacks_.onQuickToggle(rule_);
            }
        });
        row->addWidget(enabledCheck_);

        sourceChip_ = new QLabel(this);
        sourceChip_->setObjectName(QStringLiteral("SourceChip"));
        sourceChip_->setVisible(showSourceChip_);
        row->addWidget(sourceChip_);

        eventChip_ = new QLabel(this);
        eventChip_->setObjectName(QStringLiteral("EventChip"));
        row->addWidget(eventChip_);

        arrowLabel_ = new QLabel(QStringLiteral("\u2192"), this);
        arrowLabel_->setObjectName(QStringLiteral("RuleArrowLabel"));
        row->addWidget(arrowLabel_);

        actionTitleLabel_ = new QLabel(this);
        actionTitleLabel_->setObjectName(QStringLiteral("RuleTitleLabel"));
        row->addWidget(actionTitleLabel_);

        actionDetailLabel_ = new QLabel(this);
        actionDetailLabel_->setObjectName(QStringLiteral("RuleDetailLabel"));
        actionDetailLabel_->setMinimumWidth(0);
        actionDetailLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        row->addWidget(actionDetailLabel_, 1);

        delayChip_ = new QLabel(this);
        delayChip_->setObjectName(QStringLiteral("DelayChip"));
        delayChip_->setVisible(false);
        row->addWidget(delayChip_);

        condChip_ = new QLabel(this);
        condChip_->setObjectName(QStringLiteral("CondChip"));
        condChip_->setVisible(false);
        row->addWidget(condChip_);

        counterBadge_ = new QLabel(this);
        counterBadge_->setObjectName(QStringLiteral("TriggerCounterBadge"));
        counterBadge_->setAlignment(Qt::AlignCenter);
        counterBadge_->setMinimumWidth(86);
        row->addWidget(counterBadge_);

        editBtn_ = new QPushButton(i18n::tr("Triggers.UI.EditBtn"), this);
        editBtn_->setObjectName(QStringLiteral("RuleEditBtn"));
        editBtn_->setCursor(Qt::PointingHandCursor);
        editBtn_->setFixedHeight(25);
        editBtn_->setToolTip(i18n::tr("Triggers.UI.EditTip"));
        connect(editBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onEdit) {
                callbacks_.onEdit(rule_.id);
            }
        });
        row->addWidget(editBtn_);

        resetBtn_ = new QPushButton(QStringLiteral("\u21BA"), this);
        resetBtn_->setObjectName(QStringLiteral("RuleResetBtn"));
        resetBtn_->setCursor(Qt::PointingHandCursor);
        resetBtn_->setFixedSize(28, 25);
        resetBtn_->setToolTip(i18n::tr("Triggers.UI.ResetCounterTip"));
        connect(resetBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onReset) {
                callbacks_.onReset(rule_.id);
            }
        });
        row->addWidget(resetBtn_);

        testBtn_ = new QPushButton(i18n::tr("Common.Test"), this);
        testBtn_->setObjectName(QStringLiteral("RuleTestBtn"));
        testBtn_->setCursor(Qt::PointingHandCursor);
        testBtn_->setFixedHeight(25);
        testBtn_->setToolTip(i18n::tr("Triggers.UI.TestTip"));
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
        deleteBtn_->setToolTip(i18n::tr("Triggers.UI.DeleteTip"));
        connect(deleteBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onDelete) {
                callbacks_.onDelete(rule_.id);
            }
        });
        row->addWidget(deleteBtn_);

        mainLayout->addLayout(row);

        // Faixa inline de alerta de Loop
        loopAlertFrame_ = new QFrame(this);
        loopAlertFrame_->setObjectName(QStringLiteral("LoopAlertBanner"));
        loopAlertFrame_->setProperty("loopState", QStringLiteral("blocked"));
        auto *loopRow = new QHBoxLayout(loopAlertFrame_);
        loopRow->setContentsMargins(10, 6, 10, 6);
        loopRow->setSpacing(8);

        loopAlertLabel_ = new QLabel(loopAlertFrame_);
        loopAlertLabel_->setObjectName(QStringLiteral("LoopAlertLabel"));
        loopAlertLabel_->setWordWrap(true);
        loopAlertLabel_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        loopRow->addWidget(loopAlertLabel_, 1);

        allowLoopBtn_ = new QPushButton(loopAlertFrame_);
        allowLoopBtn_->setObjectName(QStringLiteral("LoopActionBtn"));
        allowLoopBtn_->setCursor(Qt::PointingHandCursor);
        connect(allowLoopBtn_, &QPushButton::clicked, this, [this]() {
            if (callbacks_.onSetCycleLoopAllowed) {
                callbacks_.onSetCycleLoopAllowed(rule_.id, !lastCycleAllowed_);
            }
        });
        loopRow->addWidget(allowLoopBtn_);

        disableLoopRuleBtn_ = new QPushButton(i18n::tr("Triggers.UI.DisableRuleBtn"), loopAlertFrame_);
        disableLoopRuleBtn_->setObjectName(QStringLiteral("LoopDisableBtn"));
        disableLoopRuleBtn_->setCursor(Qt::PointingHandCursor);
        connect(disableLoopRuleBtn_, &QPushButton::clicked, this, [this]() {
            rule_.enabled = false;
            if (enabledCheck_) {
                const QSignalBlocker blocker(enabledCheck_);
                enabledCheck_->setChecked(false);
            }
            setProperty("disabledRule", true);
            ThemeStyle::repolish(this);
            updateLoopBanner();
            if (callbacks_.onQuickToggle) {
                callbacks_.onQuickToggle(rule_);
            }
        });
        loopRow->addWidget(disableLoopRuleBtn_);

        loopAlertFrame_->hide();
        mainLayout->addWidget(loopAlertFrame_);
    }

    void updateLoopBanner()
    {
        if (!loopAlertFrame_ || !loopAlertLabel_ || !allowLoopBtn_ || !disableLoopRuleBtn_) {
            return;
        }
        const TriggerCycleInfo cyc = triggerManager_
            ? triggerManager_->detectCycleForRule(rule_.id)
            : TriggerCycleInfo{};
        if (!cyc.hasCycle) {
            loopAlertFrame_->hide();
            return;
        }
        lastCycleAllowed_ = cyc.allAllowed;
        const QString pathStr = cyc.path.join(QStringLiteral(" \u2192 "));
        loopAlertFrame_->setProperty("loopState", cyc.allAllowed ? QStringLiteral("allowed") : QStringLiteral("blocked"));
        loopAlertLabel_->setText(cyc.allAllowed
            ? i18n::trFmt("Triggers.UI.LoopDetectedAllowed", pathStr)
            : i18n::trFmt("Triggers.UI.LoopDetectedBlocked", pathStr));
        allowLoopBtn_->setText(cyc.allAllowed
            ? i18n::tr("Triggers.UI.BlockLoopBtn")
            : i18n::tr("Triggers.UI.AllowLoopBtn"));
        disableLoopRuleBtn_->setVisible(!cyc.allAllowed);
        ThemeStyle::repolish(loopAlertFrame_);
        ThemeStyle::repolish(loopAlertLabel_);
        loopAlertFrame_->show();
    }

    TriggerRule rule_;
    bool showSourceChip_ = true;
    QPointer<TriggerManager> triggerManager_;
    QPointer<InputManager> inputManager_;
    Callbacks callbacks_;
    bool syncing_ = false;

    QLabel *dragGripLabel_ = nullptr;
    QCheckBox *enabledCheck_ = nullptr;
    QLabel *sourceChip_ = nullptr;
    QLabel *eventChip_ = nullptr;
    QLabel *arrowLabel_ = nullptr;
    QLabel *actionTitleLabel_ = nullptr;
    QLabel *actionDetailLabel_ = nullptr;
    QLabel *delayChip_ = nullptr;
    QLabel *condChip_ = nullptr;
    QLabel *counterBadge_ = nullptr;
    QPushButton *editBtn_ = nullptr;
    QPushButton *resetBtn_ = nullptr;
    QPushButton *testBtn_ = nullptr;
    QPushButton *deleteBtn_ = nullptr;

    QFrame *loopAlertFrame_ = nullptr;
    QLabel *loopAlertLabel_ = nullptr;
    QPushButton *allowLoopBtn_ = nullptr;
    QPushButton *disableLoopRuleBtn_ = nullptr;
    bool lastCycleAllowed_ = false;

    bool leftPressed_ = false;
    bool dragging_ = false;
    QPoint dragStartGlobalPos_;
};

TriggerManagerDialog::TriggerManagerDialog(TriggerManager *triggerManager,
                                           InputManager *inputManager,
                                           QWidget *parent)
    : QDialog(parent),
      triggerManager_(triggerManager),
      inputManager_(inputManager)
{
    setWindowTitle(i18n::tr("Triggers.UI.WindowTitle"));
    ThemeStyle::applyAppIcon(this);
    resize(1160, 720);
    setMinimumSize(920, 560);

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

    if (triggerManager_) {
        connect(triggerManager_, &TriggerManager::triggersChanged,
                this, &TriggerManagerDialog::onTriggersChanged);
        connect(triggerManager_, &TriggerManager::logsChanged,
                this, &TriggerManagerDialog::onLogsChanged);
    }
    if (inputManager_) {
        connect(inputManager_, &InputManager::inputsChanged,
                this, &TriggerManagerDialog::onTriggersChanged);
    }

    refreshAll();
}

void TriggerManagerDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyStyle();
    }
}

void TriggerManagerDialog::setupUi()
{
    auto *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                                   ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    rootLayout->setSpacing(9);

    // Barra superior mestre
    auto *topBar = new QHBoxLayout();
    topBar->setSpacing(8);

    globalToggleBtn_ = new QPushButton(this);
    globalToggleBtn_->setObjectName(QStringLiteral("GlobalToggleBtn"));
    globalToggleBtn_->setCheckable(true);
    globalToggleBtn_->setCursor(Qt::PointingHandCursor);
    connect(globalToggleBtn_, &QPushButton::clicked, this, &TriggerManagerDialog::onGlobalToggleClicked);
    topBar->addWidget(globalToggleBtn_);

    summaryLabel_ = new QLabel(this);
    summaryLabel_->setObjectName(QStringLiteral("TriggerSummaryLabel"));
    topBar->addWidget(summaryLabel_);

    topBar->addStretch();

    resetAllBtn_ = new QPushButton(i18n::tr("Triggers.UI.ResetAllCounters"), this);
    resetAllBtn_->setObjectName(QStringLiteral("ResetAllBtn"));
    resetAllBtn_->setCursor(Qt::PointingHandCursor);
    resetAllBtn_->setToolTip(i18n::tr("Triggers.UI.ResetAllCountersTip"));
    connect(resetAllBtn_, &QPushButton::clicked, this, [this]() {
        if (triggerManager_) {
            triggerManager_->resetAllCounts();
        }
    });
    topBar->addWidget(resetAllBtn_);

    addRuleBtn_ = new QPushButton(i18n::tr("Triggers.UI.NewTrigger"), this);
    addRuleBtn_->setObjectName(QStringLiteral("AddRuleBtn"));
    addRuleBtn_->setCursor(Qt::PointingHandCursor);
    connect(addRuleBtn_, &QPushButton::clicked, this, &TriggerManagerDialog::onAddTriggerClicked);
    topBar->addWidget(addRuleBtn_);

    rootLayout->addLayout(topBar);

    // Divisor principal: Painel Lateral (Inputs) + Lista escaneável de Triggers
    auto *splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setChildrenCollapsible(false);

    auto *leftPanel = new QWidget(splitter);
    leftPanel->setMinimumWidth(205);
    leftPanel->setMaximumWidth(270);
    auto *leftLayout = new QVBoxLayout(leftPanel);
    leftLayout->setContentsMargins(0, 0, 4, 0);
    leftLayout->setSpacing(6);

    auto *sideTitle = new QLabel(i18n::tr("Triggers.UI.FilterByInput"), leftPanel);
    sideTitle->setObjectName(QStringLiteral("MutedLabel"));
    leftLayout->addWidget(sideTitle);

    sidebarList_ = new QListWidget(leftPanel);
    sidebarList_->setObjectName(QStringLiteral("TriggerSidebarList"));
    connect(sidebarList_, &QListWidget::itemSelectionChanged,
            this, &TriggerManagerDialog::onInputFilterSelected);
    leftLayout->addWidget(sidebarList_, 1);

    inputControlBar_ = new QWidget(leftPanel);
    auto *inCtrlLayout = new QHBoxLayout(inputControlBar_);
    inCtrlLayout->setContentsMargins(0, 0, 0, 0);
    inCtrlLayout->setSpacing(6);

    inputToggleBtn_ = new QPushButton(inputControlBar_);
    inputToggleBtn_->setObjectName(QStringLiteral("InputToggleBtn"));
    inputToggleBtn_->setCheckable(true);
    inputToggleBtn_->setCursor(Qt::PointingHandCursor);
    connect(inputToggleBtn_, &QPushButton::clicked, this, &TriggerManagerDialog::onInputToggleClicked);
    inCtrlLayout->addWidget(inputToggleBtn_, 1);

    inputResetBtn_ = new QPushButton(i18n::tr("Common.Reset"), inputControlBar_);
    inputResetBtn_->setCursor(Qt::PointingHandCursor);
    connect(inputResetBtn_, &QPushButton::clicked, this, [this]() {
        if (triggerManager_ && !filterSceneName_.isEmpty()) {
            triggerManager_->resetInputCounts(filterSceneName_);
        }
    });
    inCtrlLayout->addWidget(inputResetBtn_);

    leftLayout->addWidget(inputControlBar_);
    splitter->addWidget(leftPanel);

    // Painel Direito: Banner de confirmação + Scroll dos cards 1-linha
    auto *rightPanel = new QWidget(splitter);
    auto *rightLayout = new QVBoxLayout(rightPanel);
    rightLayout->setContentsMargins(0, 0, 0, 0);
    rightLayout->setSpacing(6);

    locateBanner_ = new QLabel(rightPanel);
    locateBanner_->setObjectName(QStringLiteral("LocateBanner"));
    locateBanner_->setWordWrap(true);
    locateBanner_->setVisible(false);
    rightLayout->addWidget(locateBanner_);

    auto *scroll = new QScrollArea(rightPanel);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    rulesScrollArea_ = scroll;

    rulesContainer_ = new QWidget(scroll);
    rulesLayout_ = new QVBoxLayout(rulesContainer_);
    rulesLayout_->setContentsMargins(4, 2, 4, 4);
    rulesLayout_->setSpacing(5);

    dropIndicator_ = new QFrame(rulesContainer_);
    dropIndicator_->setObjectName(QStringLiteral("TriggerDropIndicator"));
    dropIndicator_->setFixedHeight(3);
    dropIndicator_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    dropIndicator_->hide();

    emptyRulesLabel_ = new QLabel(
        i18n::tr("Triggers.UI.EmptyFilterHint"),
        rulesContainer_);
    emptyRulesLabel_->setObjectName(QStringLiteral("EmptyRulesLabel"));
    emptyRulesLabel_->setAlignment(Qt::AlignCenter);
    rulesLayout_->addWidget(emptyRulesLabel_);
    rulesLayout_->addStretch();

    scroll->setWidget(rulesContainer_);
    rightLayout->addWidget(scroll, 1);

    splitter->addWidget(rightPanel);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);

    rootLayout->addWidget(splitter, 1);

    // Rodapé: Log Ao Vivo + Fechar
    auto *logHeader = new QHBoxLayout();
    auto *logTitle = new QLabel(i18n::tr("Triggers.UI.LiveHistoryLabel"), this);
    logTitle->setObjectName(QStringLiteral("MutedLabel"));
    logHeader->addWidget(logTitle);
    logHeader->addStretch();

    clearLogBtn_ = new QPushButton(i18n::tr("Common.ClearLog"), this);
    clearLogBtn_->setCursor(Qt::PointingHandCursor);
    clearLogBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    connect(clearLogBtn_, &QPushButton::clicked, this, [this]() {
        if (triggerManager_) {
            triggerManager_->clearLogs();
        }
    });
    logHeader->addWidget(clearLogBtn_);
    rootLayout->addLayout(logHeader);

    logList_ = new QListWidget(this);
    logList_->setObjectName(QStringLiteral("TriggerLogList"));
    logList_->setFixedHeight(80);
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

void TriggerManagerDialog::applyStyle()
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
        "QLabel#TriggerSummaryLabel { color: %1; font-size: 12px; font-weight: 600; }"
        "QLabel#EmptyRulesLabel { color: %2; font-size: 12px; padding: 36px; border: 1px dashed %3; border-radius: 6px; }"
        "QLabel#LocateBanner { background-color: %4; color: %5; border: 1px solid %6; border-radius: 5px; padding: 5px 10px; font-size: 11px; font-weight: bold; }"
        "QListWidget#TriggerLogList { font-family: monospace; font-size: 11px; }"
    ).arg(t.textSecondary, t.textMuted, t.borderDefault, info.bg, info.fg, info.border);

    // Cartões escaneáveis de 1 linha com zebra alternada + faixa lateral por categoria + hover + destaque localizado
    qss += QStringLiteral(
        "QFrame#TriggerRuleCard { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
        "QFrame#TriggerRuleCard[altRow=\"true\"] { background-color: %3; }"
        "QFrame#TriggerRuleCard:hover { border-color: %4; }"
        "QFrame#TriggerRuleCard[cat=\"pgm\"] { border-left: 3px solid #e53935; }"
        "QFrame#TriggerRuleCard[cat=\"pvw\"] { border-left: 3px solid #2ecc71; }"
        "QFrame#TriggerRuleCard[cat=\"media\"] { border-left: 3px solid #a855f7; }"
        "QFrame#TriggerRuleCard[cat=\"audio\"] { border-left: 3px solid #0ea5e9; }"
        "QFrame#TriggerRuleCard[dragging=\"true\"] { border: 1px dashed %5; }"
        "QFrame#TriggerRuleCard[located=\"true\"] { background-color: %6; border: 2px solid %7; }"
    ).arg(t.bgSurface, t.borderSubtle, t.bgSurfaceRaised, t.borderStrong, t.accentBorder,
          info.bg, t.accent);

    qss += QStringLiteral(
        "QLabel#RuleDragGrip { color: %1; font-size: 13px; font-weight: bold; padding-right: 2px; background: transparent; }"
        "QLabel#RuleArrowLabel { color: %1; font-size: 12px; font-weight: bold; background: transparent; }"
        "QLabel#RuleTitleLabel { color: %2; font-size: 12px; font-weight: 700; }"
        "QLabel#RuleDetailLabel { color: %3; font-size: 11px; }"
        "QFrame#TriggerRuleCard[disabledRule=\"true\"] QLabel#RuleTitleLabel { color: %1; }"
        "QFrame#TriggerRuleCard[disabledRule=\"true\"] QLabel#RuleDetailLabel { color: %1; }"
        "QFrame#TriggerRuleCard[disabledRule=\"true\"] QLabel#SourceChip { color: %1; }"
        "QFrame#TriggerRuleCard[disabledRule=\"true\"] QLabel#EventChip { color: %1; }"
        "QFrame#TriggerDropIndicator { background-color: %4; border-radius: 1px; }"
    ).arg(t.textMuted, t.textPrimary, t.textSecondary, t.accent);

    qss += QStringLiteral(
        "QLabel#SourceChip { background-color: %1; color: %2; border: 1px solid %3; border-radius: 4px; padding: 2px 7px; font-size: 11px; font-weight: 700; }"
        "QLabel#EventChip { background-color: %4; color: %5; border: 1px solid %6; border-radius: 4px; padding: 2px 7px; font-size: 11px; font-weight: 600; }"
        "QLabel#DelayChip { background-color: %7; color: %8; border: 1px solid %9; border-radius: 4px; padding: 2px 6px; font-size: 10px; font-weight: 700; }"
        "QLabel#CondChip { background-color: %10; color: %11; border: 1px solid %12; border-radius: 4px; padding: 2px 6px; font-size: 10px; font-weight: 700; }"
    ).arg(t.bgInput, t.textPrimary, t.borderDefault,
          t.accentSubtleBg, t.accentSubtleFg, t.accentSubtleBorder,
          warn.bg, warn.fg, warn.border,
          info.bg, info.fg, info.border);

    qss += QStringLiteral(
        "QPushButton#GlobalToggleBtn { padding: 5px 12px; font-weight: bold; }"
        "QPushButton#GlobalToggleBtn:checked, QPushButton#InputToggleBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#GlobalToggleBtn:!checked, QPushButton#InputToggleBtn:!checked { background-color: %4; border-color: %5; color: %6; }"
        "QPushButton#AddRuleBtn { background-color: %7; border-color: %8; color: %9; font-weight: bold; padding: 5px 12px; }"
        "QPushButton#AddRuleBtn:hover { background-color: %10; }"
    ).arg(ok.bg, ok.border, ok.fg, warn.bg, warn.border, warn.fg,
          t.accent, t.accentBorder, t.accentText, t.accentHover);

    qss += QStringLiteral(
        "QPushButton#RuleEditBtn { background-color: %1; border-color: %2; color: %3; padding: 3px 10px; font-weight: 600; }"
        "QPushButton#RuleResetBtn { background-color: %1; border-color: %2; color: %3; padding: 2px; font-weight: bold; }"
        "QPushButton#RuleTestBtn { background-color: %4; border-color: %5; color: %6; padding: 3px 9px; }"
        "QPushButton#RuleDeleteBtn { background-color: %7; border-color: %8; color: %9; padding: 3px 8px; }"
        "QPushButton#RuleDeleteBtn:hover:enabled { background-color: %8; color: %10; }"
    ).arg(t.bgButton, t.borderDefault, t.textPrimary,
          info.bg, info.border, info.fg,
          danger.bg, danger.border, danger.fg, t.accentText);

    qss += QStringLiteral(
        "QLabel#TriggerCounterBadge { border-radius: 4px; font-size: 10px; font-weight: bold; padding: 2px 6px; }"
        "QLabel#TriggerCounterBadge[badgeTone=\"info\"] { background-color: %1; color: %2; border: 1px solid %3; }"
        "QLabel#TriggerCounterBadge[badgeTone=\"warning\"] { background-color: %4; color: %5; border: 1px solid %6; }"
        "QLabel#TriggerCounterBadge[badgeTone=\"success\"] { background-color: %7; color: %8; border: 1px solid %9; }"
    ).arg(info.bg, info.fg, info.border, warn.bg, warn.fg, warn.border, ok.bg, ok.fg, ok.border);

    qss += QStringLiteral(
        "QFrame#LoopAlertBanner { border-radius: 4px; }"
        "QFrame#LoopAlertBanner[loopState=\"blocked\"] { background-color: %1; border: 1px solid %2; }"
        "QFrame#LoopAlertBanner[loopState=\"allowed\"] { background-color: %3; border: 1px solid %4; }"
        "QLabel#LoopAlertLabel { background: transparent; font-size: 11px; font-weight: 600; color: %5; }"
        "QFrame#LoopAlertBanner[loopState=\"allowed\"] QLabel#LoopAlertLabel { color: %6; }"
        "QPushButton#LoopActionBtn, QPushButton#LoopDisableBtn { padding: 3px 10px; font-weight: 600; }"
        "QPushButton#LoopDisableBtn { background-color: %7; border-color: %8; color: %9; }"
    ).arg(warn.bg, warn.border, info.bg, info.border, warn.fg, info.fg, danger.bg, danger.border, danger.fg);

    setStyleSheet(qss);
    refreshLogsArea();
}

void TriggerManagerDialog::openGlobalOverview()
{
    selectFilterScene(QString());
    show();
    raise();
    activateWindow();
}

void TriggerManagerDialog::openForInput(const QString &sceneName)
{
    selectFilterScene(sceneName);
    show();
    raise();
    activateWindow();
}

void TriggerManagerDialog::selectFilterScene(const QString &sceneName)
{
    filterSceneName_ = sceneName;
    refreshAll();
}

void TriggerManagerDialog::clearLocatedHighlight()
{
    highlightedRuleId_.clear();
    for (TriggerRuleCardWidget *c : ruleCards_) {
        if (c) {
            c->setLocatedHighlight(false);
        }
    }
}

void TriggerManagerDialog::showLocatedRule(const QString &ruleId, const QString &bannerText)
{
    clearLocatedHighlight();
    highlightedRuleId_ = ruleId;

    for (TriggerRuleCardWidget *c : ruleCards_) {
        if (c && c->ruleId() == ruleId) {
            c->setLocatedHighlight(true);
            if (rulesScrollArea_) {
                rulesScrollArea_->ensureWidgetVisible(c, 16, 40);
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

void TriggerManagerDialog::locateAndRevealRule(const QString &ruleId,
                                                 const QString &sourceSceneName,
                                                 const QString &bannerText)
{
    if (ruleId.isEmpty()) {
        return;
    }

    if (!filterSceneName_.isEmpty() && !sourceSceneName.isEmpty() && filterSceneName_ != sourceSceneName) {
        filterSceneName_ = sourceSceneName;
        refreshSidebar();
        refreshRulesArea();
    }

    showLocatedRule(ruleId, bannerText);
}

void TriggerManagerDialog::openRuleEditor(const QString &existingRuleId)
{
    if (!triggerManager_ || editorOpen_) {
        return;
    }

    const bool isNew = existingRuleId.isEmpty();
    if (isNew && !triggerManager_->canAddNewRule()) {
        LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Triggers"));
        return;
    }
    TriggerRule draft;
    if (isNew) {
        const QStringList inputs = collectAllInputNames(inputManager_.data());
        if (inputs.isEmpty()) {
            return;
        }
        draft.sourceSceneName = filterSceneName_.isEmpty() ? inputs.first() : filterSceneName_;
        draft.enabled = true;
        const std::vector<TriggerEventKind> supported = triggerManager_->supportedEventsForScene(draft.sourceSceneName);
        draft.eventKind = supported.empty() ? TriggerEventKind::OnProgramIn : supported.front();
        draft.actionKind = TriggerActionKind::CutToTarget;
        draft.targetSceneName = QString();
    } else {
        draft = triggerManager_->ruleById(existingRuleId);
        if (draft.id.isEmpty()) {
            return;
        }
    }

    editorOpen_ = true;
    TriggerRuleEditorDialog dlg(draft, isNew, triggerManager_.data(), inputManager_.data(), this);
    const int execResult = dlg.exec();
    editorOpen_ = false;

    if (execResult != QDialog::Accepted) {
        return;
    }

    const TriggerRule edited = dlg.resultRule();
    if (isNew) {
        const QString newId = triggerManager_->addRule(edited);
        const QString summary = QStringLiteral("%1 \u2192 %2")
                                    .arg(shortenLabel(edited.sourceSceneName, 18),
                                         shortenLabel(TriggerManager::actionDisplayName(edited.actionKind), 28));
        const QString banner = i18n::trFmt("Triggers.UI.CreatedBanner", summary);
        QPointer<TriggerManagerDialog> guard(this);
        QTimer::singleShot(0, this, [guard, newId, src = edited.sourceSceneName, banner]() {
            if (guard) {
                guard->locateAndRevealRule(newId, src, banner);
            }
        });
    } else {
        triggerManager_->updateRule(edited);
        QPointer<TriggerManagerDialog> guard(this);
        QTimer::singleShot(0, this, [guard, id = edited.id, src = edited.sourceSceneName]() {
            if (guard) {
                guard->locateAndRevealRule(id, src, QString());
            }
        });
    }
}

void TriggerManagerDialog::onTriggersChanged()
{
    if (!triggerManager_) {
        return;
    }

    const std::vector<TriggerRule> visibleRules = filterSceneName_.isEmpty()
        ? triggerManager_->rules()
        : triggerManager_->rulesForScene(filterSceneName_);

    bool sameIds = (visibleRules.size() == ruleCards_.size());
    if (sameIds) {
        for (size_t i = 0; i < visibleRules.size(); ++i) {
            if (visibleRules[i].id != ruleCards_[i]->ruleId()) {
                sameIds = false;
                break;
            }
        }
    }

    if (localEditInProgress_ || sameIds) {
        refreshSidebar();
        const bool showSource = filterSceneName_.isEmpty();
        for (size_t i = 0; i < std::min(visibleRules.size(), ruleCards_.size()); ++i) {
            if (visibleRules[i].id == ruleCards_[i]->ruleId()) {
                ruleCards_[i]->setShowSourceChip(showSource);
                ruleCards_[i]->syncRule(visibleRules[i]);
                ruleCards_[i]->setAltRow((i % 2) == 1);
            }
        }
        return;
    }

    refreshAll();
}

void TriggerManagerDialog::onLogsChanged()
{
    refreshLogsArea();
}

void TriggerManagerDialog::onGlobalToggleClicked(bool checked)
{
    if (triggerManager_) {
        triggerManager_->setGlobalEnabled(checked);
    }
}

void TriggerManagerDialog::onInputToggleClicked(bool checked)
{
    if (triggerManager_ && !filterSceneName_.isEmpty()) {
        triggerManager_->setInputTriggersEnabled(filterSceneName_, checked);
    }
}

void TriggerManagerDialog::onInputFilterSelected()
{
    if (buildingSidebar_ || !sidebarList_) {
        return;
    }
    QListWidgetItem *item = sidebarList_->currentItem();
    if (!item) {
        return;
    }
    const QString nextScene = item->data(Qt::UserRole).toString();
    if (nextScene != filterSceneName_) {
        filterSceneName_ = nextScene;
        refreshSidebar();
        refreshRulesArea();
    }
}

void TriggerManagerDialog::onAddTriggerClicked()
{
    openRuleEditor(QString());
}

void TriggerManagerDialog::refreshAll()
{
    refreshSidebar();
    refreshRulesArea();
    refreshLogsArea();
}

void TriggerManagerDialog::refreshSidebar()
{
    if (!triggerManager_) {
        return;
    }

    const bool globalOn = triggerManager_->globalEnabled();
    {
        const QSignalBlocker b(globalToggleBtn_);
        globalToggleBtn_->setChecked(globalOn);
        globalToggleBtn_->setText(globalOn ? i18n::tr("Triggers.UI.GlobalActive")
                                           : i18n::tr("Triggers.UI.GlobalPaused"));
    }

    int activeTotal = 0;
    int exhaustedTotal = 0;
    triggerManager_->totalSummary(activeTotal, exhaustedTotal);
    const QString armedPart = i18n::trPluralFmt(
        activeTotal, "Triggers.UI.ArmedCount.One", "Triggers.UI.ArmedCount.Many", activeTotal);
    const QString donePart = i18n::trPluralFmt(
        exhaustedTotal, "Triggers.UI.DoneCount.One", "Triggers.UI.DoneCount.Many", exhaustedTotal);
    summaryLabel_->setText(i18n::trFmt("Triggers.UI.SummaryPair", armedPart, donePart));
    resetAllBtn_->setEnabled(exhaustedTotal > 0 || activeTotal > 0);

    buildingSidebar_ = true;
    sidebarList_->clear();

    const int allCount = static_cast<int>(triggerManager_->rules().size());
    auto *allItem = new QListWidgetItem(
        i18n::trFmt("Triggers.UI.AllInputsCount", allCount),
        sidebarList_);
    allItem->setData(Qt::UserRole, QString());
    if (filterSceneName_.isEmpty()) {
        sidebarList_->setCurrentItem(allItem);
    }

    QStringList names = collectAllInputNames(inputManager_);
    for (const auto &r : triggerManager_->rules()) {
        if (!r.sourceSceneName.isEmpty() && !names.contains(r.sourceSceneName)) {
            names.append(r.sourceSceneName);
        }
    }

    for (const QString &name : names) {
        const auto list = triggerManager_->rulesForScene(name);
        int activeIn = 0;
        int exIn = 0;
        triggerManager_->countSummaryForScene(name, activeIn, exIn);
        const bool inOn = triggerManager_->isInputTriggersEnabled(name);

        QString suffix;
        if (!list.empty()) {
            suffix = inOn
                ? QStringLiteral("  [%1]").arg(list.size())
                : i18n::trFmt("Triggers.UI.SidebarPausedTag", list.size());
        }
        auto *item = new QListWidgetItem(shortenLabel(name, 22) + suffix, sidebarList_);
        item->setData(Qt::UserRole, name);
        if (filterSceneName_ == name) {
            sidebarList_->setCurrentItem(item);
        }
    }
    buildingSidebar_ = false;

    const bool hasInputFilter = !filterSceneName_.isEmpty();
    inputControlBar_->setVisible(hasInputFilter);
    if (hasInputFilter) {
        const bool inOn = triggerManager_->isInputTriggersEnabled(filterSceneName_);
        const QSignalBlocker b(inputToggleBtn_);
        inputToggleBtn_->setChecked(inOn);
        inputToggleBtn_->setText(inOn ? i18n::tr("Triggers.UI.InputActive") : i18n::tr("Triggers.UI.InputPaused"));
    }
}

void TriggerManagerDialog::refreshRulesArea()
{
    if (!triggerManager_ || !rulesLayout_) {
        return;
    }

    if (dropIndicator_) {
        dropIndicator_->hide();
    }

    for (TriggerRuleCardWidget *c : ruleCards_) {
        rulesLayout_->removeWidget(c);
        c->hide();
        c->deleteLater();
    }
    ruleCards_.clear();

    const std::vector<TriggerRule> visibleRules = filterSceneName_.isEmpty()
        ? triggerManager_->rules()
        : triggerManager_->rulesForScene(filterSceneName_);

    emptyRulesLabel_->setVisible(visibleRules.empty());

    const bool showSourceChip = filterSceneName_.isEmpty();
    for (size_t idx = 0; idx < visibleRules.size(); ++idx) {
        const TriggerRule &r = visibleRules[idx];
        TriggerRuleCardWidget::Callbacks cb;
        cb.onQuickToggle = [this](const TriggerRule &edited) {
            if (!triggerManager_) {
                return;
            }
            localEditInProgress_ = true;
            triggerManager_->updateRule(edited);
            localEditInProgress_ = false;
            refreshSidebar();
        };
        cb.onEdit = [this](const QString &id) {
            openRuleEditor(id);
        };
        cb.onReset = [this](const QString &id) {
            if (triggerManager_) {
                triggerManager_->resetRuleCount(id);
            }
        };
        cb.onTest = [this](const QString &id) {
            if (triggerManager_) {
                triggerManager_->testRuleNow(id);
            }
        };
        cb.onDelete = [this](const QString &id) {
            if (triggerManager_) {
                triggerManager_->removeRule(id);
            }
        };
        cb.onSetCycleLoopAllowed = [this](const QString &id, bool allowed) {
            if (triggerManager_) {
                triggerManager_->setCycleLoopAllowed(id, allowed);
            }
        };
        cb.onDragStarted = [this](TriggerRuleCardWidget *) {
            if (dropIndicator_) {
                dropIndicator_->hide();
            }
        };
        cb.onDragMoved = [this](TriggerRuleCardWidget *dragged, const QPoint &globalPos) {
            updateRuleDropTarget(dragged, globalPos, false);
        };
        cb.onDragFinished = [this](TriggerRuleCardWidget *dragged, const QPoint &globalPos) {
            updateRuleDropTarget(dragged, globalPos, true);
        };

        auto *card = new TriggerRuleCardWidget(r, showSourceChip, triggerManager_, inputManager_, std::move(cb), rulesContainer_);
        card->setAltRow((idx % 2) == 1);
        card->setLocatedHighlight(!highlightedRuleId_.isEmpty() && r.id == highlightedRuleId_);
        rulesLayout_->insertWidget(static_cast<int>(ruleCards_.size()), card);
        ruleCards_.push_back(card);
    }
}

void TriggerManagerDialog::updateRuleDropTarget(TriggerRuleCardWidget *dragged,
                                                const QPoint &globalPos,
                                                bool commitDrop)
{
    if (!dragged || !rulesContainer_ || ruleCards_.size() < 2) {
        if (dropIndicator_) {
            dropIndicator_->hide();
        }
        return;
    }

    if (!commitDrop && rulesScrollArea_ && rulesScrollArea_->viewport()) {
        const QPoint vpPos = rulesScrollArea_->viewport()->mapFromGlobal(globalPos);
        const int vpH = rulesScrollArea_->viewport()->height();
        constexpr int kEdgeMargin = 36;
        if (QScrollBar *vbar = rulesScrollArea_->verticalScrollBar()) {
            if (vpPos.y() < kEdgeMargin) {
                vbar->setValue(vbar->value() - 18);
            } else if (vpPos.y() > vpH - kEdgeMargin) {
                vbar->setValue(vbar->value() + 18);
            }
        }
    }

    const QPoint localPos = rulesContainer_->mapFromGlobal(globalPos);
    TriggerRuleCardWidget *targetCard = nullptr;
    bool insertAfter = false;

    for (TriggerRuleCardWidget *card : ruleCards_) {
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
    if (triggerManager_) {
        const QString draggedId = dragged->ruleId();
        const QString targetId = targetCard->ruleId();
        QTimer::singleShot(0, this, [this, draggedId, targetId, insertAfter]() {
            if (triggerManager_) {
                triggerManager_->moveRule(draggedId, targetId, insertAfter);
            }
        });
    }
}

void TriggerManagerDialog::refreshLogsArea()
{
    if (!logList_ || !triggerManager_) {
        return;
    }
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    logList_->clear();
    for (const auto &entry : triggerManager_->recentLogs()) {
        const QString line = QStringLiteral("[%1] %2  |  %3")
                                 .arg(entry.timestampText, entry.sourceSceneName, entry.description);
        auto *item = new QListWidgetItem(line, logList_);
        if (entry.skippedByCondition) {
            item->setForeground(t.logWarnColor);
        } else {
            item->setForeground(t.logSuccessColor);
        }
    }
}
