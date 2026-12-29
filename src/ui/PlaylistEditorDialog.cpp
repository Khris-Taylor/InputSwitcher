#include "ui/PlaylistEditorDialog.hpp"
#include "core/I18n.hpp"
#include "ui/FloatingDockController.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDockWidget>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QResizeEvent>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

#include <algorithm>

namespace i18n = obs_inputswitcher::i18n;

PlaylistEditorDialog::PlaylistEditorDialog(PlaylistController *controller,
                                           const OBSWeakSource &sceneWeak,
                                           QWidget *parent)
    : QWidget(parent),
      controller_(controller),
      sceneWeak_(sceneWeak)
{
    setObjectName(QStringLiteral("PlaylistEditorDock"));
    setWindowTitle(i18n::tr("Playlist.WindowTitle"));

    dockController_ = new FloatingDockController(
        this,
        i18n::tr("Playlist.WindowTitle"),
        Qt::BottomDockWidgetArea,
        this,
        QStringLiteral("playlist"));
    connect(dockController_, &FloatingDockController::detachedChanged,
            this, [this](bool) { updateFloatButtonState(); });

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() {
        applyTheme();
        syncFromController();
    });

    if (controller_) {
        connect(controller_, &PlaylistController::playlistChanged,
                this, [this](const QString &sceneName) {
                    const QString prevScene = currentSceneName();
                    refreshPlaylistSelector();
                    if (sceneName == prevScene || sceneName == currentSceneName() || !sceneWeak_) {
                        syncFromController();
                    }
                });
        connect(controller_, &PlaylistController::playbackProgressChanged,
                this, &PlaylistEditorDialog::onProgressUpdated);
    }

    refreshPlaylistSelector();
    syncFromController();
    updateFloatButtonState();
}

PlaylistEditorDialog::~PlaylistEditorDialog()
{
    if (dockController_) {
        dockController_->prepareForShutdown();
    }
}

void PlaylistEditorDialog::setSceneWeak(const OBSWeakSource &sceneWeak)
{
    sceneWeak_ = sceneWeak;
    refreshPlaylistSelector();
    syncFromController();
}

void PlaylistEditorDialog::openForScene(const OBSWeakSource &sceneWeak)
{
    setSceneWeak(sceneWeak);

    if (dockController_ && dockController_->isDetached()) {
        dockController_->focusFloatingPanel();
        return;
    }

    if (dockController_) {
        dockController_->attachToCurrentHostDock();
        if (QDockWidget *dock = dockController_->hostDock()) {
            dock->setVisible(true);
            dock->raise();
            dock->activateWindow();
            return;
        }
    }

    show();
    raise();
    activateWindow();
}

void PlaylistEditorDialog::refreshPlaylistSelector()
{
    if (!playlistCombo_) {
        return;
    }

    const QSignalBlocker blocker(playlistCombo_);
    QString curName = currentSceneName();
    playlistCombo_->clear();

    const QStringList names = controller_ ? controller_->playlistSceneNames() : QStringList();
    if (names.isEmpty()) {
        sceneWeak_ = nullptr;
        playlistCombo_->addItem(i18n::tr("Playlist.NoneSelected"));
        playlistCombo_->setEnabled(false);
        return;
    }

    playlistCombo_->setEnabled(true);
    for (const QString &name : names) {
        playlistCombo_->addItem(name);
    }

    int targetIdx = curName.isEmpty() ? -1 : playlistCombo_->findText(curName);
    if (targetIdx < 0) {
        targetIdx = 0;
        if (controller_) {
            sceneWeak_ = controller_->playlistSceneWeak(names.first());
        }
    }
    playlistCombo_->setCurrentIndex(targetIdx);
}

bool PlaylistEditorDialog::isDetached() const
{
    return dockController_ && dockController_->isDetached();
}

void PlaylistEditorDialog::setDetached(bool detached)
{
    if (dockController_) {
        dockController_->setDetached(detached);
    }
}

void PlaylistEditorDialog::ensureDockFeatures()
{
    if (dockController_) {
        dockController_->attachToCurrentHostDock();
    }
    updateFloatButtonState();
}

QSize PlaylistEditorDialog::sizeHint() const
{
    return QSize(760, 360);
}

QSize PlaylistEditorDialog::minimumSizeHint() const
{
    return QSize(280, 220);
}

void PlaylistEditorDialog::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    ensureDockFeatures();
    refreshPlaylistSelector();
    updateResponsiveLayout();
    updateStatusLabelElision();
}

void PlaylistEditorDialog::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    updateResponsiveLayout();
    updateStatusLabelElision();
}

void PlaylistEditorDialog::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
        syncFromController();
    }
}

void PlaylistEditorDialog::mousePressEvent(QMouseEvent *event)
{
    if (event && event->button() == Qt::LeftButton && headerWidget_ && dockController_) {
        if (dockController_->isDetached() &&
            headerWidget_->geometry().contains(event->pos())) {
            dockController_->beginSystemDrag();
            event->accept();
            return;
        }
    }
    QWidget::mousePressEvent(event);
}

void PlaylistEditorDialog::updateFloatButtonState()
{
    if (!floatToggleBtn_) {
        return;
    }
    const bool floating = isDetached();
    floatToggleBtn_->setText(floating ? i18n::tr("Common.Dock") : i18n::tr("Common.Undock"));
    floatToggleBtn_->setToolTip(floating
        ? i18n::tr("Playlist.RedockTip")
        : i18n::tr("Playlist.UndockTip"));
}

void PlaylistEditorDialog::setStatusText(const QString &text)
{
    rawStatusText_ = text;
    if (statusLabel_) {
        statusLabel_->setToolTip(text);
    }
    updateStatusLabelElision();
}

void PlaylistEditorDialog::updateStatusLabelElision()
{
    if (!statusLabel_) {
        return;
    }
    const int availW = std::max(80, statusLabel_->width());
    const QFontMetrics fm(statusLabel_->font());
    statusLabel_->setText(fm.elidedText(rawStatusText_, Qt::ElideRight, availW));
}

