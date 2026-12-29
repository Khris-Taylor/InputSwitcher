#include "ui/InputCardWidget.hpp"
#include "core/FilterClipboard.hpp"
#include "core/I18n.hpp"
#include "core/MediaController.hpp"
#include "core/PlaylistController.hpp"
#include "ui/AudioVuMeterWidget.hpp"
#include "ui/SourcePreviewWidget.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs.hpp>

#include <QApplication>
#include <QColor>
#include <QContextMenuEvent>
#include <QEvent>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyle>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace {

namespace i18n = obs_inputswitcher::i18n;

struct TagColorPreset {
    const char *labelKey;
    const char *hex;
};

constexpr TagColorPreset kTagColorPresets[] = {
    {"TagColor.None", ""},
    {"TagColor.Orange", "#f97316"},
    {"TagColor.Yellow", "#eab308"},
    {"TagColor.Teal", "#14b8a6"},
    {"TagColor.Cyan", "#06b6d4"},
    {"TagColor.Blue", "#3b82f6"},
    {"TagColor.Indigo", "#6366f1"},
    {"TagColor.Purple", "#a855f7"},
    {"TagColor.Pink", "#ec4899"},
};

QIcon makeColorSwatchIcon(const QString &hex)
{
    QPixmap pm(12, 12);
    if (hex.isEmpty()) {
        pm.fill(QColor(ThemeStyle::tokens().borderDefault));
    } else {
        pm.fill(QColor(hex));
    }
    return QIcon(pm);
}

} // namespace

InputCardWidget::InputCardWidget(const InputEntry &entry,
                                 std::vector<InputCategoryInfo> availableCategories,
                                 PlaylistController *playlistController,
                                 QWidget *parent)
    : QFrame(parent),
      entry_(entry),
      availableCategories_(std::move(availableCategories)),
      collapsed_(entry.collapsed)
{
    playlistController_ = playlistController;
    mediaController_ = new MediaController(entry_.weakSource, this);
    setupUi();
    applyThemeStyle();
    applyTallyStyle();
    ThemeStyle::connectThemeChanged(this, [this]() { applyThemeStyle(); });

    connect(mediaController_, &MediaController::capabilitiesChanged,
            this, [this]() {
                if (isPlaylistMode()) {
                    syncPlaylistUi();
                } else {
                    updateMediaControlsState();
                }
                if (vuMeter_) {
                    vuMeter_->refreshSources();
                }
                if (collapsedVuMeter_) {
                    collapsedVuMeter_->refreshSources();
                }
            });
    connect(mediaController_, &MediaController::audioStateChanged,
            this, &InputCardWidget::updateAudioUi);

    if (isPlaylistMode()) {
        connect(playlistController_, &PlaylistController::playlistChanged,
                this, [this](const QString &sceneName) {
                    if (!isPlaylistMode()) {
                        return;
                    }
                    OBSSourceAutoRelease src = obs_weak_source_get_source(entry_.weakSource);
                    const char *name = src ? obs_source_get_name(src) : nullptr;
                    if (name && sceneName == QString::fromUtf8(name)) {
                        syncPlaylistUi();
                    }
                });
        connect(playlistController_, &PlaylistController::playbackProgressChanged,
                this, [this](const QString &sceneName, qint64 currentMs, qint64 durationMs, bool playing) {
                    if (!isPlaylistMode()) {
                        return;
                    }
                    OBSSourceAutoRelease src = obs_weak_source_get_source(entry_.weakSource);
                    const char *name = src ? obs_source_get_name(src) : nullptr;
                    if (name && sceneName == QString::fromUtf8(name)) {
                        updatePlaylistProgressUi(currentMs, durationMs, playing);
                    }
                });
        syncPlaylistUi();
    } else {
        connect(mediaController_, &MediaController::mediaStateChanged,
                this, [this](bool) { updateMediaControlsState(); });
        connect(mediaController_, &MediaController::mediaLoopChanged,
                this, [this](bool looping) {
                    QSignalBlocker blocker(loopButton_);
                    loopButton_->setChecked(looping);
                });
        connect(mediaController_, &MediaController::mediaProgressChanged,
                this, &InputCardWidget::updateProgressUi);

        updateMediaControlsState();
        updateProgressUi(mediaController_->currentTimeMs(), mediaController_->durationMs());
    }

    updateAudioUi(mediaController_->hasAudio(), mediaController_->isMuted(), mediaController_->volumePercent());
}

void InputCardWidget::setupUi()
{
    setObjectName(QStringLiteral("InputCardWidget"));
    setFrameShape(QFrame::StyledPanel);
    setCursor(Qt::PointingHandCursor);

    auto *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);
    outerLayout->setSpacing(0);

    expandedWidget_ = new QWidget(this);
    outerLayout->addWidget(expandedWidget_);

    auto *mainLayout = new QVBoxLayout(expandedWidget_);
    mainLayout->setContentsMargins(3, 3, 3, 3);
    mainLayout->setSpacing(3);

    // Cabeçalho do Card: índice [01] + nome da entrada + badge PGM/PVW + botão colapsar
    auto *headerLayout = new QHBoxLayout();
    headerLayout->setContentsMargins(0, 0, 0, 0);
    headerLayout->setSpacing(4);

    const QString indexText = QStringLiteral("[%1]").arg(entry_.index, 2, 10, QChar('0'));
    indexLabel_ = new QLabel(indexText, expandedWidget_);
    indexLabel_->setObjectName(QStringLiteral("CardIndexLabel"));
    headerLayout->addWidget(indexLabel_);

    nameLabel_ = new QLabel(entry_.name, expandedWidget_);
    nameLabel_->setObjectName(QStringLiteral("CardNameLabel"));
    nameLabel_->setToolTip(entry_.isVirtualInput && !entry_.virtualSourceName.isEmpty()
        ? i18n::trFmt("Card.VirtualNameTip", entry_.name, entry_.virtualSourceName)
        : entry_.name);
    nameLabel_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    nameLabel_->setMinimumWidth(0);
    headerLayout->addWidget(nameLabel_, 1);

    tallyBadge_ = new QLabel(expandedWidget_);
    tallyBadge_->setObjectName(QStringLiteral("CardTallyBadge"));
    tallyBadge_->setAlignment(Qt::AlignCenter);
    tallyBadge_->setFixedHeight(16);
    tallyBadge_->hide();
    headerLayout->addWidget(tallyBadge_);

    triggersBadgeBtn_ = new QPushButton(expandedWidget_);
    triggersBadgeBtn_->setObjectName(QStringLiteral("TriggersBadgeBtn"));
    triggersBadgeBtn_->setFixedHeight(16);
    triggersBadgeBtn_->setCursor(Qt::PointingHandCursor);
    triggersBadgeBtn_->hide();
    connect(triggersBadgeBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        const QString name = entry_.name;
        emit triggersRequested(weak, name);
    });
    headerLayout->addWidget(triggersBadgeBtn_);

    collapseBtn_ = new QPushButton(QStringLiteral("«"), expandedWidget_);
    collapseBtn_->setObjectName(QStringLiteral("QuickActionButton"));
    collapseBtn_->setFixedSize(18, 18);
    collapseBtn_->setCursor(Qt::PointingHandCursor);
    collapseBtn_->setToolTip(i18n::tr("Card.CollapseTip"));
    connect(collapseBtn_, &QPushButton::clicked, this, [this]() {
        const bool next = !collapsed_;
        setCollapsed(next);
        const OBSWeakSource weak = entry_.weakSource;
        emit collapseToggleRequested(weak, next);
    });
    headerLayout->addWidget(collapseBtn_);

    mainLayout->addLayout(headerLayout);

    // Área 16:9 com miniatura de vídeo ao vivo + medidor VU lateral para fontes com áudio
    previewPlaceholder_ = new QFrame(expandedWidget_);
    previewPlaceholder_->setObjectName(QStringLiteral("InputCardPreview"));
    previewPlaceholder_->setFixedHeight(120);

    auto *previewLayout = new QHBoxLayout(previewPlaceholder_);
    previewLayout->setContentsMargins(0, 0, 0, 0);
    previewLayout->setSpacing(1);
    previewWidget_ = new SourcePreviewWidget(entry_.weakSource, previewPlaceholder_);
    previewLayout->addWidget(previewWidget_, 1);

    vuMeter_ = new AudioVuMeterWidget(entry_.weakSource, previewPlaceholder_);
    vuMeter_->setToolTip(i18n::tr("Card.VuTip"));
    previewLayout->addWidget(vuMeter_);

    mainLayout->addWidget(previewPlaceholder_);

    // Barra de transporte de mídia (Play/Pause, Restart, Loop e cronômetro — ou controles de Playlist)
    auto *mediaTransportLayout = new QHBoxLayout();
    mediaTransportLayout->setContentsMargins(0, 0, 0, 0);
    mediaTransportLayout->setSpacing(3);

    if (isPlaylistMode()) {
        mediaTransportLayout->setSpacing(2);

        prevItemButton_ = new QPushButton(QStringLiteral("⏮"), expandedWidget_);
        prevItemButton_->setObjectName(QStringLiteral("MediaBtn"));
        prevItemButton_->setFixedSize(20, 20);
        prevItemButton_->setCursor(Qt::PointingHandCursor);
        prevItemButton_->setToolTip(i18n::tr("Card.PlaylistPrevTip"));
        connect(prevItemButton_, &QPushButton::clicked, this, [this]() {
            playlistController_->previousItem(entry_.weakSource);
        });
        mediaTransportLayout->addWidget(prevItemButton_);

        playPauseButton_ = new QPushButton(QStringLiteral("▶"), expandedWidget_);
        playPauseButton_->setObjectName(QStringLiteral("MediaBtn"));
        playPauseButton_->setFixedSize(20, 20);
        playPauseButton_->setCursor(Qt::PointingHandCursor);
        playPauseButton_->setToolTip(i18n::tr("Card.PlaylistPlayPauseTip"));
        connect(playPauseButton_, &QPushButton::clicked, this, [this]() {
            playlistController_->togglePlayPause(entry_.weakSource);
        });
        mediaTransportLayout->addWidget(playPauseButton_);

        nextItemButton_ = new QPushButton(QStringLiteral("⏭"), expandedWidget_);
        nextItemButton_->setObjectName(QStringLiteral("MediaBtn"));
        nextItemButton_->setFixedSize(20, 20);
        nextItemButton_->setCursor(Qt::PointingHandCursor);
        nextItemButton_->setToolTip(i18n::tr("Card.PlaylistNextTip"));
        connect(nextItemButton_, &QPushButton::clicked, this, [this]() {
            playlistController_->nextItem(entry_.weakSource);
        });
        mediaTransportLayout->addWidget(nextItemButton_);

        restartButton_ = new QPushButton(QStringLiteral("↺"), expandedWidget_);
        restartButton_->setObjectName(QStringLiteral("MediaBtn"));
        restartButton_->setFixedSize(20, 20);
        restartButton_->setCursor(Qt::PointingHandCursor);
        restartButton_->setToolTip(i18n::tr("Card.PlaylistRestartItemTip"));
        connect(restartButton_, &QPushButton::clicked, this, [this]() {
            playlistController_->restartCurrentItem(entry_.weakSource);
        });
        mediaTransportLayout->addWidget(restartButton_);

        loopButton_ = new QPushButton(i18n::tr("Card.PlaylistLoop"), expandedWidget_);
        loopButton_->setObjectName(QStringLiteral("LoopButton"));
        loopButton_->setCheckable(true);
        loopButton_->setFixedSize(33, 20);
        loopButton_->setCursor(Qt::PointingHandCursor);
        loopButton_->setToolTip(i18n::tr("Card.PlaylistLoopTip"));
        connect(loopButton_, &QPushButton::toggled, this, [this](bool checked) {
            playlistController_->setLoopPlaylist(entry_.weakSource, checked);
        });
        mediaTransportLayout->addWidget(loopButton_);

        playlistItemLabel_ = new QLabel(i18n::tr("Card.PlaylistEmpty"), expandedWidget_);
        playlistItemLabel_->setObjectName(QStringLiteral("PlaylistItemLabel"));
        playlistItemLabel_->setMinimumWidth(0);
        playlistItemLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        mediaTransportLayout->addWidget(playlistItemLabel_, 1);
    } else {
        playPauseButton_ = new QPushButton(QStringLiteral("▶"), expandedWidget_);
        playPauseButton_->setObjectName(QStringLiteral("MediaBtn"));
        playPauseButton_->setFixedSize(24, 20);
        playPauseButton_->setCursor(Qt::PointingHandCursor);
        playPauseButton_->setToolTip(i18n::tr("Card.MediaPlayPauseTip"));
        connect(playPauseButton_, &QPushButton::clicked, mediaController_, &MediaController::togglePlayPause);
        mediaTransportLayout->addWidget(playPauseButton_);

        restartButton_ = new QPushButton(QStringLiteral("↺"), expandedWidget_);
        restartButton_->setObjectName(QStringLiteral("MediaBtn"));
        restartButton_->setFixedSize(24, 20);
        restartButton_->setCursor(Qt::PointingHandCursor);
        restartButton_->setToolTip(i18n::tr("Card.MediaRestartTip"));
        connect(restartButton_, &QPushButton::clicked, mediaController_, &MediaController::restartMedia);
        mediaTransportLayout->addWidget(restartButton_);

        loopButton_ = new QPushButton(i18n::tr("Card.MediaLoop"), expandedWidget_);
        loopButton_->setObjectName(QStringLiteral("LoopButton"));
        loopButton_->setCheckable(true);
        loopButton_->setFixedSize(36, 20);
        loopButton_->setCursor(Qt::PointingHandCursor);
        loopButton_->setToolTip(i18n::tr("Card.MediaLoopTip"));
        connect(loopButton_, &QPushButton::toggled, mediaController_, &MediaController::setLooping);
        mediaTransportLayout->addWidget(loopButton_);

        mediaTransportLayout->addStretch();
    }

    mediaTimeLabel_ = new QLabel(QStringLiteral("--:--"), expandedWidget_);
    mediaTimeLabel_->setObjectName(QStringLiteral("MediaTimeLabel"));
    mediaTimeLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    mediaTransportLayout->addWidget(mediaTimeLabel_);

    mainLayout->addLayout(mediaTransportLayout);

    // Barra de progresso / scrubber da mídia
    mediaSlider_ = new QSlider(Qt::Horizontal, expandedWidget_);
    mediaSlider_->setObjectName(QStringLiteral("MediaScrubber"));
    mediaSlider_->setRange(0, 1000);
    mediaSlider_->setValue(0);
    mediaSlider_->setFixedHeight(14);
    mediaSlider_->setCursor(Qt::PointingHandCursor);
    mediaSlider_->setToolTip(i18n::tr("Card.MediaScrubberTip"));

    connect(mediaSlider_, &QSlider::sliderPressed, this, [this]() {
        isSeekingMedia_ = true;
    });
    const auto dispatchSeek = [this](qint64 targetMs) {
        if (isPlaylistMode()) {
            playlistController_->seekMs(entry_.weakSource, targetMs);
        } else {
            mediaController_->seekMs(targetMs);
        }
    };

    connect(mediaSlider_, &QSlider::sliderMoved, this, [this, dispatchSeek](int value) {
        if (cachedDurationMs_ <= 0) {
            return;
        }
        const qint64 targetMs = (cachedDurationMs_ * static_cast<qint64>(value)) / 1000;
        mediaTimeLabel_->setText(formatCountdown(targetMs, cachedDurationMs_));
        dispatchSeek(targetMs);
    });
    connect(mediaSlider_, &QSlider::sliderReleased, this, [this, dispatchSeek]() {
        isSeekingMedia_ = false;
        if (cachedDurationMs_ <= 0) {
            return;
        }
        const qint64 targetMs = (cachedDurationMs_ * static_cast<qint64>(mediaSlider_->value())) / 1000;
        dispatchSeek(targetMs);
    });
    connect(mediaSlider_, &QSlider::valueChanged, this, [this, dispatchSeek](int value) {
        if (isSeekingMedia_ || cachedDurationMs_ <= 0) {
            return;
        }
        const qint64 targetMs = (cachedDurationMs_ * static_cast<qint64>(value)) / 1000;
        mediaTimeLabel_->setText(formatCountdown(targetMs, cachedDurationMs_));
        dispatchSeek(targetMs);
    });

    mainLayout->addWidget(mediaSlider_);

    // Barra inferior de botões: CUT, MUTE, AFV, volume rápido e DSK 1..4
    auto *controlsLayout = new QHBoxLayout();
    controlsLayout->setContentsMargins(0, 0, 0, 0);
    controlsLayout->setSpacing(2);

    cutButton_ = new QPushButton(i18n::tr("Card.Cut"), expandedWidget_);
    cutButton_->setObjectName(QStringLiteral("CutButton"));
    cutButton_->setEnabled(true);
    cutButton_->setFixedSize(30, 22);
    cutButton_->setCursor(Qt::PointingHandCursor);
    cutButton_->setToolTip(i18n::tr("Card.CutTip"));
    connect(cutButton_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        emit cutRequested(weak);
    });
    controlsLayout->addWidget(cutButton_);

    muteButton_ = new QPushButton(i18n::tr("Card.Mute"), expandedWidget_);
    muteButton_->setObjectName(QStringLiteral("MuteButton"));
    muteButton_->setCheckable(true);
    muteButton_->setEnabled(false);
    muteButton_->setFixedSize(36, 22);
    muteButton_->setCursor(Qt::PointingHandCursor);
    muteButton_->setToolTip(i18n::tr("Card.MuteTip"));
    connect(muteButton_, &QPushButton::clicked, mediaController_, &MediaController::toggleMute);
    controlsLayout->addWidget(muteButton_);

    afvButton_ = new QPushButton(i18n::tr("Card.Afv"), expandedWidget_);
    afvButton_->setObjectName(QStringLiteral("AfvButton"));
    afvButton_->setCheckable(true);
    afvButton_->setEnabled(false);
    afvButton_->setFixedSize(28, 22);
    afvButton_->setCursor(Qt::PointingHandCursor);
    afvButton_->setToolTip(i18n::tr("Card.AfvTip"));
    connect(afvButton_, &QPushButton::clicked, this, [this](bool checked) {
        const OBSWeakSource weak = entry_.weakSource;
        emit afvToggleRequested(weak, checked);
    });
    controlsLayout->addWidget(afvButton_);

    volumeSlider_ = new QSlider(Qt::Horizontal, expandedWidget_);
    volumeSlider_->setObjectName(QStringLiteral("VolumeSlider"));
    volumeSlider_->setRange(0, 100);
    volumeSlider_->setValue(100);
    volumeSlider_->setEnabled(false);
    volumeSlider_->setMinimumWidth(26);
    volumeSlider_->setFixedHeight(16);
    volumeSlider_->setCursor(Qt::PointingHandCursor);
    volumeSlider_->setToolTip(i18n::tr("Card.QuickVolumeTip"));
    connect(volumeSlider_, &QSlider::valueChanged, mediaController_, &MediaController::setVolumePercent);
    controlsLayout->addWidget(volumeSlider_, 1);

    for (int slot = 0; slot < 4; ++slot) {
        auto *dskBtn = new QPushButton(QString::number(slot + 1), expandedWidget_);
        dskBtn->setObjectName(QStringLiteral("DskButton"));
        dskBtn->setCheckable(true);
        dskBtn->setEnabled(true);
        dskBtn->setFixedSize(19, 22);
        dskBtn->setCursor(Qt::PointingHandCursor);
        dskBtn->setProperty("occupied", false);
        dskBtn->setProperty("onAir", false);
        dskBtn->setToolTip(i18n::trFmt("Card.DskBindTip", slot + 1));
        connect(dskBtn, &QPushButton::clicked, this, [this, slot]() {
            const OBSWeakSource weak = entry_.weakSource;
            emit dskAssignRequested(slot, weak);
        });
        dskButtons_[static_cast<size_t>(slot)] = dskBtn;
        controlsLayout->addWidget(dskBtn);
    }

    mainLayout->addLayout(controlsLayout);

    // Barra compacta de ações diretas: ⚙ Propriedades, 🎨 Filtros, ⊞ Crop/Posição, ⧉ Layers, 🖱 Interagir, Tag, ⋮ Menu
    auto *actionsLayout = new QHBoxLayout();
    actionsLayout->setContentsMargins(0, 0, 0, 0);
    actionsLayout->setSpacing(3);

    auto makeQuickBtn = [this](const QString &text, const QString &tip) {
        auto *btn = new QPushButton(text, expandedWidget_);
        btn->setObjectName(QStringLiteral("QuickActionButton"));
        btn->setFixedSize(24, 20);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(tip);
        return btn;
    };

    propertiesBtn_ = makeQuickBtn(
        entry_.isPlaylist ? QStringLiteral("☰") : QStringLiteral("⚙"),
        entry_.isPlaylist ? i18n::tr("Card.OpenPlaylistEditorTip") : i18n::tr("Card.SourcePropertiesTip"));
    connect(propertiesBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        if (entry_.isPlaylist) {
            emit playlistEditorRequested(weak);
        } else {
            emit propertiesRequested(weak);
        }
    });
    actionsLayout->addWidget(propertiesBtn_);

    filtersBtn_ = makeQuickBtn(QStringLiteral("🎨"),
                               entry_.isVirtualInput
                                   ? i18n::tr("Card.VirtualFiltersTip")
                                   : i18n::tr("Card.FiltersTip"));
    connect(filtersBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        emit filtersRequested(weak);
    });
    actionsLayout->addWidget(filtersBtn_);

    transformBtn_ = makeQuickBtn(QStringLiteral("⊞"), i18n::tr("Card.TransformTip"));
    transformBtn_->setEnabled(entry_.hasPrimarySource);
    connect(transformBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        emit transformRequested(weak);
    });
    actionsLayout->addWidget(transformBtn_);

    layersBtn_ = makeQuickBtn(QStringLiteral("⧉"), i18n::tr("Card.LayersTip"));
    connect(layersBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        emit layersRequested(weak);
    });
    actionsLayout->addWidget(layersBtn_);

    interactBtn_ = makeQuickBtn(QStringLiteral("🖱"), i18n::tr("Card.InteractTip"));
    interactBtn_->setEnabled(entry_.supportsInteraction);
    connect(interactBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        emit interactionRequested(weak);
    });
    actionsLayout->addWidget(interactBtn_);

    actionsLayout->addStretch(1);

    categoryTagLabel_ = new QLabel(
        shortCategoryTag(entry_.categoryId, entry_.categoryName, entry_.isVirtualInput, entry_.isPlaylist),
        expandedWidget_);
    categoryTagLabel_->setObjectName(QStringLiteral("CategoryTagLabel"));
    categoryTagLabel_->setToolTip(
        entry_.isVirtualInput && !entry_.virtualSourceName.isEmpty()
            ? i18n::trFmt("Card.VirtualCategoryTip", entry_.virtualSourceName, entry_.categoryName)
            : i18n::trFmt("Card.CategoryTip", entry_.categoryName));
    actionsLayout->addWidget(categoryTagLabel_);

    moreBtn_ = makeQuickBtn(QStringLiteral("⋮"), i18n::tr("Card.MoreOptionsTip"));
    connect(moreBtn_, &QPushButton::clicked, this, [this]() {
        showActionMenu(moreBtn_->mapToGlobal(QPoint(0, moreBtn_->height())));
    });
    actionsLayout->addWidget(moreBtn_);

    mainLayout->addLayout(actionsLayout);

    setupCollapsedUi();
    outerLayout->addWidget(collapsedWidget_);
    applyCollapseGeometry();
}