void PlaylistEditorDialog::updateResponsiveLayout()
{
    const int w = width() > 0 ? width() : sizeHint().width();
    const int tier = (w >= 640) ? 0
                   : (w >= 560) ? 1
                   : (w >= 460) ? 2
                   : (w >= 400) ? 3
                   : (w >= 340) ? 4
                                : 5;

    if (tier == lastCompactTier_) {
        return;
    }
    lastCompactTier_ = tier;

    const bool wide = (w >= 560);
    const bool compactTable = (w < 460);
    const bool tinyButtons = (w < 420);

    if (titleLabel_) {
        titleLabel_->setVisible(w >= 380);
    }
    if (moveDockBtn_) {
        moveDockBtn_->setText(i18n::tr("Common.Move"));
    }
    updateFloatButtonState();

    // Grade de checkboxes: 3x2 em largura ampla, 2x3 em largura compacta
    if (optsGrid_) {
        optsGrid_->removeWidget(autoplayCheck_);
        optsGrid_->removeWidget(autoAdvanceCheck_);
        optsGrid_->removeWidget(loopCheck_);
        optsGrid_->removeWidget(stopOnLeaveCheck_);
        optsGrid_->removeWidget(restartOnLeaveCheck_);
        optsGrid_->removeWidget(transitionWidget_);

        if (wide) {
            autoplayCheck_->setText(i18n::tr("Playlist.Opt.AutoplayFull"));
            autoAdvanceCheck_->setText(i18n::tr("Playlist.Opt.AutoAdvanceFull"));
            loopCheck_->setText(i18n::tr("Playlist.Opt.LoopFull"));
            stopOnLeaveCheck_->setText(i18n::tr("Playlist.Opt.StopOnLeaveFull"));
            restartOnLeaveCheck_->setText(i18n::tr("Playlist.Opt.RestartOnLeaveFull"));

            optsGrid_->addWidget(autoplayCheck_, 0, 0);
            optsGrid_->addWidget(autoAdvanceCheck_, 0, 1);
            optsGrid_->addWidget(loopCheck_, 0, 2);
            optsGrid_->addWidget(stopOnLeaveCheck_, 1, 0);
            optsGrid_->addWidget(restartOnLeaveCheck_, 1, 1);
            optsGrid_->addWidget(transitionWidget_, 1, 2);
            optsGrid_->setColumnStretch(0, 1);
            optsGrid_->setColumnStretch(1, 1);
            optsGrid_->setColumnStretch(2, 1);
        } else {
            autoplayCheck_->setText(i18n::tr("Playlist.Opt.AutoplayShort"));
            autoAdvanceCheck_->setText(i18n::tr("Playlist.Opt.AutoAdvanceShort"));
            loopCheck_->setText(i18n::tr("Playlist.Opt.LoopShort"));
            stopOnLeaveCheck_->setText(i18n::tr("Playlist.Opt.StopOnLeaveShort"));
            restartOnLeaveCheck_->setText(i18n::tr("Playlist.Opt.RestartOnLeaveShort"));

            optsGrid_->addWidget(autoplayCheck_, 0, 0);
            optsGrid_->addWidget(autoAdvanceCheck_, 0, 1);
            optsGrid_->addWidget(loopCheck_, 1, 0);
            optsGrid_->addWidget(stopOnLeaveCheck_, 1, 1);
            optsGrid_->addWidget(restartOnLeaveCheck_, 2, 0);
            optsGrid_->addWidget(transitionWidget_, 2, 1);
            optsGrid_->setColumnStretch(0, 1);
            optsGrid_->setColumnStretch(1, 1);
            optsGrid_->setColumnStretch(2, 0);
        }
    }

    // Colunas e cabeçalhos da tabela
    if (itemsTable_) {
        itemsTable_->setColumnHidden(3, w < 340);
        if (compactTable) {
            itemsTable_->setHorizontalHeaderLabels({
                QStringLiteral("✓"),
                QStringLiteral("#"),
                i18n::tr("Playlist.Col.File"),
                i18n::tr("Playlist.Col.Type"),
                i18n::tr("Playlist.Col.DurationShort")
            });
            itemsTable_->setColumnWidth(0, 34);
            itemsTable_->setColumnWidth(1, 38);
            itemsTable_->setColumnWidth(3, 54);
            itemsTable_->setColumnWidth(4, 86);
        } else {
            itemsTable_->setHorizontalHeaderLabels({
                i18n::tr("Playlist.Col.Active"),
                QStringLiteral("#"),
                i18n::tr("Playlist.Col.File"),
                i18n::tr("Playlist.Col.Type"),
                i18n::tr("Playlist.Col.Duration")
            });
            itemsTable_->setColumnWidth(0, 48);
            itemsTable_->setColumnWidth(1, 46);
            itemsTable_->setColumnWidth(3, 72);
            itemsTable_->setColumnWidth(4, 112);
        }
    }

    // Barra de ferramentas da lista
    if (wide) {
        addFilesBtn_->setText(i18n::tr("Playlist.Btn.AddFiles"));
        moveUpBtn_->setText(i18n::tr("Playlist.Btn.MoveUp"));
        moveDownBtn_->setText(i18n::tr("Playlist.Btn.MoveDown"));
        enableAllBtn_->setText(i18n::tr("Playlist.Btn.EnableAll"));
        disableAllBtn_->setText(i18n::tr("Playlist.Btn.DisableAll"));
        removeBtn_->setText(i18n::tr("Playlist.Btn.RemoveItem"));
        clearBtn_->setText(i18n::tr("Playlist.Btn.Clear"));
    } else {
        addFilesBtn_->setText(w < 400 ? i18n::tr("Playlist.Btn.AddFilesTiny") : i18n::tr("Playlist.Btn.AddFilesShort"));
        moveUpBtn_->setText(QStringLiteral("▲"));
        moveDownBtn_->setText(QStringLiteral("▼"));
        enableAllBtn_->setText(i18n::tr("Playlist.Btn.EnableAllShort"));
        disableAllBtn_->setText(i18n::tr("Playlist.Btn.DisableAllShort"));
        removeBtn_->setText(tinyButtons ? QStringLiteral("✕") : i18n::tr("Playlist.Btn.RemoveItemShort"));
        clearBtn_->setText(i18n::tr("Playlist.Btn.Clear"));
    }

    // Barra inferior de transporte
    if (wide) {
        prevBtn_->setText(i18n::tr("Playlist.Btn.Prev"));
        playPauseBtn_->setText(isPlayingUi_ ? i18n::tr("Playlist.Btn.Pause") : i18n::tr("Playlist.Btn.Play"));
        stopBtn_->setText(i18n::tr("Playlist.Btn.Stop"));
        nextBtn_->setText(i18n::tr("Playlist.Btn.Next"));
        if (hideBtn_) {
            hideBtn_->setText(i18n::tr("Playlist.Btn.HidePanel"));
        }
        if (hintLabel_) {
            hintLabel_->setVisible(w >= 640);
        }
    } else {
        const bool iconTransport = (w < 440);
        prevBtn_->setText(iconTransport ? QStringLiteral("⏮") : i18n::tr("Playlist.Btn.PrevShort"));
        playPauseBtn_->setText(iconTransport
            ? (isPlayingUi_ ? QStringLiteral("❚❚") : QStringLiteral("▶"))
            : (isPlayingUi_ ? i18n::tr("Playlist.Btn.Pause") : i18n::tr("Playlist.Btn.Play")));
        stopBtn_->setText(iconTransport ? QStringLiteral("⏹") : i18n::tr("Playlist.Btn.Stop"));
        nextBtn_->setText(iconTransport ? QStringLiteral("⏭") : i18n::tr("Playlist.Btn.NextShort"));
        if (hideBtn_) {
            hideBtn_->setText(tinyButtons ? i18n::tr("Playlist.Btn.HidePanelShort") : i18n::tr("Playlist.Btn.HidePanel"));
        }
        if (hintLabel_) {
            hintLabel_->setVisible(false);
        }
    }
}