void InputCardWidget::setupCollapsedUi()
{
    collapsedWidget_ = new QWidget(this);
    auto *colLayout = new QVBoxLayout(collapsedWidget_);
    colLayout->setContentsMargins(3, 3, 3, 3);
    colLayout->setSpacing(2);

    auto *topRow = new QHBoxLayout();
    topRow->setContentsMargins(0, 0, 0, 0);
    topRow->setSpacing(2);

    collapsedIndexLabel_ = new QLabel(QStringLiteral("[%1]").arg(entry_.index, 2, 10, QChar('0')), collapsedWidget_);
    collapsedIndexLabel_->setObjectName(QStringLiteral("CollapsedIndexLabel"));
    topRow->addWidget(collapsedIndexLabel_);
    topRow->addStretch(1);

    expandBtn_ = new QPushButton(QStringLiteral("»"), collapsedWidget_);
    expandBtn_->setObjectName(QStringLiteral("QuickActionButton"));
    expandBtn_->setFixedSize(16, 16);
    expandBtn_->setCursor(Qt::PointingHandCursor);
    expandBtn_->setToolTip(i18n::tr("Card.ExpandTip"));
    connect(expandBtn_, &QPushButton::clicked, this, [this]() {
        const bool next = !collapsed_;
        setCollapsed(next);
        const OBSWeakSource weak = entry_.weakSource;
        emit collapseToggleRequested(weak, next);
    });
    topRow->addWidget(expandBtn_);
    colLayout->addLayout(topRow);

    collapsedNameLabel_ = new QLabel(entry_.name, collapsedWidget_);
    collapsedNameLabel_->setObjectName(QStringLiteral("CollapsedNameLabel"));
    collapsedNameLabel_->setAlignment(Qt::AlignCenter);
    collapsedNameLabel_->setWordWrap(true);
    collapsedNameLabel_->setFixedHeight(28);
    collapsedNameLabel_->setToolTip(entry_.isVirtualInput && !entry_.virtualSourceName.isEmpty()
        ? i18n::trFmt("Card.VirtualNameTip", entry_.name, entry_.virtualSourceName)
        : entry_.name);
    colLayout->addWidget(collapsedNameLabel_);

    collapsedTallyBadge_ = new QLabel(collapsedWidget_);
    collapsedTallyBadge_->setObjectName(QStringLiteral("CollapsedTallyBadge"));
    collapsedTallyBadge_->setAlignment(Qt::AlignCenter);
    collapsedTallyBadge_->setFixedHeight(14);
    colLayout->addWidget(collapsedTallyBadge_);

    // Região central vertical: Slider de volume + VU Meter lado a lado
    auto *meterRow = new QHBoxLayout();
    meterRow->setContentsMargins(2, 2, 2, 2);
    meterRow->setSpacing(4);
    meterRow->addStretch(1);

    collapsedVolumeSlider_ = new QSlider(Qt::Vertical, collapsedWidget_);
    collapsedVolumeSlider_->setObjectName(QStringLiteral("CollapsedVolumeSlider"));
    collapsedVolumeSlider_->setRange(0, 100);
    collapsedVolumeSlider_->setValue(100);
    collapsedVolumeSlider_->setEnabled(false);
    collapsedVolumeSlider_->setFixedWidth(16);
    collapsedVolumeSlider_->setCursor(Qt::PointingHandCursor);
    collapsedVolumeSlider_->setToolTip(i18n::tr("Card.VolumeTip"));
    connect(collapsedVolumeSlider_, &QSlider::valueChanged, mediaController_, &MediaController::setVolumePercent);
    meterRow->addWidget(collapsedVolumeSlider_);

    collapsedVuMeter_ = new AudioVuMeterWidget(entry_.weakSource, collapsedWidget_);
    collapsedVuMeter_->setFixedWidth(12);
    collapsedVuMeter_->setToolTip(i18n::tr("Card.VuTip"));
    meterRow->addWidget(collapsedVuMeter_);
    meterRow->addStretch(1);

    colLayout->addLayout(meterRow, 1);

    collapsedCutBtn_ = new QPushButton(i18n::tr("Card.Cut"), collapsedWidget_);
    collapsedCutBtn_->setObjectName(QStringLiteral("CutButton"));
    collapsedCutBtn_->setFixedHeight(20);
    collapsedCutBtn_->setCursor(Qt::PointingHandCursor);
    collapsedCutBtn_->setToolTip(i18n::tr("Card.CutShortTip"));
    connect(collapsedCutBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        emit cutRequested(weak);
    });
    colLayout->addWidget(collapsedCutBtn_);

    collapsedMuteBtn_ = new QPushButton(i18n::tr("Card.Mute"), collapsedWidget_);
    collapsedMuteBtn_->setObjectName(QStringLiteral("MuteButton"));
    collapsedMuteBtn_->setCheckable(true);
    collapsedMuteBtn_->setEnabled(false);
    collapsedMuteBtn_->setFixedHeight(20);
    collapsedMuteBtn_->setCursor(Qt::PointingHandCursor);
    collapsedMuteBtn_->setToolTip(i18n::tr("Card.MuteShortTip"));
    connect(collapsedMuteBtn_, &QPushButton::clicked, mediaController_, &MediaController::toggleMute);
    colLayout->addWidget(collapsedMuteBtn_);

    collapsedAfvBtn_ = new QPushButton(i18n::tr("Card.Afv"), collapsedWidget_);
    collapsedAfvBtn_->setObjectName(QStringLiteral("AfvButton"));
    collapsedAfvBtn_->setCheckable(true);
    collapsedAfvBtn_->setEnabled(false);
    collapsedAfvBtn_->setFixedHeight(20);
    collapsedAfvBtn_->setCursor(Qt::PointingHandCursor);
    collapsedAfvBtn_->setToolTip(i18n::tr("Card.AfvShortTip"));
    connect(collapsedAfvBtn_, &QPushButton::clicked, this, [this](bool checked) {
        const OBSWeakSource weak = entry_.weakSource;
        emit afvToggleRequested(weak, checked);
    });
    colLayout->addWidget(collapsedAfvBtn_);

    auto *bottomRow = new QHBoxLayout();
    bottomRow->setContentsMargins(0, 0, 0, 0);
    bottomRow->setSpacing(2);

    collapsedPropsBtn_ = new QPushButton(
        entry_.isPlaylist ? QStringLiteral("☰") : QStringLiteral("⚙"),
        collapsedWidget_);
    collapsedPropsBtn_->setObjectName(QStringLiteral("QuickActionButton"));
    collapsedPropsBtn_->setFixedHeight(18);
    collapsedPropsBtn_->setCursor(Qt::PointingHandCursor);
    collapsedPropsBtn_->setToolTip(
        entry_.isPlaylist ? i18n::tr("Card.OpenPlaylistEditorTip") : i18n::tr("Card.SourcePropertiesTip"));
    connect(collapsedPropsBtn_, &QPushButton::clicked, this, [this]() {
        const OBSWeakSource weak = entry_.weakSource;
        if (entry_.isPlaylist) {
            emit playlistEditorRequested(weak);
        } else {
            emit propertiesRequested(weak);
        }
    });
    bottomRow->addWidget(collapsedPropsBtn_, 1);

    collapsedMoreBtn_ = new QPushButton(QStringLiteral("⋮"), collapsedWidget_);
    collapsedMoreBtn_->setObjectName(QStringLiteral("QuickActionButton"));
    collapsedMoreBtn_->setFixedHeight(18);
    collapsedMoreBtn_->setCursor(Qt::PointingHandCursor);
    collapsedMoreBtn_->setToolTip(i18n::tr("Card.MoreOptionsShortTip"));
    connect(collapsedMoreBtn_, &QPushButton::clicked, this, [this]() {
        showActionMenu(collapsedMoreBtn_->mapToGlobal(QPoint(0, collapsedMoreBtn_->height())));
    });
    bottomRow->addWidget(collapsedMoreBtn_, 1);

    colLayout->addLayout(bottomRow);
}

int InputCardWidget::scaledCardWidth(double scale)
{
    const double s = std::clamp(scale, 0.70, 1.60);
    return std::max(170, static_cast<int>(qRound(static_cast<double>(kCardWidth) * s)));
}

int InputCardWidget::scaledCollapsedWidth(double scale)
{
    const double s = std::clamp(scale, 0.70, 1.60);
    return std::max(48, static_cast<int>(qRound(static_cast<double>(kCollapsedCardWidth) * (0.80 + 0.20 * s))));
}

int InputCardWidget::scaledPreviewHeight(double scale)
{
    const int cardW = scaledCardWidth(scale);
    return std::max(82, static_cast<int>(qRound(static_cast<double>(cardW - 12) * 9.0 / 16.0)));
}

int InputCardWidget::scaledCardHeight(double scale)
{
    const double s = std::clamp(scale, 0.70, 1.60);
    const double chromeScale = std::clamp(0.85 + 0.15 * s, 0.90, 1.15);
    return scaledPreviewHeight(s) + static_cast<int>(qRound(123.0 * chromeScale));
}

void InputCardWidget::setScaleFactor(double scale)
{
    const double clamped = std::clamp(scale, 0.70, 1.60);
    if (std::abs(scaleFactor_ - clamped) < 1e-4) {
        return;
    }
    scaleFactor_ = clamped;
    applyScaleGeometry();
}

void InputCardWidget::applyScaleGeometry()
{
    const double s = scaleFactor_;
    const bool compact = (s < 0.92);
    const double uiScale = std::clamp(0.75 + 0.25 * s, 0.92, 1.15);

    if (previewPlaceholder_) {
        previewPlaceholder_->setFixedHeight(scaledPreviewHeight(s));
    }

    const int mediaBtnSz = compact ? 17 : static_cast<int>(qRound(20.0 * uiScale));
    const int mediaWideW = compact ? 20 : static_cast<int>(qRound(24.0 * uiScale));
    const int loopBtnW = compact ? 26 : static_cast<int>(qRound((isPlaylistMode() ? 33.0 : 36.0) * uiScale));
    if (prevItemButton_) {
        prevItemButton_->setFixedSize(mediaBtnSz, mediaBtnSz);
    }
    if (nextItemButton_) {
        nextItemButton_->setFixedSize(mediaBtnSz, mediaBtnSz);
    }
    if (playPauseButton_) {
        playPauseButton_->setFixedSize(isPlaylistMode() ? mediaBtnSz : mediaWideW, mediaBtnSz);
    }
    if (restartButton_) {
        restartButton_->setFixedSize(isPlaylistMode() ? mediaBtnSz : mediaWideW, mediaBtnSz);
    }
    if (loopButton_) {
        loopButton_->setFixedSize(loopBtnW, mediaBtnSz);
    }

    const int ctrlH = compact ? 19 : static_cast<int>(qRound(22.0 * uiScale));
    if (cutButton_) {
        cutButton_->setFixedSize(compact ? 25 : static_cast<int>(qRound(30.0 * uiScale)), ctrlH);
    }
    if (muteButton_) {
        muteButton_->setFixedSize(compact ? 22 : static_cast<int>(qRound(36.0 * uiScale)), ctrlH);
        muteButton_->setText(compact ? QStringLiteral("M") : i18n::tr("Card.Mute"));
    }
    if (afvButton_) {
        afvButton_->setFixedSize(compact ? 24 : static_cast<int>(qRound(28.0 * uiScale)), ctrlH);
    }
    if (volumeSlider_) {
        volumeSlider_->setMinimumWidth(compact ? 18 : static_cast<int>(qRound(26.0 * uiScale)));
        volumeSlider_->setFixedHeight(compact ? 14 : static_cast<int>(qRound(16.0 * uiScale)));
    }
    const int dskW = compact ? 14 : static_cast<int>(qRound(19.0 * uiScale));
    for (QPushButton *dskBtn : dskButtons_) {
        if (dskBtn) {
            dskBtn->setFixedSize(dskW, ctrlH);
        }
    }

    const int quickW = compact ? 20 : static_cast<int>(qRound(24.0 * uiScale));
    const int quickH = compact ? 18 : static_cast<int>(qRound(20.0 * uiScale));
    for (QPushButton *btn : {propertiesBtn_, filtersBtn_, transformBtn_, layersBtn_, interactBtn_, moreBtn_}) {
        if (btn) {
            btn->setFixedSize(quickW, quickH);
        }
    }

    if (collapseBtn_) {
        const int cb = compact ? 16 : static_cast<int>(qRound(18.0 * uiScale));
        collapseBtn_->setFixedSize(cb, cb);
    }

    setFixedSize(currentWidth(), currentHeight());
    updateElidedLabels();
}

void InputCardWidget::applyCollapseGeometry()
{
    if (expandedWidget_) {
        expandedWidget_->setVisible(!collapsed_);
    }
    if (collapsedWidget_) {
        collapsedWidget_->setVisible(collapsed_);
    }
    applyScaleGeometry();
    if (previewWidget_) {
        previewWidget_->setViewportVisible(viewportVisible_ && !collapsed_);
    }
    syncVuMeterVisibility();
    updateElidedLabels();
}