void PlaylistEditorDialog::hideEditorPanel()
{
    if (isDetached()) {
        if (dockController_ && dockController_->isGroupedInFloatingWindow()) {
            dockController_->setDetached(false);
            if (QDockWidget *dock = dockController_->hostDock()) {
                dock->setVisible(false);
            }
            return;
        }
        if (QWidget *win = window()) {
            win->hide();
        }
        return;
    }

    if (dockController_) {
        dockController_->attachToCurrentHostDock();
        if (QDockWidget *dock = dockController_->hostDock()) {
            dock->setVisible(false);
            return;
        }
    }

    hide();
}

QString PlaylistEditorDialog::currentSceneName() const
{
    if (!sceneWeak_) {
        return {};
    }
    OBSSourceAutoRelease src = OBSGetStrongRef(sceneWeak_);
    if (!src) {
        return {};
    }
    const char *raw = obs_source_get_name(src.Get());
    return raw ? QString::fromUtf8(raw) : QString();
}

QString PlaylistEditorDialog::mediaTypeLabel(PlaylistMediaType type)
{
    switch (type) {
    case PlaylistMediaType::Video:
        return i18n::tr("Common.Video");
    case PlaylistMediaType::Audio:
        return i18n::tr("Common.Audio");
    case PlaylistMediaType::Image:
        return i18n::tr("Common.Image");
    }
    return i18n::tr("Common.Video");
}

QString PlaylistEditorDialog::formatCountdown(qint64 currentMs, qint64 durationMs)
{
    if (durationMs <= 0) {
        return QStringLiteral("--:--");
    }
    const qint64 remainingMs = std::max<qint64>(0, durationMs - std::max<qint64>(0, currentMs));
    const qint64 totalSec = (remainingMs + 500) / 1000;
    const qint64 hours = totalSec / 3600;
    const qint64 mins = (totalSec % 3600) / 60;
    const qint64 secs = totalSec % 60;
    if (hours > 0) {
        return QStringLiteral("-%1:%2:%3")
            .arg(hours)
            .arg(mins, 2, 10, QChar('0'))
            .arg(secs, 2, 10, QChar('0'));
    }
    return QStringLiteral("-%1:%2")
        .arg(mins, 2, 10, QChar('0'))
        .arg(secs, 2, 10, QChar('0'));
}

QString PlaylistEditorDialog::formatDurationHhMmSs(qint64 durationMs)
{
    if (durationMs <= 0) {
        return QStringLiteral("--:--:--");
    }
    const qint64 totalSec = (durationMs + 500) / 1000;
    const qint64 hours = totalSec / 3600;
    const qint64 mins = (totalSec % 3600) / 60;
    const qint64 secs = totalSec % 60;
    return QStringLiteral("%1:%2:%3")
        .arg(hours, 2, 10, QChar('0'))
        .arg(mins, 2, 10, QChar('0'))
        .arg(secs, 2, 10, QChar('0'));
}

void PlaylistEditorDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors danger = ThemeStyle::badge(t, ThemeStyle::Tone::Danger);

    QString qss;
    qss.reserve(2400);
    qss += QStringLiteral(
        "QWidget#PlaylistEditorDock { background-color: %1; color: %2; }"
        "QFrame#PlaylistHeaderBar { background-color: %5; border: 1px solid %6; border-radius: 6px; }"
        "QLabel { color: %3; background: transparent; }"
        "QLabel#PlaylistTitleLabel {"
        "  font-size: 11px; font-weight: 800; color: %7; background-color: %8;"
        "  border: 1px solid %9; border-radius: 4px; padding: 2px 7px;"
        "}"
        "QLabel#PlaylistTimeLabel { font-family: monospace; font-size: 13px; font-weight: bold; color: %2; }"
        "QLabel#PlaylistStatusLabel { font-size: 11px; color: %3; }"
        "QLabel#PlaylistHintLabel { color: %4; font-size: 11px; }"
    ).arg(t.bgWindow, t.textPrimary, t.textSecondary, t.textMuted,
          t.bgSurface, t.borderSubtle, t.accentSubtleFg, t.accentSubtleBg, t.accentSubtleBorder);

    qss += QStringLiteral(
        "QComboBox {"
        "  background-color: %1; border: 1px solid %2; border-radius: 4px;"
        "  color: %3; font-weight: bold; padding: 3px 8px; font-size: 11px;"
        "}"
        "QComboBox:focus { border-color: %4; }"
        "QComboBox QAbstractItemView { background-color: %1; color: %5; selection-background-color: %6; selection-color: %7; }"
        "QCheckBox { color: %5; spacing: 6px; font-size: 11px; background: transparent; }"
        "QCheckBox:disabled { color: %8; }"
    ).arg(t.bgInput, t.borderDefault, t.textAccent, t.borderFocus, t.textPrimary, t.accent, t.accentText, t.textDisabled);

    qss += QStringLiteral(
        "QTableWidget {"
        "  background-color: %1; alternate-background-color: %2; border: 1px solid %3;"
        "  border-radius: 6px; color: %4; gridline-color: %3;"
        "  selection-background-color: %5; selection-color: %6;"
        "}"
        "QHeaderView::section {"
        "  background-color: %7; color: %8; border: none;"
        "  border-bottom: 1px solid %9; padding: 5px 8px; font-weight: bold; font-size: 11px;"
        "}"
        "QSpinBox { background-color: %1; border: 1px solid %9; border-radius: 3px; color: %4; padding: 2px 4px; }"
    ).arg(t.bgInput, t.bgAltRow, t.borderSubtle, t.textPrimary, t.accent, t.accentText,
          t.bgHeader, t.textMuted, t.borderDefault);

    qss += QStringLiteral(
        "QPushButton {"
        "  background-color: %1; border: 1px solid %2; border-radius: 4px;"
        "  color: %3; padding: 3px 7px; font-size: 11px; font-weight: 600;"
        "}"
        "QPushButton:hover:enabled { background-color: %4; }"
        "QPushButton:focus { border-color: %5; }"
        "QPushButton:disabled { color: %6; background-color: %7; border-color: %8; }"
        "QPushButton#PrimaryBtn { background-color: %9; border-color: %10; color: %11; font-weight: bold; }"
    ).arg(t.bgButton, t.borderDefault, t.textPrimary, t.bgButtonHover, t.borderFocus,
          t.textDisabled, t.bgButtonDisabled, t.borderSubtle, t.accent)
     .arg(t.accentBorder, t.accentText);

    qss += QStringLiteral(
        "QPushButton#PrimaryBtn:hover:enabled { background-color: %1; }"
        "QPushButton#DangerBtn:hover:enabled { background-color: %2; border-color: %3; color: %4; }"
        "QSlider::groove:horizontal { height: 5px; background: %5; border-radius: 2px; }"
        "QSlider::sub-page:horizontal { background: %6; border-radius: 2px; }"
        "QSlider::handle:horizontal { background: %7; border: 1px solid %8; width: 12px; height: 12px; margin: -4px 0; border-radius: 6px; }"
    ).arg(t.accentHover, danger.border, danger.border, t.accentText,
          t.sliderGroove, t.accent, t.sliderHandle, t.sliderHandleBorder);

    setStyleSheet(qss);
}