void InputCardWidget::syncVuMeterVisibility()
{
    if (vuMeter_) {
        vuMeter_->setHasAudio(hasAudio_ && !collapsed_);
        vuMeter_->setMuted(isMuted_);
    }
    if (collapsedVuMeter_) {
        collapsedVuMeter_->setHasAudio(hasAudio_ && collapsed_);
        collapsedVuMeter_->setMuted(isMuted_);
    }
}

void InputCardWidget::setViewportVisible(bool visible)
{
    if (viewportVisible_ == visible) {
        return;
    }
    viewportVisible_ = visible;
    if (previewWidget_) {
        previewWidget_->setViewportVisible(viewportVisible_ && !collapsed_);
    }
}

void InputCardWidget::updateElidedLabels()
{
    if (collapsedNameLabel_) {
        const QFontMetrics fm(collapsedNameLabel_->font());
        // Fit cleanly within two wrapped lines of ~50px width (~96px linear budget)
        const QString elided = fm.elidedText(entry_.name, Qt::ElideRight, 92);
        collapsedNameLabel_->setText(elided);
    }
    if (playlistItemLabel_ && !rawPlaylistItemText_.isEmpty()) {
        const int avail = std::max(44, playlistItemLabel_->width() > 10 ? playlistItemLabel_->width() : 64);
        const QFontMetrics fm(playlistItemLabel_->font());
        playlistItemLabel_->setText(fm.elidedText(rawPlaylistItemText_, Qt::ElideRight, avail));
    }
}

void InputCardWidget::updateEntry(const InputEntry &entry, std::vector<InputCategoryInfo> availableCategories)
{
    const bool tagChanged = (entry_.tagColor.compare(entry.tagColor, Qt::CaseInsensitive) != 0);
    entry_ = entry;
    availableCategories_ = std::move(availableCategories);

    const QString idxText = QStringLiteral("[%1]").arg(entry_.index, 2, 10, QChar('0'));
    if (indexLabel_) {
        indexLabel_->setText(idxText);
    }
    if (collapsedIndexLabel_) {
        collapsedIndexLabel_->setText(idxText);
    }

    const QString nameTip = entry_.isVirtualInput && !entry_.virtualSourceName.isEmpty()
        ? i18n::trFmt("Card.VirtualNameTip", entry_.name, entry_.virtualSourceName)
        : entry_.name;
    if (nameLabel_) {
        nameLabel_->setText(entry_.name);
        nameLabel_->setToolTip(nameTip);
    }
    if (collapsedNameLabel_) {
        collapsedNameLabel_->setToolTip(nameTip);
    }
    if (transformBtn_) {
        transformBtn_->setEnabled(entry_.hasPrimarySource);
    }
    if (interactBtn_) {
        interactBtn_->setEnabled(entry_.supportsInteraction);
    }
    if (categoryTagLabel_) {
        categoryTagLabel_->setText(
            shortCategoryTag(entry_.categoryId, entry_.categoryName, entry_.isVirtualInput, entry_.isPlaylist));
        categoryTagLabel_->setToolTip(
            entry_.isVirtualInput && !entry_.virtualSourceName.isEmpty()
                ? i18n::trFmt("Card.VirtualCategoryTip", entry_.virtualSourceName, entry_.categoryName)
                : i18n::trFmt("Card.CategoryTip", entry_.categoryName));
    }
    setCollapsed(entry_.collapsed);
    updateElidedLabels();
    if (tagChanged) {
        applyThemeStyle();
    }
    applyTallyStyle();
}

void InputCardWidget::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyThemeStyle();
    }
}

void InputCardWidget::setCollapsed(bool collapsed)
{
    if (collapsed_ == collapsed) {
        return;
    }
    collapsed_ = collapsed;
    entry_.collapsed = collapsed;
    applyCollapseGeometry();
}

void InputCardWidget::setAfvState(bool enabled)
{
    afvEnabled_ = enabled;
    if (afvButton_) {
        QSignalBlocker blocker(afvButton_);
        afvButton_->setChecked(enabled);
    }
    if (collapsedAfvBtn_) {
        QSignalBlocker blocker(collapsedAfvBtn_);
        collapsedAfvBtn_->setChecked(enabled);
    }
}

void InputCardWidget::setAvailableCategories(std::vector<InputCategoryInfo> availableCategories)
{
    availableCategories_ = std::move(availableCategories);
}

void InputCardWidget::setTallyState(TallyState state)
{
    if (tallyState_ == state) {
        return;
    }
    tallyState_ = state;
    applyTallyStyle();
}

void InputCardWidget::setDskSlotState(int slot,
                                      bool assignedHere,
                                      bool onAirHere,
                                      const QString &assignedElsewhereName,
                                      bool proLocked)
{
    if (slot < 0 || slot >= 4) {
        return;
    }
    QPushButton *btn = dskButtons_[static_cast<size_t>(slot)];
    if (!btn) {
        return;
    }

    {
        QSignalBlocker blocker(btn);
        btn->setChecked(!proLocked && assignedHere);
    }

    const bool occupiedElsewhere = !proLocked && !assignedHere && !assignedElsewhereName.isEmpty();
    const bool isOnAirHere = !proLocked && assignedHere && onAirHere;
    bool restyle = false;

    if (btn->property("occupied").toBool() != occupiedElsewhere) {
        btn->setProperty("occupied", occupiedElsewhere);
        restyle = true;
    }
    if (btn->property("onAir").toBool() != isOnAirHere) {
        btn->setProperty("onAir", isOnAirHere);
        restyle = true;
    }
    if (btn->property("proLocked").toBool() != proLocked) {
        btn->setProperty("proLocked", proLocked);
        restyle = true;
    }
    btn->setText(proLocked ? QStringLiteral("%1★").arg(slot + 1) : QString::number(slot + 1));
    if (restyle) {
        btn->style()->unpolish(btn);
        btn->style()->polish(btn);
    }

    if (proLocked) {
        btn->setToolTip(i18n::tr("License.ProLock.Dsk"));
    } else if (isOnAirHere) {
        btn->setToolTip(i18n::trFmt("Card.DskOnAirTip", slot + 1));
    } else if (assignedHere) {
        btn->setToolTip(i18n::trFmt("Card.DskAssignedSelfTip", slot + 1));
    } else if (occupiedElsewhere) {
        btn->setToolTip(i18n::trFmt("Card.DskAssignedOtherTip", slot + 1, assignedElsewhereName));
    } else {
        btn->setToolTip(i18n::trFmt("Card.DskAssignTip", slot + 1));
    }
}

void InputCardWidget::setTriggerCount(int activeCount, int exhaustedCount, bool inputEnabled)
{
    if (!triggersBadgeBtn_) {
        return;
    }
    const int total = activeCount + exhaustedCount;
    if (total <= 0) {
        triggersBadgeBtn_->hide();
        return;
    }

    triggersBadgeBtn_->show();
    QString state;
    if (!inputEnabled) {
        state = QStringLiteral("paused");
        triggersBadgeBtn_->setText(QStringLiteral("⏸%1").arg(total));
        triggersBadgeBtn_->setToolTip(
            i18n::trPluralFmt(total, "Card.TriggersPausedTip.One", "Card.TriggersPausedTip.Many", total));
    } else if (activeCount > 0) {
        state = QStringLiteral("active");
        triggersBadgeBtn_->setText(QStringLiteral("⚡%1").arg(activeCount));
        triggersBadgeBtn_->setToolTip(
            i18n::trPluralFmt(activeCount, "Card.TriggersArmedTip.One", "Card.TriggersArmedTip.Many", activeCount));
    } else {
        state = QStringLiteral("exhausted");
        triggersBadgeBtn_->setText(QStringLiteral("⚡0/%1").arg(total));
        triggersBadgeBtn_->setToolTip(i18n::trFmt("Card.TriggersDoneTip", total));
    }
    if (triggersBadgeBtn_->property("state").toString() != state) {
        triggersBadgeBtn_->setProperty("state", state);
        ThemeStyle::repolish(triggersBadgeBtn_);
    }
}

void InputCardWidget::applyThemeStyle()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors trigInfo = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
    const ThemeStyle::BadgeColors trigWarn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
    const ThemeStyle::BadgeColors trigNeutral = ThemeStyle::badge(t, ThemeStyle::Tone::Neutral);

    const QColor tagColor(entry_.tagColor);
    const bool hasTag = tagColor.isValid();
    const QString defaultBorder = hasTag ? tagColor.name() : t.borderDefault;
    const QString defaultBg = hasTag
        ? ThemeStyle::blendTagColor(tagColor, t, t.dark ? 0.16 : 0.14).name()
        : t.bgSurface;
    const QString idxColor = hasTag
        ? (t.dark ? tagColor.name() : tagColor.darker(135).name())
        : t.textAccent;
    const QString tagPillBg = hasTag ? tagColor.darker(140).name() : QStringLiteral("transparent");
    const QString tagPillFg = hasTag ? t.onAirFg : t.textMuted;
    const QString tagPillPad = hasTag ? QStringLiteral("0px 4px") : QStringLiteral("0px 3px");
    const QString collapsedNoneCss = hasTag
        ? QStringLiteral("color: %1; border: 1px solid %1; border-radius: 3px; font-size: 9px; font-weight: bold; background: transparent;").arg(idxColor)
        : QStringLiteral("color: %1; font-size: 9px; font-weight: 600; background: transparent;").arg(t.textMuted);

    QString qss;
    qss.reserve(3200);

    qss += QStringLiteral(
        "QFrame#InputCardWidget { background-color: %1; border: 1px solid %2; padding: 2px; border-radius: 6px; }"
        "QFrame#InputCardWidget[tally=\"pgm\"] { background-color: %3; border: 3px solid %4; padding: 0px; }"
        "QFrame#InputCardWidget[tally=\"pvw\"] { background-color: %5; border: 3px solid %6; padding: 0px; }"
        "QFrame#InputCardPreview { background-color: %7; border: 1px solid transparent; border-radius: 4px; }"
        "QFrame#InputCardWidget[tally=\"pgm\"] QFrame#InputCardPreview { border: 1px solid %4; }"
        "QFrame#InputCardWidget[tally=\"pvw\"] QFrame#InputCardPreview { border: 1px solid %6; }"
    ).arg(defaultBg, defaultBorder, t.pgmTintBg, t.pgmBorder,
          t.pvwTintBg, t.pvwBorder, t.videoMatteBg);

    qss += QStringLiteral(
        "QLabel#CardIndexLabel { color: %1; font-weight: bold; font-size: 11px; background: transparent; }"
        "QLabel#CollapsedIndexLabel { color: %1; font-weight: bold; font-size: 10px; background: transparent; }"
        "QLabel#CardNameLabel { color: %2; font-weight: 600; font-size: 12px; background: transparent; }"
        "QLabel#CollapsedNameLabel { color: %2; font-weight: 600; font-size: 10px; background: transparent; }"
        "QLabel#PlaylistItemLabel { color: %3; font-size: 10px; background: transparent; }"
        "QLabel#MediaTimeLabel { color: %3; font-family: monospace; font-size: 11px; background: transparent; }"
        "QLabel#CategoryTagLabel { color: %4; background-color: %5; border-radius: 3px; font-size: 10px; font-weight: 600; padding: %6; }"
    ).arg(idxColor, t.textPrimary, t.textSecondary, tagPillFg, tagPillBg, tagPillPad);

    qss += QStringLiteral(
        "QLabel#CardTallyBadge[tally=\"pgm\"] { background-color: %1; color: %2; font-weight: 800; font-size: 10px; border-radius: 4px; padding: 1px 6px; }"
        "QLabel#CardTallyBadge[tally=\"pvw\"] { background-color: %3; color: %4; font-weight: 800; font-size: 10px; border-radius: 4px; padding: 1px 6px; }"
        "QLabel#CollapsedTallyBadge[tally=\"pgm\"] { background-color: %1; color: %2; font-weight: bold; font-size: 9px; border-radius: 3px; padding: 0px 3px; }"
        "QLabel#CollapsedTallyBadge[tally=\"pvw\"] { background-color: %3; color: %4; font-weight: bold; font-size: 9px; border-radius: 3px; padding: 0px 3px; }"
        "QLabel#CollapsedTallyBadge[tally=\"none\"] { %5 }"
    ).arg(t.pgmBadgeBg, t.pgmBadgeFg, t.pvwBadgeBg, t.pvwBadgeFg, collapsedNoneCss);

    qss += QStringLiteral(
        "QPushButton#TriggersBadgeBtn { border-radius: 3px; font-size: 9px; font-weight: bold; padding: 0px 4px; }"
        "QPushButton#TriggersBadgeBtn[state=\"paused\"] { background-color: %1; color: %2; border: 1px solid %3; }"
        "QPushButton#TriggersBadgeBtn[state=\"active\"] { background-color: %4; color: %5; border: 1px solid %6; }"
        "QPushButton#TriggersBadgeBtn[state=\"exhausted\"] { background-color: %7; color: %8; border: 1px solid %9; }"
    ).arg(trigWarn.bg, trigWarn.fg, trigWarn.border,
          trigInfo.bg, trigInfo.fg, trigInfo.border,
          trigNeutral.bg, trigNeutral.fg, trigNeutral.border);

    qss += QStringLiteral(
        "QPushButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 3px; font-size: 10px; padding: 1px 3px;"
        "}"
        "QPushButton:hover:enabled { background-color: %4; }"
        "QPushButton:focus { border-color: %5; }"
        "QPushButton:disabled { color: %6; background-color: %7; border-color: %8; }"
    ).arg(t.bgButton, t.textPrimary, t.borderDefault, t.bgButtonHover,
          t.borderFocus, t.textDisabled, t.bgButtonDisabled, t.borderSubtle);

    qss += QStringLiteral(
        "QPushButton#CutButton:hover { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#CutButton:pressed { background-color: %2; color: %3; }"
        "QPushButton#LoopButton:checked { background-color: %4; border-color: %5; color: %3; }"
        "QPushButton#MuteButton:checked { background-color: %6; border-color: %7; color: %3; font-weight: bold; }"
        "QPushButton#AfvButton:checked { background-color: %8; border-color: %9; color: %3; font-weight: bold; }"
    ).arg(t.cutKeyHover, t.pgmBorder, t.onAirFg,
          t.accent, t.accentBorder,
          t.muteActiveBg, t.muteActiveBorder,
          t.afvActiveBg, t.afvActiveBorder);

    qss += QStringLiteral(
        "QPushButton#DskButton:checked { background-color: %1; border-color: %2; color: %3; font-weight: bold; }"
        "QPushButton#DskButton:checked[onAir=\"true\"] { background-color: %4; border-color: %5; color: %3; }"
        "QPushButton#DskButton[occupied=\"true\"] { border-color: %6; color: %7; }"
        "QPushButton#QuickActionButton { background-color: %8; border-color: %9; color: %10; font-size: 11px; padding: 0px; }"
        "QPushButton#QuickActionButton:hover:enabled { background-color: %11; border-color: %12; color: %13; }"
    ).arg(t.accent, t.accentBorder, t.onAirFg,
          t.dskOnAirBg, t.dskOnAirBorder,
          t.dskOccupiedBorder, t.dskOccupiedFg,
          t.bgSurface, t.borderSubtle)
     .arg(t.textSecondary, t.bgButtonHover, t.borderStrong, t.textPrimary);

    qss += QStringLiteral(
        "QSlider::groove:horizontal { height: 4px; background: %1; border-radius: 2px; }"
        "QSlider#MediaScrubber::sub-page:horizontal { background: %2; border-radius: 2px; }"
        "QSlider#VolumeSlider::sub-page:horizontal { background: %3; border-radius: 2px; }"
        "QSlider::handle:horizontal { background: %4; border: 1px solid %5; width: 10px; height: 10px; margin: -3px 0; border-radius: 5px; }"
        "QSlider::handle:horizontal:disabled { background: %6; border-color: %7; }"
        "QSlider#CollapsedVolumeSlider::groove:vertical { width: 4px; background: %1; border-radius: 2px; }"
        "QSlider#CollapsedVolumeSlider::add-page:vertical { background: %3; border-radius: 2px; }"
        "QSlider#CollapsedVolumeSlider::handle:vertical { background: %4; border: 1px solid %5; width: 12px; height: 8px; margin: 0 -4px; border-radius: 4px; }"
        "QSlider#CollapsedVolumeSlider::handle:vertical:disabled { background: %6; border-color: %7; }"
    ).arg(t.sliderGroove, t.accent, t.pvwBorder, t.sliderHandle, t.sliderHandleBorder,
          t.sliderHandleDisabled, t.borderSubtle);

    setStyleSheet(qss);
    applyTallyStyle();
}

void InputCardWidget::applyTallyStyle()
{
    const QString shortTag = shortCategoryTag(entry_.categoryId, entry_.categoryName, entry_.isVirtualInput, entry_.isPlaylist);
    QString tallyProp = QStringLiteral("none");

    switch (tallyState_) {
    case TallyState::Program:
        tallyProp = QStringLiteral("pgm");
        if (tallyBadge_) {
            tallyBadge_->setText(QStringLiteral("PGM"));
            tallyBadge_->setProperty("tally", tallyProp);
            tallyBadge_->show();
            ThemeStyle::repolish(tallyBadge_);
        }
        if (collapsedTallyBadge_) {
            collapsedTallyBadge_->setText(QStringLiteral("PGM"));
            collapsedTallyBadge_->setProperty("tally", tallyProp);
            ThemeStyle::repolish(collapsedTallyBadge_);
        }
        break;

    case TallyState::Preview:
        tallyProp = QStringLiteral("pvw");
        if (tallyBadge_) {
            tallyBadge_->setText(QStringLiteral("PVW"));
            tallyBadge_->setProperty("tally", tallyProp);
            tallyBadge_->show();
            ThemeStyle::repolish(tallyBadge_);
        }
        if (collapsedTallyBadge_) {
            collapsedTallyBadge_->setText(QStringLiteral("PVW"));
            collapsedTallyBadge_->setProperty("tally", tallyProp);
            ThemeStyle::repolish(collapsedTallyBadge_);
        }
        break;

    case TallyState::None:
    default:
        if (tallyBadge_) {
            tallyBadge_->hide();
        }
        if (collapsedTallyBadge_) {
            collapsedTallyBadge_->setText(shortTag);
            collapsedTallyBadge_->setProperty("tally", tallyProp);
            ThemeStyle::repolish(collapsedTallyBadge_);
        }
        break;
    }

    if (property("tally").toString() != tallyProp) {
        setProperty("tally", tallyProp);
        ThemeStyle::repolish(this);
    }
}