void PlaylistEditorDialog::setupUi()
{
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(8, 8, 8, 8);
    mainLayout->setSpacing(5);

    // Linha 1: Seletor de Playlist, cronômetro e botões de janela/dock
    headerWidget_ = new QFrame(this);
    headerWidget_->setObjectName(QStringLiteral("PlaylistHeaderBar"));
    auto *headerLayout = new QHBoxLayout(headerWidget_);
    headerLayout->setContentsMargins(6, 4, 6, 4);
    headerLayout->setSpacing(6);

    titleLabel_ = new QLabel(i18n::tr("Playlist.Label"), headerWidget_);
    titleLabel_->setObjectName(QStringLiteral("PlaylistTitleLabel"));
    headerLayout->addWidget(titleLabel_);

    playlistCombo_ = new QComboBox(headerWidget_);
    playlistCombo_->setMinimumWidth(80);
    playlistCombo_->setMaximumWidth(260);
    playlistCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(playlistCombo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx < 0 || !controller_ || !playlistCombo_->isEnabled()) {
            return;
        }
        const QString name = playlistCombo_->itemText(idx);
        const OBSWeakSource nextWeak = controller_->playlistSceneWeak(name);
        if (nextWeak && nextWeak != sceneWeak_) {
            sceneWeak_ = nextWeak;
            syncFromController();
        }
    });
    headerLayout->addWidget(playlistCombo_, 1);

    timeLabel_ = new QLabel(QStringLiteral("--:--"), headerWidget_);
    timeLabel_->setObjectName(QStringLiteral("PlaylistTimeLabel"));
    headerLayout->addWidget(timeLabel_);

    moveDockBtn_ = new QPushButton(i18n::tr("Common.Move"), headerWidget_);
    moveDockBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    moveDockBtn_->setMinimumWidth(0);
    moveDockBtn_->setCursor(Qt::PointingHandCursor);
    moveDockBtn_->setToolTip(i18n::tr("Playlist.MoveTip"));
    connect(moveDockBtn_, &QPushButton::clicked, this, [this]() {
        if (!dockController_) {
            return;
        }
        QMenu menu(this);
        dockController_->populatePlacementMenu(&menu);
        menu.exec(moveDockBtn_->mapToGlobal(QPoint(0, moveDockBtn_->height())));
    });
    headerLayout->addWidget(moveDockBtn_);

    floatToggleBtn_ = new QPushButton(i18n::tr("Common.Undock"), headerWidget_);
    floatToggleBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    floatToggleBtn_->setMinimumWidth(0);
    floatToggleBtn_->setCursor(Qt::PointingHandCursor);
    connect(floatToggleBtn_, &QPushButton::clicked, this, [this]() {
        setDetached(!isDetached());
    });
    headerLayout->addWidget(floatToggleBtn_);

    mainLayout->addWidget(headerWidget_);

    // Linha 2 dedicada ao status (com elisão dinâmica para nunca sobrepor controles)
    statusLabel_ = new QLabel(i18n::tr("Playlist.EmptyList"), this);
    statusLabel_->setObjectName(QStringLiteral("PlaylistStatusLabel"));
    statusLabel_->setMinimumWidth(0);
    statusLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    mainLayout->addWidget(statusLabel_);

    progressSlider_ = new QSlider(Qt::Horizontal, this);
    progressSlider_->setRange(0, 1000);
    progressSlider_->setValue(0);
    progressSlider_->setEnabled(false);
    connect(progressSlider_, &QSlider::sliderPressed, this, [this]() {
        isSeeking_ = true;
    });
    connect(progressSlider_, &QSlider::sliderMoved, this, [this](int val) {
        if (!controller_ || cachedDurationMs_ <= 0) {
            return;
        }
        const qint64 targetMs = (cachedDurationMs_ * static_cast<qint64>(val)) / 1000;
        timeLabel_->setText(formatCountdown(targetMs, cachedDurationMs_));
        controller_->seekMs(sceneWeak_, targetMs);
    });
    connect(progressSlider_, &QSlider::sliderReleased, this, [this]() {
        isSeeking_ = false;
        if (!controller_ || cachedDurationMs_ <= 0) {
            return;
        }
        const qint64 targetMs = (cachedDurationMs_ * static_cast<qint64>(progressSlider_->value())) / 1000;
        controller_->seekMs(sceneWeak_, targetMs);
    });
    mainLayout->addWidget(progressSlider_);

    // Opções globais em grade adaptativa (3x2 em janela larga, 2x3 em painel estreito)
    optsGrid_ = new QGridLayout();
    optsGrid_->setContentsMargins(0, 0, 0, 0);
    optsGrid_->setHorizontalSpacing(10);
    optsGrid_->setVerticalSpacing(3);

    auto configureCheck = [](QCheckBox *chk) {
        chk->setMinimumWidth(0);
        chk->setMinimumHeight(20);
        chk->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    };

    autoplayCheck_ = new QCheckBox(i18n::tr("Playlist.Opt.AutoplayFull"), this);
    autoplayCheck_->setToolTip(i18n::tr("Playlist.Opt.AutoplayTip"));
    configureCheck(autoplayCheck_);
    connect(autoplayCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!syncingUi_ && controller_) {
            controller_->setAutoplayOnProgram(sceneWeak_, checked);
        }
    });

    autoAdvanceCheck_ = new QCheckBox(i18n::tr("Playlist.Opt.AutoAdvanceFull"), this);
    autoAdvanceCheck_->setToolTip(i18n::tr("Playlist.Opt.AutoAdvanceTip"));
    configureCheck(autoAdvanceCheck_);
    connect(autoAdvanceCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!syncingUi_ && controller_) {
            controller_->setAutoAdvance(sceneWeak_, checked);
        }
    });

    loopCheck_ = new QCheckBox(i18n::tr("Playlist.Opt.LoopFull"), this);
    loopCheck_->setToolTip(i18n::tr("Playlist.Opt.LoopTip"));
    configureCheck(loopCheck_);
    connect(loopCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!syncingUi_ && controller_) {
            controller_->setLoopPlaylist(sceneWeak_, checked);
        }
    });

    stopOnLeaveCheck_ = new QCheckBox(i18n::tr("Playlist.Opt.StopOnLeaveFull"), this);
    stopOnLeaveCheck_->setToolTip(i18n::tr("Playlist.Opt.StopOnLeaveTip"));
    configureCheck(stopOnLeaveCheck_);
    connect(stopOnLeaveCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!syncingUi_ && controller_) {
            controller_->setStopOnLeaveProgram(sceneWeak_, checked);
        }
    });

    restartOnLeaveCheck_ = new QCheckBox(i18n::tr("Playlist.Opt.RestartOnLeaveFull"), this);
    restartOnLeaveCheck_->setToolTip(i18n::tr("Playlist.Opt.RestartOnLeaveTip"));
    configureCheck(restartOnLeaveCheck_);
    connect(restartOnLeaveCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!syncingUi_ && controller_) {
            controller_->setRestartOnLeaveProgram(sceneWeak_, checked);
        }
    });

    transitionWidget_ = new QWidget(this);
    auto *trLayout = new QHBoxLayout(transitionWidget_);
    trLayout->setContentsMargins(0, 0, 0, 0);
    trLayout->setSpacing(4);

    transitionLabel_ = new QLabel(i18n::tr("Playlist.Opt.TransitionLabel"), transitionWidget_);
    trLayout->addWidget(transitionLabel_);

    transitionModeCombo_ = new QComboBox(transitionWidget_);
    transitionModeCombo_->addItem(i18n::tr("Playlist.Opt.TransitionCut"),
                                  static_cast<int>(PlaylistTransitionMode::Cut));
    transitionModeCombo_->addItem(i18n::tr("Playlist.Opt.TransitionFade"),
                                  static_cast<int>(PlaylistTransitionMode::Fade));
    transitionModeCombo_->setToolTip(i18n::tr("Playlist.Opt.TransitionTip"));
    connect(transitionModeCombo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
        if (syncingUi_ || !controller_) {
            return;
        }
        const auto mode = static_cast<PlaylistTransitionMode>(transitionModeCombo_->currentData().toInt());
        if (transitionDurationSpin_) {
            transitionDurationSpin_->setEnabled(mode == PlaylistTransitionMode::Fade);
        }
        controller_->setTransitionMode(sceneWeak_, mode);
    });
    trLayout->addWidget(transitionModeCombo_);

    transitionDurationSpin_ = new QSpinBox(transitionWidget_);
    transitionDurationSpin_->setRange(100, 5000);
    transitionDurationSpin_->setSingleStep(100);
    transitionDurationSpin_->setValue(500);
    transitionDurationSpin_->setSuffix(QStringLiteral(" ms"));
    transitionDurationSpin_->setToolTip(i18n::tr("Playlist.Opt.TransitionDurationTip"));
    transitionDurationSpin_->setEnabled(false);
    connect(transitionDurationSpin_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int ms) {
        if (!syncingUi_ && controller_) {
            controller_->setTransitionDurationMs(sceneWeak_, ms);
        }
    });
    trLayout->addWidget(transitionDurationSpin_);
    trLayout->addStretch(1);

    mainLayout->addLayout(optsGrid_);

    // Tabela de itens da Playlist
    itemsTable_ = new QTableWidget(0, 5, this);
    itemsTable_->setHorizontalHeaderLabels({
        i18n::tr("Playlist.Col.Active"),
        QStringLiteral("#"),
        i18n::tr("Playlist.Col.File"),
        i18n::tr("Playlist.Col.Type"),
        i18n::tr("Playlist.Col.Duration")
    });
    itemsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    itemsTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    itemsTable_->setAlternatingRowColors(true);
    itemsTable_->verticalHeader()->setVisible(false);
    itemsTable_->verticalHeader()->setDefaultSectionSize(28);
    itemsTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
    itemsTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Fixed);
    itemsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    itemsTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    itemsTable_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Fixed);
    itemsTable_->setColumnWidth(0, 48);
    itemsTable_->setColumnWidth(1, 46);
    itemsTable_->setColumnWidth(3, 72);
    itemsTable_->setColumnWidth(4, 112);

    connect(itemsTable_, &QTableWidget::cellChanged, this, &PlaylistEditorDialog::onTableCellChanged);
    connect(itemsTable_, &QTableWidget::cellClicked, this, &PlaylistEditorDialog::onTableCellClicked);
    connect(itemsTable_, &QTableWidget::cellDoubleClicked, this, &PlaylistEditorDialog::onTableCellDoubleClicked);
    connect(itemsTable_, &QTableWidget::itemSelectionChanged, this, &PlaylistEditorDialog::updateButtonStates);

    mainLayout->addWidget(itemsTable_, 1);

    // Barra de ferramentas da lista
    auto *listToolsLayout = new QHBoxLayout();
    listToolsLayout->setSpacing(4);

    addFilesBtn_ = new QPushButton(i18n::tr("Playlist.Btn.AddFiles"), this);
    addFilesBtn_->setObjectName(QStringLiteral("PrimaryBtn"));
    addFilesBtn_->setMinimumWidth(0);
    addFilesBtn_->setMinimumHeight(24);
    addFilesBtn_->setToolTip(i18n::tr("Playlist.Btn.AddFilesTip"));
    addFilesBtn_->setCursor(Qt::PointingHandCursor);
    connect(addFilesBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onAddFilesClicked);
    listToolsLayout->addWidget(addFilesBtn_);

    moveUpBtn_ = new QPushButton(i18n::tr("Playlist.Btn.MoveUp"), this);
    moveUpBtn_->setMinimumWidth(0);
    moveUpBtn_->setMinimumHeight(24);
    moveUpBtn_->setToolTip(i18n::tr("Playlist.Btn.MoveUpTip"));
    connect(moveUpBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onMoveUpClicked);
    listToolsLayout->addWidget(moveUpBtn_);

    moveDownBtn_ = new QPushButton(i18n::tr("Playlist.Btn.MoveDown"), this);
    moveDownBtn_->setMinimumWidth(0);
    moveDownBtn_->setMinimumHeight(24);
    moveDownBtn_->setToolTip(i18n::tr("Playlist.Btn.MoveDownTip"));
    connect(moveDownBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onMoveDownClicked);
    listToolsLayout->addWidget(moveDownBtn_);

    enableAllBtn_ = new QPushButton(i18n::tr("Playlist.Btn.EnableAll"), this);
    enableAllBtn_->setMinimumWidth(0);
    enableAllBtn_->setMinimumHeight(24);
    enableAllBtn_->setToolTip(i18n::tr("Playlist.Btn.EnableAllTip"));
    connect(enableAllBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onEnableAllClicked);
    listToolsLayout->addWidget(enableAllBtn_);

    disableAllBtn_ = new QPushButton(i18n::tr("Playlist.Btn.DisableAll"), this);
    disableAllBtn_->setMinimumWidth(0);
    disableAllBtn_->setMinimumHeight(24);
    disableAllBtn_->setToolTip(i18n::tr("Playlist.Btn.DisableAllTip"));
    connect(disableAllBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onDisableAllClicked);
    listToolsLayout->addWidget(disableAllBtn_);

    listToolsLayout->addStretch(1);

    removeBtn_ = new QPushButton(i18n::tr("Playlist.Btn.RemoveItem"), this);
    removeBtn_->setObjectName(QStringLiteral("DangerBtn"));
    removeBtn_->setMinimumWidth(0);
    removeBtn_->setMinimumHeight(24);
    removeBtn_->setToolTip(i18n::tr("Playlist.Btn.RemoveItemTip"));
    connect(removeBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onRemoveSelectedClicked);
    listToolsLayout->addWidget(removeBtn_);

    clearBtn_ = new QPushButton(i18n::tr("Playlist.Btn.Clear"), this);
    clearBtn_->setObjectName(QStringLiteral("DangerBtn"));
    clearBtn_->setMinimumWidth(0);
    clearBtn_->setMinimumHeight(24);
    clearBtn_->setToolTip(i18n::tr("Playlist.Btn.ClearTip"));
    connect(clearBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::onClearAllClicked);
    listToolsLayout->addWidget(clearBtn_);

    mainLayout->addLayout(listToolsLayout);

    // Barra inferior de transporte e ocultar
    auto *transportLayout = new QHBoxLayout();
    transportLayout->setSpacing(4);

    prevBtn_ = new QPushButton(i18n::tr("Playlist.Btn.Prev"), this);
    prevBtn_->setMinimumWidth(0);
    prevBtn_->setMinimumHeight(24);
    prevBtn_->setToolTip(i18n::tr("Playlist.Btn.PrevTip"));
    connect(prevBtn_, &QPushButton::clicked, this, [this]() {
        if (controller_) {
            controller_->previousItem(sceneWeak_);
        }
    });
    transportLayout->addWidget(prevBtn_);

    playPauseBtn_ = new QPushButton(i18n::tr("Playlist.Btn.Play"), this);
    playPauseBtn_->setObjectName(QStringLiteral("PrimaryBtn"));
    playPauseBtn_->setMinimumWidth(0);
    playPauseBtn_->setMinimumHeight(24);
    playPauseBtn_->setToolTip(i18n::tr("Playlist.Btn.PlayPauseTip"));
    connect(playPauseBtn_, &QPushButton::clicked, this, [this]() {
        if (!controller_) {
            return;
        }
        if (controller_->isPlaylistLockedByLicense(sceneWeak_)) {
            LicenseDialog::showForFeature(
                this, obs_inputswitcher::i18n::tr("License.ProLock.Playlist"));
            return;
        }
        controller_->togglePlayPause(sceneWeak_);
    });
    transportLayout->addWidget(playPauseBtn_);

    stopBtn_ = new QPushButton(i18n::tr("Playlist.Btn.Stop"), this);
    stopBtn_->setMinimumWidth(0);
    stopBtn_->setMinimumHeight(24);
    stopBtn_->setToolTip(i18n::tr("Playlist.Btn.StopTip"));
    connect(stopBtn_, &QPushButton::clicked, this, [this]() {
        if (controller_) {
            controller_->stop(sceneWeak_);
        }
    });
    transportLayout->addWidget(stopBtn_);

    nextBtn_ = new QPushButton(i18n::tr("Playlist.Btn.Next"), this);
    nextBtn_->setMinimumWidth(0);
    nextBtn_->setMinimumHeight(24);
    nextBtn_->setToolTip(i18n::tr("Playlist.Btn.NextTip"));
    connect(nextBtn_, &QPushButton::clicked, this, [this]() {
        if (controller_) {
            controller_->nextItem(sceneWeak_);
        }
    });
    transportLayout->addWidget(nextBtn_);

    transportLayout->addStretch(1);

    hintLabel_ = new QLabel(i18n::tr("Playlist.DoubleClickHint"), this);
    hintLabel_->setObjectName(QStringLiteral("PlaylistHintLabel"));
    transportLayout->addWidget(hintLabel_);

    hideBtn_ = new QPushButton(i18n::tr("Playlist.Btn.HidePanel"), this);
    hideBtn_->setMinimumWidth(0);
    hideBtn_->setMinimumHeight(24);
    hideBtn_->setToolTip(i18n::tr("Playlist.Btn.HidePanelTip"));
    connect(hideBtn_, &QPushButton::clicked, this, &PlaylistEditorDialog::hideEditorPanel);
    transportLayout->addWidget(hideBtn_);

    mainLayout->addLayout(transportLayout);
    updateResponsiveLayout();
}