void InputCardWidget::syncPlaylistUi()
{
    if (!isPlaylistMode()) {
        return;
    }

    const PlaylistSnapshot snap = playlistController_->snapshot(entry_.weakSource);
    const int totalCount = static_cast<int>(snap.items.size());
    int enabledCount = 0;
    for (const auto &item : snap.items) {
        if (item.enabled) {
            ++enabledCount;
        }
    }

    const bool hasAnyItem = totalCount > 0;
    const bool hasEnabledItem = enabledCount > 0;

    if (prevItemButton_) {
        prevItemButton_->setEnabled(hasEnabledItem);
    }
    if (nextItemButton_) {
        nextItemButton_->setEnabled(hasEnabledItem);
    }
    if (playPauseButton_) {
        playPauseButton_->setEnabled(hasEnabledItem || snap.playing);
        playPauseButton_->setText((snap.playing && !snap.paused) ? QStringLiteral("❚❚") : QStringLiteral("▶"));
    }
    if (restartButton_) {
        restartButton_->setEnabled(hasEnabledItem || snap.playing);
    }
    if (loopButton_) {
        loopButton_->setEnabled(hasAnyItem);
        QSignalBlocker blocker(loopButton_);
        loopButton_->setChecked(snap.loopPlaylist);
    }

    if (playlistItemLabel_) {
        QString labelText;
        QString tooltipText;
        if (!hasAnyItem) {
            labelText = i18n::tr("Card.PlaylistEmpty");
            tooltipText = i18n::tr("Card.PlaylistEmptyTip");
        } else if (snap.currentIndex >= 0 && snap.currentIndex < totalCount) {
            const QString title = snap.items[static_cast<size_t>(snap.currentIndex)].displayName;
            labelText = QStringLiteral("[%1/%2] %3")
                            .arg(QString::number(snap.currentIndex + 1),
                                 QString::number(totalCount),
                                 title);
            tooltipText = labelText;
        } else {
            labelText = i18n::trPluralFmt(totalCount, "Card.PlaylistItemCount.One", "Card.PlaylistItemCount.Many", totalCount);
            tooltipText = hasEnabledItem
                ? i18n::trPluralFmt(totalCount, "Card.PlaylistReadyTip.One", "Card.PlaylistReadyTip.Many", totalCount, enabledCount)
                : i18n::trPluralFmt(totalCount, "Card.PlaylistAllDisabledTip.One", "Card.PlaylistAllDisabledTip.Many", totalCount);
        }
        rawPlaylistItemText_ = labelText;
        playlistItemLabel_->setToolTip(tooltipText);
        updateElidedLabels();
    }

    updatePlaylistProgressUi(snap.currentMs, snap.durationMs, snap.playing && !snap.paused);
}

void InputCardWidget::updatePlaylistProgressUi(qint64 currentMs, qint64 durationMs, bool playing)
{
    if (!isPlaylistMode()) {
        return;
    }

    cachedDurationMs_ = durationMs;

    if (playPauseButton_) {
        playPauseButton_->setText(playing ? QStringLiteral("❚❚") : QStringLiteral("▶"));
    }

    if (mediaSlider_) {
        const bool canSeek = durationMs > 0;
        mediaSlider_->setEnabled(canSeek);
        if (!isSeekingMedia_) {
            QSignalBlocker blocker(mediaSlider_);
            if (canSeek) {
                const qint64 ratio = (currentMs * 1000) / durationMs;
                mediaSlider_->setValue(static_cast<int>(std::clamp<qint64>(ratio, 0, 1000)));
            } else {
                mediaSlider_->setValue(0);
            }
        }
    }

    if (mediaTimeLabel_) {
        mediaTimeLabel_->setEnabled(durationMs > 0);
        mediaTimeLabel_->setText(durationMs > 0 ? formatCountdown(currentMs, durationMs) : QStringLiteral("--:--"));
    }
}

void InputCardWidget::updateMediaControlsState()
{
    if (isPlaylistMode()) {
        syncPlaylistUi();
        return;
    }

    const bool hasMedia = mediaController_ && mediaController_->hasMedia();
    const bool playing = hasMedia && mediaController_->isPlaying();

    playPauseButton_->setEnabled(hasMedia);
    if (restartButton_) {
        restartButton_->setEnabled(hasMedia);
    }
    loopButton_->setEnabled(hasMedia);
    mediaSlider_->setEnabled(hasMedia && cachedDurationMs_ > 0);
    mediaTimeLabel_->setEnabled(hasMedia);

    playPauseButton_->setText(playing ? QStringLiteral("❚❚") : QStringLiteral("▶"));
    if (!hasMedia) {
        mediaTimeLabel_->setText(QStringLiteral("--:--"));
    }
}

void InputCardWidget::updateProgressUi(qint64 currentMs, qint64 durationMs)
{
    cachedDurationMs_ = std::max<qint64>(0, durationMs);
    const bool hasMedia = mediaController_ && mediaController_->hasMedia();
    mediaSlider_->setEnabled(hasMedia && cachedDurationMs_ > 0);

    if (isSeekingMedia_) {
        return;
    }

    if (!hasMedia) {
        QSignalBlocker blocker(mediaSlider_);
        mediaSlider_->setValue(0);
        mediaTimeLabel_->setText(QStringLiteral("--:--"));
        return;
    }

    int sliderValue = 0;
    if (cachedDurationMs_ > 0) {
        sliderValue = static_cast<int>(std::clamp<qint64>((currentMs * 1000) / cachedDurationMs_, 0, 1000));
    }

    {
        QSignalBlocker blocker(mediaSlider_);
        mediaSlider_->setValue(sliderValue);
    }
    mediaTimeLabel_->setText(formatCountdown(currentMs, cachedDurationMs_));
}

void InputCardWidget::updateAudioUi(bool hasAudio, bool muted, int volumePercent)
{
    hasAudio_ = hasAudio;
    isMuted_ = muted;
    const int vol = hasAudio ? std::clamp(volumePercent, 0, 100) : 100;

    muteButton_->setEnabled(hasAudio);
    if (afvButton_) {
        afvButton_->setEnabled(hasAudio);
    }
    volumeSlider_->setEnabled(hasAudio);

    if (collapsedMuteBtn_) {
        collapsedMuteBtn_->setEnabled(hasAudio);
    }
    if (collapsedAfvBtn_) {
        collapsedAfvBtn_->setEnabled(hasAudio);
    }
    if (collapsedVolumeSlider_) {
        collapsedVolumeSlider_->setEnabled(hasAudio);
    }

    syncVuMeterVisibility();

    {
        QSignalBlocker blocker(muteButton_);
        muteButton_->setChecked(hasAudio && muted);
    }
    if (collapsedMuteBtn_) {
        QSignalBlocker blocker(collapsedMuteBtn_);
        collapsedMuteBtn_->setChecked(hasAudio && muted);
    }
    {
        QSignalBlocker blocker(volumeSlider_);
        volumeSlider_->setValue(vol);
    }
    if (collapsedVolumeSlider_) {
        QSignalBlocker blocker(collapsedVolumeSlider_);
        collapsedVolumeSlider_->setValue(vol);
    }
}

QString InputCardWidget::formatCountdown(qint64 currentMs, qint64 durationMs)
{
    if (durationMs <= 0) {
        return QStringLiteral("--:--");
    }

    const qint64 remainingMs = std::max<qint64>(0, durationMs - std::max<qint64>(0, currentMs));
    const qint64 totalSeconds = (remainingMs + 500) / 1000;
    const qint64 hours = totalSeconds / 3600;
    const qint64 minutes = (totalSeconds % 3600) / 60;
    const qint64 seconds = totalSeconds % 60;

    if (hours > 0) {
        return QStringLiteral("-%1:%2:%3")
            .arg(hours)
            .arg(minutes, 2, 10, QChar('0'))
            .arg(seconds, 2, 10, QChar('0'));
    }

    return QStringLiteral("-%1:%2")
        .arg(minutes, 2, 10, QChar('0'))
        .arg(seconds, 2, 10, QChar('0'));
}

void InputCardWidget::mousePressEvent(QMouseEvent *event)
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

void InputCardWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (leftPressed_ && (event->buttons() & Qt::LeftButton)) {
        const QPoint curGlobal = event->globalPosition().toPoint();
        if (!dragging_) {
            if ((curGlobal - dragStartGlobalPos_).manhattanLength() >= QApplication::startDragDistance()) {
                dragging_ = true;
                setCursor(Qt::ClosedHandCursor);
                emit dragStarted(this);
            }
        }
        if (dragging_) {
            emit dragMoved(this, curGlobal);
        }
        event->accept();
        return;
    }
    QFrame::mouseMoveEvent(event);
}

void InputCardWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton && leftPressed_) {
        const bool wasDragging = dragging_;
        leftPressed_ = false;
        dragging_ = false;
        setCursor(Qt::PointingHandCursor);

        if (wasDragging) {
            emit dragFinished(this, event->globalPosition().toPoint());
        } else {
            emit previewRequested(entry_.weakSource);
        }
        event->accept();
        return;
    }
    QFrame::mouseReleaseEvent(event);
}

void InputCardWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (event->button() == Qt::LeftButton) {
        leftPressed_ = false;
        dragging_ = false;
        setCursor(Qt::PointingHandCursor);
        emit cutRequested(entry_.weakSource);
        event->accept();
        return;
    }
    QFrame::mouseDoubleClickEvent(event);
}

void InputCardWidget::contextMenuEvent(QContextMenuEvent *event)
{
    showActionMenu(event->globalPos());
    event->accept();
}

void InputCardWidget::showActionMenu(const QPoint &globalPos)
{
    const OBSWeakSource weak = entry_.weakSource;
    const QString name = entry_.name;

    // Sem parent (QObject na stack) para evitar double-free caso o card seja recriado durante exec()
    // Herda nativamente o estilo QMenu do tema OBS ativo (Light ou Dark)
    QMenu menu;

    menu.addAction(i18n::tr("Card.Menu.SendToPreview"), this, [this, weak]() {
        emit previewRequested(weak);
    });
    menu.addAction(i18n::tr("Card.Menu.CutToProgram"), this, [this, weak]() {
        emit cutRequested(weak);
    });
    menu.addSeparator();

    if (entry_.isPlaylist) {
        menu.addAction(i18n::tr("Card.Menu.EditPlaylist"), this, [this, weak]() {
            emit playlistEditorRequested(weak);
        });
        if (playlistController_) {
            const PlaylistSnapshot snap = playlistController_->snapshot(weak);
            const QPointer<PlaylistController> plCtrl(playlistController_);
            menu.addAction(i18n::tr("Card.Menu.PlaylistPrev"), this, [plCtrl, weak]() {
                if (plCtrl) {
                    plCtrl->previousItem(weak);
                }
            });
            menu.addAction(i18n::tr("Card.Menu.PlaylistNext"), this, [plCtrl, weak]() {
                if (plCtrl) {
                    plCtrl->nextItem(weak);
                }
            });
            QAction *restartItemAct = menu.addAction(i18n::tr("Card.Menu.PlaylistRestartItem"), this, [plCtrl, weak]() {
                if (plCtrl) {
                    plCtrl->restartCurrentItem(weak);
                }
            });
            restartItemAct->setEnabled(!snap.items.empty());
            menu.addSeparator();

            QAction *autoplayAct = menu.addAction(i18n::tr("Card.Menu.AutoplayOnPgm"));
            autoplayAct->setCheckable(true);
            autoplayAct->setChecked(snap.autoplayOnProgram);
            connect(autoplayAct, &QAction::triggered, this, [plCtrl, weak](bool checked) {
                if (plCtrl) {
                    plCtrl->setAutoplayOnProgram(weak, checked);
                }
            });

            QAction *stopLeaveAct = menu.addAction(i18n::tr("Card.Menu.StopOnLeavePgm"));
            stopLeaveAct->setCheckable(true);
            stopLeaveAct->setChecked(snap.stopOnLeaveProgram);
            connect(stopLeaveAct, &QAction::triggered, this, [plCtrl, weak](bool checked) {
                if (plCtrl) {
                    plCtrl->setStopOnLeaveProgram(weak, checked);
                }
            });

            QAction *restartLeaveAct = menu.addAction(i18n::tr("Card.Menu.RestartOnLeavePgm"));
            restartLeaveAct->setCheckable(true);
            restartLeaveAct->setChecked(snap.restartOnLeaveProgram);
            connect(restartLeaveAct, &QAction::triggered, this, [plCtrl, weak](bool checked) {
                if (plCtrl) {
                    plCtrl->setRestartOnLeaveProgram(weak, checked);
                }
            });
        }
    } else {
        menu.addAction(i18n::tr("Card.Menu.SourceProperties"), this, [this, weak]() {
            emit propertiesRequested(weak);
        });
    }
    menu.addAction(i18n::tr("Card.Menu.FiltersColor"), this, [this, weak]() {
        emit filtersRequested(weak);
    });
    menu.addAction(i18n::tr("Card.Menu.CopyFilters"), this, [this, weak]() {
        emit copyFiltersRequested(weak);
    });
    QAction *pasteFiltersAct = menu.addAction(i18n::tr("Card.Menu.PasteFilters"), this, [this, weak]() {
        emit pasteFiltersRequested(weak);
    });
    pasteFiltersAct->setEnabled(obs_inputswitcher::FilterClipboard::hasFilters());

    QAction *transformAction = menu.addAction(i18n::tr("Card.Menu.Transform"), this, [this, weak]() {
        emit transformRequested(weak);
    });
    transformAction->setEnabled(entry_.hasPrimarySource);

    menu.addAction(i18n::tr("Card.Menu.Layers"), this, [this, weak]() {
        emit layersRequested(weak);
    });

    menu.addAction(i18n::tr("Card.Menu.Triggers"), this, [this, weak, name]() {
        emit triggersRequested(weak, name);
    });

    QAction *interactAction = menu.addAction(i18n::tr("Card.Menu.Interact"), this, [this, weak]() {
        emit interactionRequested(weak);
    });
    interactAction->setEnabled(entry_.supportsInteraction);

    if (entry_.primarySourceTypeId == QLatin1String("browser_source")) {
        menu.addAction(i18n::tr("Card.Menu.RefreshBrowser"), this, [this, weak]() {
            emit refreshBrowserRequested(weak);
        });
    }

    menu.addAction(i18n::tr("Card.Menu.TakeScreenshot"), this, [this, weak]() {
        emit screenshotRequested(weak);
    });
    menu.addAction(i18n::tr("Card.Menu.OpenProjector"), this, [this, weak]() {
        emit projectorRequested(weak);
    });

    menu.addSeparator();

    menu.addAction(
        collapsed_ ? i18n::tr("Card.Menu.ExpandCard") : i18n::tr("Card.Menu.CollapseCard"),
        this,
        [this, weak]() {
            const bool next = !collapsed_;
            setCollapsed(next);
            emit collapseToggleRequested(weak, next);
        });

    menu.addAction(i18n::tr("Card.Menu.DuplicateInput"), this, [this, weak, name]() {
        emit duplicateInputRequested(weak, name);
    });

    menu.addAction(i18n::tr("Card.Menu.CreateVirtualInput"), this, [this, weak, name]() {
        emit virtualInputRequested(weak, name);
    });

    QMenu *tagMenu = menu.addMenu(i18n::tr("Card.Menu.TagColor"));
    for (const auto &preset : kTagColorPresets) {
        const QString hex = QString::fromLatin1(preset.hex);
        QAction *act = tagMenu->addAction(
            makeColorSwatchIcon(hex),
            i18n::tr(preset.labelKey),
            this,
            [this, weak, hex]() {
                emit tagColorChangeRequested(weak, hex);
            });
        act->setCheckable(true);
        act->setChecked(entry_.tagColor.compare(hex, Qt::CaseInsensitive) == 0);
    }

    QMenu *catMenu = menu.addMenu(i18n::tr("Card.Menu.GridCategory"));
    catMenu->addAction(i18n::tr("Common.Automatic"), this, [this, weak]() {
        emit categoryChangeRequested(weak, QString());
    });
    catMenu->addSeparator();
    for (const InputCategoryInfo &cat : availableCategories_) {
        QAction *act = catMenu->addAction(cat.name, this, [this, weak, catId = cat.id]() {
            emit categoryChangeRequested(weak, catId);
        });
        act->setCheckable(true);
        act->setChecked(entry_.categoryId == cat.id);
    }

    menu.addAction(i18n::tr("Card.Menu.RenameInput"), this, [this, weak, name]() {
        emit renameRequested(weak, name);
    });
    menu.addSeparator();
    menu.addAction(i18n::tr("Card.Menu.RemoveInput"), this, [this, weak, name]() {
        emit removeRequested(weak, name);
    });

    menu.exec(globalPos);
}

QString InputCardWidget::shortCategoryTag(const QString &categoryId, const QString &categoryName, bool isVirtual, bool isPlaylist)
{
    QString code;
    if (categoryId == QLatin1String(InputManager::kCatCamera)) {
        code = i18n::tr("Category.Badge.Cam");
    } else if (categoryId == QLatin1String(InputManager::kCatMedia)) {
        code = i18n::tr("Category.Badge.Media");
    } else if (categoryId == QLatin1String(InputManager::kCatGraphics)) {
        code = i18n::tr("Category.Badge.Gfx");
    } else if (categoryId == QLatin1String(InputManager::kCatAudio)) {
        code = i18n::tr("Category.Badge.Aud");
    } else {
        const QString clean = categoryName.trimmed().toUpper();
        code = clean.isEmpty() ? i18n::tr("Category.Badge.Cat") : clean.left(3);
    }
    if (isPlaylist) {
        return isVirtual ? i18n::tr("Category.Badge.PlaylistVirtual") : i18n::tr("Category.Badge.Playlist");
    }
    return isVirtual ? i18n::trFmt("Category.Badge.VirtualFormat", code) : code;
}