void PlaylistEditorDialog::syncFromController()
{
    if (!controller_) {
        return;
    }

    const PlaylistSnapshot snap = controller_->snapshot(sceneWeak_);
    syncingUi_ = true;

    if (!snap.isPlaylist) {
        {
            QSignalBlocker b1(autoplayCheck_);
            QSignalBlocker b2(autoAdvanceCheck_);
            QSignalBlocker b3(loopCheck_);
            QSignalBlocker b4(stopOnLeaveCheck_);
            QSignalBlocker b5(restartOnLeaveCheck_);
            QSignalBlocker b6(transitionModeCombo_);
            QSignalBlocker b7(transitionDurationSpin_);
            autoplayCheck_->setChecked(false);
            autoAdvanceCheck_->setChecked(false);
            loopCheck_->setChecked(false);
            stopOnLeaveCheck_->setChecked(false);
            restartOnLeaveCheck_->setChecked(false);
            transitionModeCombo_->setCurrentIndex(0);
            transitionDurationSpin_->setValue(500);
            transitionDurationSpin_->setEnabled(false);
            transitionWidget_->setEnabled(false);
        }
        {
            const QSignalBlocker tableBlocker(itemsTable_);
            for (int r = 0; r < itemsTable_->rowCount(); ++r) {
                itemsTable_->removeCellWidget(r, 4);
            }
            itemsTable_->clearContents();
            itemsTable_->setRowCount(0);
        }
        setStatusText(i18n::tr("Playlist.NoPlaylistHint"));
        isPlayingUi_ = false;
        const bool iconTransport = (width() > 0 && width() < 440);
        playPauseBtn_->setText(iconTransport ? QStringLiteral("▶") : i18n::tr("Playlist.Btn.Play"));
        syncingUi_ = false;
        cachedDurationMs_ = 0;
        progressSlider_->setEnabled(false);
        {
            QSignalBlocker blocker(progressSlider_);
            progressSlider_->setValue(0);
        }
        timeLabel_->setText(QStringLiteral("--:--"));
        updateButtonStates();
        return;
    }

    {
        QSignalBlocker b1(autoplayCheck_);
        QSignalBlocker b2(autoAdvanceCheck_);
        QSignalBlocker b3(loopCheck_);
        QSignalBlocker b4(stopOnLeaveCheck_);
        QSignalBlocker b5(restartOnLeaveCheck_);
        QSignalBlocker b6(transitionModeCombo_);
        QSignalBlocker b7(transitionDurationSpin_);
        autoplayCheck_->setChecked(snap.autoplayOnProgram);
        autoAdvanceCheck_->setChecked(snap.autoAdvance);
        loopCheck_->setChecked(snap.loopPlaylist);
        stopOnLeaveCheck_->setChecked(snap.stopOnLeaveProgram);
        restartOnLeaveCheck_->setChecked(snap.restartOnLeaveProgram);
        const int modeIdx = transitionModeCombo_->findData(static_cast<int>(snap.transitionMode));
        transitionModeCombo_->setCurrentIndex(modeIdx >= 0 ? modeIdx : 0);
        transitionDurationSpin_->setValue(std::clamp(snap.transitionDurationMs, 100, 5000));
        transitionDurationSpin_->setEnabled(snap.transitionMode == PlaylistTransitionMode::Fade);
        transitionWidget_->setEnabled(true);
    }

    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const int prevSelectedRow = itemsTable_->currentRow();
    const QSignalBlocker tableBlocker(itemsTable_);
    for (int r = 0; r < itemsTable_->rowCount(); ++r) {
        itemsTable_->removeCellWidget(r, 4);
    }
    itemsTable_->clearContents();
    itemsTable_->setRowCount(static_cast<int>(snap.items.size()));

    for (size_t i = 0; i < snap.items.size(); ++i) {
        const PlaylistItem &item = snap.items[i];
        const int row = static_cast<int>(i);
        const bool isCurrent = (row == snap.currentIndex);
        const bool missing = !QFileInfo::exists(item.filePath);

        auto *enableItem = new QTableWidgetItem();
        enableItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        enableItem->setCheckState(item.enabled ? Qt::Checked : Qt::Unchecked);
        enableItem->setTextAlignment(Qt::AlignCenter);
        itemsTable_->setItem(row, 0, enableItem);

        const QString idxText = isCurrent
            ? QStringLiteral("> %1").arg(row + 1, 2, 10, QChar('0'))
            : QStringLiteral("%1").arg(row + 1, 2, 10, QChar('0'));
        auto *idxItem = new QTableWidgetItem(idxText);
        idxItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        idxItem->setTextAlignment(Qt::AlignCenter);
        if (isCurrent) {
            idxItem->setForeground(t.logInfoColor);
            QFont f = idxItem->font();
            f.setBold(true);
            idxItem->setFont(f);
        }
        itemsTable_->setItem(row, 1, idxItem);

        const QString fileLabel = missing
            ? i18n::trFmt("Playlist.MissingItem", item.displayName)
            : item.displayName;
        auto *nameItem = new QTableWidgetItem(fileLabel);
        nameItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        nameItem->setToolTip(missing
            ? i18n::trFmt("Playlist.FileNotFoundTip", item.filePath)
            : item.filePath);
        if (missing) {
            nameItem->setForeground(t.logDangerColor);
        } else if (!item.enabled) {
            nameItem->setForeground(t.logMutedColor);
            QFont f = nameItem->font();
            f.setItalic(true);
            nameItem->setFont(f);
        } else if (isCurrent) {
            nameItem->setForeground(t.tableCurrentTextColor);
            QFont f = nameItem->font();
            f.setBold(true);
            nameItem->setFont(f);
        }
        itemsTable_->setItem(row, 2, nameItem);

        auto *typeItem = new QTableWidgetItem(mediaTypeLabel(item.mediaType));
        typeItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
        typeItem->setTextAlignment(Qt::AlignCenter);
        if (!item.enabled) {
            typeItem->setForeground(t.logMutedColor);
        }
        itemsTable_->setItem(row, 3, typeItem);

        if (item.mediaType == PlaylistMediaType::Image) {
            delete itemsTable_->takeItem(row, 4);
            auto *durSpin = new QSpinBox(itemsTable_);
            durSpin->setRange(1, 3600);
            durSpin->setSuffix(i18n::tr("Common.SecondsSuffix"));
            durSpin->setValue(std::clamp(item.imageDurationSec, 1, 3600));
            connect(durSpin, qOverload<int>(&QSpinBox::valueChanged), this, [this, row](int secs) {
                if (!syncingUi_ && controller_) {
                    controller_->setItemImageDuration(sceneWeak_, row, secs);
                }
            });
            itemsTable_->setCellWidget(row, 4, durSpin);
        } else {
            itemsTable_->removeCellWidget(row, 4);
            const QString durText = (missing || item.mediaDurationMs <= 0)
                ? QStringLiteral("--:--:--")
                : formatDurationHhMmSs(item.mediaDurationMs);
            auto *durItem = new QTableWidgetItem(durText);
            durItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            durItem->setTextAlignment(Qt::AlignCenter);
            durItem->setToolTip(i18n::tr("Playlist.DurationAutoTip"));
            durItem->setForeground((!item.enabled || missing || item.mediaDurationMs <= 0)
                ? t.logMutedColor
                : (isCurrent ? t.tableCurrentTextColor : t.textSecondary));
            if (isCurrent && item.enabled && !missing) {
                QFont f = durItem->font();
                f.setBold(true);
                durItem->setFont(f);
            }
            itemsTable_->setItem(row, 4, durItem);
        }
    }

    if (prevSelectedRow >= 0 && prevSelectedRow < itemsTable_->rowCount()) {
        itemsTable_->selectRow(prevSelectedRow);
    }

    if (snap.items.empty()) {
        setStatusText(i18n::tr("Playlist.EmptyListHint"));
    } else if (snap.currentIndex >= 0 && snap.currentIndex < static_cast<int>(snap.items.size())) {
        const QString stateTxt = (snap.playing && !snap.paused)
            ? i18n::tr("Playlist.StatusPlaying")
            : (snap.paused ? i18n::tr("Playlist.StatusPaused") : i18n::tr("Playlist.StatusReady"));
        setStatusText(QStringLiteral("%1 • [%2/%3] %4")
                          .arg(stateTxt,
                               QString::number(snap.currentIndex + 1),
                               QString::number(snap.items.size()),
                               snap.items[static_cast<size_t>(snap.currentIndex)].displayName));
    } else {
        setStatusText(i18n::trPluralFmt(
            snap.items.size(),
            "Playlist.StatusNoneSelected.One",
            "Playlist.StatusNoneSelected.Many",
            snap.items.size()));
    }

    const bool activePlaying = snap.playing && !snap.paused;
    isPlayingUi_ = activePlaying;
    const bool iconTransport = (width() > 0 && width() < 440);
    playPauseBtn_->setText(iconTransport
        ? (activePlaying ? QStringLiteral("❚❚") : QStringLiteral("▶"))
        : (activePlaying ? i18n::tr("Playlist.Btn.Pause") : i18n::tr("Playlist.Btn.Play")));

    syncingUi_ = false;

    onProgressUpdated(snap.sceneName, snap.currentMs, snap.durationMs, activePlaying);
    updateButtonStates();
}

void PlaylistEditorDialog::onProgressUpdated(const QString &sceneName,
                                             qint64 currentMs,
                                             qint64 durationMs,
                                             bool playing)
{
    if (sceneName != currentSceneName()) {
        return;
    }

    cachedDurationMs_ = std::max<qint64>(0, durationMs);
    const bool hasDur = cachedDurationMs_ > 0;
    progressSlider_->setEnabled(hasDur);
    isPlayingUi_ = playing;
    const bool iconTransport = (width() > 0 && width() < 440);
    playPauseBtn_->setText(iconTransport
        ? (playing ? QStringLiteral("❚❚") : QStringLiteral("▶"))
        : (playing ? i18n::tr("Playlist.Btn.Pause") : i18n::tr("Playlist.Btn.Play")));

    if (isSeeking_) {
        return;
    }

    if (!hasDur) {
        QSignalBlocker blocker(progressSlider_);
        progressSlider_->setValue(0);
        timeLabel_->setText(QStringLiteral("--:--"));
        return;
    }

    const int sliderVal = static_cast<int>(std::clamp<qint64>((currentMs * 1000) / cachedDurationMs_, 0, 1000));
    {
        QSignalBlocker blocker(progressSlider_);
        progressSlider_->setValue(sliderVal);
    }
    timeLabel_->setText(formatCountdown(currentMs, cachedDurationMs_));
}

void PlaylistEditorDialog::updateButtonStates()
{
    const PlaylistSnapshot snap = controller_ ? controller_->snapshot(sceneWeak_) : PlaylistSnapshot{};
    const bool hasPlaylist = snap.isPlaylist;

    autoplayCheck_->setEnabled(hasPlaylist);
    autoAdvanceCheck_->setEnabled(hasPlaylist);
    loopCheck_->setEnabled(hasPlaylist);
    stopOnLeaveCheck_->setEnabled(hasPlaylist);
    restartOnLeaveCheck_->setEnabled(hasPlaylist);
    addFilesBtn_->setEnabled(hasPlaylist);

    const int rowCount = itemsTable_->rowCount();
    const int row = itemsTable_->currentRow();
    const bool hasRow = hasPlaylist && (row >= 0 && row < rowCount);

    moveUpBtn_->setEnabled(hasRow && row > 0);
    moveDownBtn_->setEnabled(hasRow && row + 1 < rowCount);
    removeBtn_->setEnabled(hasRow);
    clearBtn_->setEnabled(hasPlaylist && rowCount > 0);
    enableAllBtn_->setEnabled(hasPlaylist && rowCount > 0);
    disableAllBtn_->setEnabled(hasPlaylist && rowCount > 0);

    bool hasEnabled = false;
    if (hasPlaylist) {
        for (int r = 0; r < rowCount; ++r) {
            if (QTableWidgetItem *chk = itemsTable_->item(r, 0)) {
                if (chk->checkState() == Qt::Checked) {
                    hasEnabled = true;
                    break;
                }
            }
        }
    }
    prevBtn_->setEnabled(hasEnabled);
    playPauseBtn_->setEnabled(hasEnabled);
    nextBtn_->setEnabled(hasEnabled);
    stopBtn_->setEnabled(hasPlaylist && (snap.playing || snap.paused));
}

void PlaylistEditorDialog::onAddFilesClicked()
{
    if (!controller_ || !sceneWeak_) {
        return;
    }

    const QString filter = i18n::tr("Playlist.FileDialogFilter");

    const QStringList files = QFileDialog::getOpenFileNames(
        this,
        i18n::tr("Playlist.FileDialogTitle"),
        QString(),
        filter);

    if (!files.isEmpty()) {
        controller_->addFiles(sceneWeak_, files);
    }
}

void PlaylistEditorDialog::onMoveUpClicked()
{
    if (!controller_) {
        return;
    }
    const int row = itemsTable_->currentRow();
    if (row > 0) {
        itemsTable_->selectRow(row - 1);
        controller_->moveItem(sceneWeak_, row, row - 1);
    }
}

void PlaylistEditorDialog::onMoveDownClicked()
{
    if (!controller_) {
        return;
    }
    const int row = itemsTable_->currentRow();
    if (row >= 0 && row + 1 < itemsTable_->rowCount()) {
        itemsTable_->selectRow(row + 1);
        controller_->moveItem(sceneWeak_, row, row + 1);
    }
}

void PlaylistEditorDialog::onEnableAllClicked()
{
    if (!controller_) {
        return;
    }
    for (int r = 0; r < itemsTable_->rowCount(); ++r) {
        controller_->setItemEnabled(sceneWeak_, r, true);
    }
}

void PlaylistEditorDialog::onDisableAllClicked()
{
    if (!controller_) {
        return;
    }
    for (int r = 0; r < itemsTable_->rowCount(); ++r) {
        controller_->setItemEnabled(sceneWeak_, r, false);
    }
}

void PlaylistEditorDialog::onRemoveSelectedClicked()
{
    if (!controller_) {
        return;
    }
    const int row = itemsTable_->currentRow();
    if (row >= 0) {
        controller_->removeItemAt(sceneWeak_, row);
    }
}

void PlaylistEditorDialog::onClearAllClicked()
{
    if (controller_) {
        controller_->clearItems(sceneWeak_);
    }
}

void PlaylistEditorDialog::onTableCellChanged(int row, int col)
{
    if (syncingUi_ || !controller_ || col != 0) {
        return;
    }
    if (QTableWidgetItem *item = itemsTable_->item(row, 0)) {
        controller_->setItemEnabled(sceneWeak_, row, item->checkState() == Qt::Checked);
    }
}

void PlaylistEditorDialog::onTableCellClicked(int row, int col)
{
    if (syncingUi_ || !controller_ || row < 0 || col == 0) {
        return;
    }
    const PlaylistSnapshot snap = controller_->snapshot(sceneWeak_);
    if (!(snap.playing && !snap.paused) &&
        row < static_cast<int>(snap.items.size()) &&
        snap.items[static_cast<size_t>(row)].enabled &&
        row != snap.currentIndex) {
        controller_->selectItemAt(sceneWeak_, row, false);
    }
}

void PlaylistEditorDialog::onTableCellDoubleClicked(int row, int col)
{
    if (!controller_ || row < 0 || col == 0) {
        return;
    }
    const PlaylistSnapshot snap = controller_->snapshot(sceneWeak_);
    if (snap.playing && !snap.paused) {
        controller_->playItemAt(sceneWeak_, row);
    } else {
        controller_->selectItemAt(sceneWeak_, row, true);
    }
}
