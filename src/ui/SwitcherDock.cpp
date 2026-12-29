#include "ui/SwitcherDock.hpp"
#include "core/AudioBusManager.hpp"
#include "core/DskEngine.hpp"
#include "core/I18n.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/PlaylistController.hpp"
#include "core/TriggerManager.hpp"
#include "core/WorkspaceLayoutManager.hpp"
#include "ui/AddInputDialog.hpp"
#include "ui/FloatingDockController.hpp"
#include "ui/InputCardWidget.hpp"
#include "ui/InputLayersDialog.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/PlaylistEditorDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs-frontend-api.h>

#include <QButtonGroup>
#include <QDockWidget>
#include <QEvent>
#include <QFrame>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QVariant>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <limits>

namespace i18n = obs_inputswitcher::i18n;

SwitcherDock::SwitcherDock(DskEngine *dskEngine,
                           WorkspaceLayoutManager *layoutManager,
                           QWidget *parent)
    : QWidget(parent),
      dskEngine_(dskEngine),
      layoutManager_(layoutManager)
{
    dockController_ = new FloatingDockController(
        this,
        i18n::tr("Switcher.WindowTitle"),
        Qt::BottomDockWidgetArea,
        this,
        QStringLiteral("switcher"));
    connect(dockController_, &FloatingDockController::detachedChanged,
            this, [this](bool) { updateFloatButtonState(); });

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    inputManager_ = new InputManager(this);
    connect(inputManager_, &InputManager::inputsChanged, this, &SwitcherDock::onInputsChanged);
    connect(inputManager_, &InputManager::tallyChanged, this, &SwitcherDock::onTallyChanged);
    connect(inputManager_, &InputManager::categoriesChanged, this, &SwitcherDock::onCategoriesChanged);
    connect(inputManager_, &InputManager::openPlaylistEditorRequested,
            this, &SwitcherDock::onPlaylistEditorRequested);
    if (dskEngine_) {
        connect(dskEngine_, &DskEngine::slotsChanged, this, &SwitcherDock::onDskSlotsChanged);
    }
    if (layoutManager_) {
        connect(layoutManager_, &WorkspaceLayoutManager::switcherModeChanged,
                this, &SwitcherDock::updateSwitcherModeState);
        connect(layoutManager_, &WorkspaceLayoutManager::addInputRequested,
                this, &SwitcherDock::openAddInputDialog);
        updateSwitcherModeState(layoutManager_->isSwitcherMode());
    }

    playlistDialog_ = new PlaylistEditorDialog(inputManager_->playlistController(), OBSWeakSource(), nullptr);

    rebuildCategoryBar();
    inputManager_->refreshInputs();
}

SwitcherDock::~SwitcherDock()
{
    if (layersDialog_) {
        layersDialog_->close();
        delete layersDialog_.data();
    }
    if (playlistDialog_) {
        if (FloatingDockController *plDock = playlistDialog_->dockController()) {
            plDock->prepareForShutdown();
        }
        delete playlistDialog_.data();
    }
    if (dockController_) {
        dockController_->prepareForShutdown();
    }
}

void SwitcherDock::setupUi()
{
    setObjectName(QStringLiteral("SwitcherDock"));

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(2, 2, 2, 2);
    mainLayout->setSpacing(3);

    // Barra superior com filtros dinâmicos de categoria (com scroll horizontal seguro) e contador
    auto *headerWidget = new QFrame(this);
    headerWidget->setObjectName(QStringLiteral("SwitcherHeaderBar"));
    auto *headerLayout = new QHBoxLayout(headerWidget);
    headerLayout->setContentsMargins(6, 2, 6, 2);
    headerLayout->setSpacing(6);

    studioModeBtn_ = new QPushButton(i18n::tr("Switcher.StudioMode"), headerWidget);
    studioModeBtn_->setObjectName(QStringLiteral("DockHeaderBtn"));
    studioModeBtn_->setCheckable(true);
    studioModeBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    studioModeBtn_->setCursor(Qt::PointingHandCursor);
    studioModeBtn_->setChecked(obs_frontend_preview_program_mode_active());
    connect(studioModeBtn_, &QPushButton::toggled, this, &SwitcherDock::onStudioModeToggled);
    headerLayout->addWidget(studioModeBtn_);

    switcherModeBtn_ = new QPushButton(i18n::tr("Switcher.InputSwitcherMode"), headerWidget);
    switcherModeBtn_->setObjectName(QStringLiteral("SwitcherModeBtn"));
    switcherModeBtn_->setCheckable(true);
    switcherModeBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    switcherModeBtn_->setCursor(Qt::PointingHandCursor);
    switcherModeBtn_->setToolTip(i18n::tr("Switcher.InputSwitcherModeTip"));
    connect(switcherModeBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (layoutManager_) {
            layoutManager_->setSwitcherMode(checked);
        }
    });
    headerLayout->addWidget(switcherModeBtn_);

    categoryScroll_ = new QScrollArea(headerWidget);
    categoryScroll_->setObjectName(QStringLiteral("CategoryScrollArea"));
    categoryScroll_->setWidgetResizable(true);
    categoryScroll_->setFrameShape(QFrame::NoFrame);
    categoryScroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    categoryScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    categoryScroll_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    categoryScroll_->setFixedHeight(32);

    categoryContainer_ = new QWidget(categoryScroll_);
    auto *catOuterLayout = new QHBoxLayout(categoryContainer_);
    catOuterLayout->setContentsMargins(0, 2, 0, 2);
    catOuterLayout->setSpacing(4);
    catOuterLayout->setAlignment(Qt::AlignVCenter);

    categoryBarLayout_ = new QHBoxLayout();
    categoryBarLayout_->setContentsMargins(0, 0, 0, 0);
    categoryBarLayout_->setSpacing(4);
    categoryBarLayout_->setAlignment(Qt::AlignVCenter);
    catOuterLayout->addLayout(categoryBarLayout_);

    categoryGroup_ = new QButtonGroup(this);
    categoryGroup_->setExclusive(true);

    addCategoryBtn_ = new QPushButton(i18n::tr("Switcher.NewCategoryBtn"), categoryContainer_);
    addCategoryBtn_->setObjectName(QStringLiteral("AddCategoryBtn"));
    addCategoryBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    addCategoryBtn_->setCursor(Qt::PointingHandCursor);
    addCategoryBtn_->setToolTip(i18n::tr("Switcher.NewCategoryBtnTip"));
    connect(addCategoryBtn_, &QPushButton::clicked, this, &SwitcherDock::onAddCategoryClicked);
    catOuterLayout->addWidget(addCategoryBtn_);
    catOuterLayout->addStretch(1);

    categoryScroll_->setWidget(categoryContainer_);
    headerLayout->addWidget(categoryScroll_, 1);

    {
        QSettings settings(QStringLiteral("InputSwitcher"), QStringLiteral("InputSwitcher"));
        cardZoomPct_ = std::clamp(
            settings.value(QStringLiteral("switcher/cardZoomPct"), 100).toInt(),
            InputCardWidget::kMinZoomPct,
            InputCardWidget::kMaxZoomPct);
    }

    auto makeZoomBtn = [headerWidget](const QString &label, const QString &tip) {
        auto *btn = new QPushButton(label, headerWidget);
        btn->setObjectName(QStringLiteral("ZoomPresetBtn"));
        btn->setCheckable(true);
        btn->setFixedSize(20, 22);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(tip);
        return btn;
    };

    zoomSmallBtn_ = makeZoomBtn(i18n::tr("Switcher.ZoomSmall"), i18n::tr("Switcher.ZoomSmallTip"));
    connect(zoomSmallBtn_, &QPushButton::clicked, this, [this]() { setCardZoomPercent(80); });
    headerLayout->addWidget(zoomSmallBtn_);

    zoomMedBtn_ = makeZoomBtn(i18n::tr("Switcher.ZoomMedium"), i18n::tr("Switcher.ZoomMediumTip"));
    connect(zoomMedBtn_, &QPushButton::clicked, this, [this]() { setCardZoomPercent(100); });
    headerLayout->addWidget(zoomMedBtn_);

    zoomLargeBtn_ = makeZoomBtn(i18n::tr("Switcher.ZoomLarge"), i18n::tr("Switcher.ZoomLargeTip"));
    connect(zoomLargeBtn_, &QPushButton::clicked, this, [this]() { setCardZoomPercent(130); });
    headerLayout->addWidget(zoomLargeBtn_);

    zoomSlider_ = new QSlider(Qt::Horizontal, headerWidget);
    zoomSlider_->setObjectName(QStringLiteral("CardZoomSlider"));
    zoomSlider_->setRange(InputCardWidget::kMinZoomPct, InputCardWidget::kMaxZoomPct);
    zoomSlider_->setValue(cardZoomPct_);
    zoomSlider_->setFixedWidth(68);
    zoomSlider_->setFixedHeight(18);
    zoomSlider_->setCursor(Qt::PointingHandCursor);
    zoomSlider_->setToolTip(i18n::tr("Switcher.CardZoomTip"));
    connect(zoomSlider_, &QSlider::valueChanged, this, [this](int val) {
        setCardZoomPercent(val);
    });
    headerLayout->addWidget(zoomSlider_);

    zoomPctLabel_ = new QLabel(QStringLiteral("%1%").arg(cardZoomPct_), headerWidget);
    zoomPctLabel_->setObjectName(QStringLiteral("ZoomPctLabel"));
    zoomPctLabel_->setFixedWidth(34);
    zoomPctLabel_->setAlignment(Qt::AlignCenter);
    zoomPctLabel_->setToolTip(i18n::tr("Switcher.CardZoomTip"));
    headerLayout->addWidget(zoomPctLabel_);

    countLabel_ = new QLabel(i18n::trPluralFmt(0, "Switcher.InputCount.One", "Switcher.InputCount.Many", 0), headerWidget);
    countLabel_->setObjectName(QStringLiteral("CountLabel"));
    headerLayout->addWidget(countLabel_);

    moveDockBtn_ = new QPushButton(i18n::tr("Common.Move"), headerWidget);
    moveDockBtn_->setObjectName(QStringLiteral("DockHeaderBtn"));
    moveDockBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    moveDockBtn_->setCursor(Qt::PointingHandCursor);
    moveDockBtn_->setToolTip(i18n::tr("Dock.MoveTip"));
    connect(moveDockBtn_, &QPushButton::clicked, this, [this]() {
        if (!dockController_) {
            return;
        }
        QMenu menu(this);
        dockController_->populatePlacementMenu(&menu);
        menu.exec(moveDockBtn_->mapToGlobal(QPoint(0, moveDockBtn_->height())));
    });
    headerLayout->addWidget(moveDockBtn_);

    floatToggleBtn_ = new QPushButton(i18n::tr("Common.Undock"), headerWidget);
    floatToggleBtn_->setObjectName(QStringLiteral("DockHeaderBtn"));
    floatToggleBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    floatToggleBtn_->setCursor(Qt::PointingHandCursor);
    floatToggleBtn_->setToolTip(i18n::tr("Switcher.UndockTip"));
    connect(floatToggleBtn_, &QPushButton::clicked, this, [this]() {
        if (dockController_) {
            dockController_->setDetached(!dockController_->isDetached());
        }
    });
    headerLayout->addWidget(floatToggleBtn_);

    mainLayout->addWidget(headerWidget);

    // Área de rolagem com layout fluido de Input Cards (suporta largura expandida e colapsada)
    scrollArea_ = new QScrollArea(this);
    scrollArea_->setObjectName(QStringLiteral("SwitcherScrollArea"));
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setFrameShape(QFrame::NoFrame);
    scrollArea_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    scrollArea_->viewport()->installEventFilter(this);
    connect(scrollArea_->verticalScrollBar(), &QScrollBar::valueChanged,
            this, [this](int) { updateVisibleCardPreviews(); });
    connect(scrollArea_->horizontalScrollBar(), &QScrollBar::valueChanged,
            this, [this](int) { updateVisibleCardPreviews(); });

    gridContainer_ = new QWidget(scrollArea_);
    gridContainer_->setObjectName(QStringLiteral("SwitcherGridContainer"));

    emptyLabel_ = new QLabel(i18n::tr("Switcher.EmptyCollection"), gridContainer_);
    emptyLabel_->setObjectName(QStringLiteral("SwitcherEmptyLabel"));
    emptyLabel_->setAlignment(Qt::AlignCenter);

    dropIndicator_ = new QFrame(gridContainer_);
    dropIndicator_->setObjectName(QStringLiteral("DropIndicator"));
    dropIndicator_->setFixedSize(3, InputCardWidget::scaledCardHeight(static_cast<double>(cardZoomPct_) / 100.0));
    dropIndicator_->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    dropIndicator_->hide();

    scrollArea_->setWidget(gridContainer_);
    mainLayout->addWidget(scrollArea_, 1);

    setCardZoomPercent(cardZoomPct_, false);
}

PlaylistEditorDialog *SwitcherDock::playlistEditorWidget() const
{
    return playlistDialog_.data();
}

void SwitcherDock::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();

    QString qss;
    qss.reserve(2000);
    qss += QStringLiteral(
        "QWidget#SwitcherDock { background-color: %1; color: %2; }"
        "QFrame#SwitcherHeaderBar { background-color: %6; border: 1px solid %7; border-radius: 6px; }"
        "QScrollArea#SwitcherScrollArea, QScrollArea#CategoryScrollArea { background: transparent; border: none; }"
        "QWidget#SwitcherGridContainer { background-color: %1; }"
        "QScrollArea#CategoryScrollArea > QWidget > QWidget { background: transparent; }"
        "QScrollArea#CategoryScrollArea QScrollBar:horizontal { height: 4px; background: transparent; }"
        "QScrollArea#CategoryScrollArea QScrollBar::handle:horizontal { background: %3; border-radius: 2px; min-width: 16px; }"
        "QScrollArea#CategoryScrollArea QScrollBar::add-line:horizontal, QScrollArea#CategoryScrollArea QScrollBar::sub-line:horizontal { width: 0px; }"
        "QLabel#CountLabel, QLabel#ZoomPctLabel { color: %4; font-size: 11px; background: transparent; }"
        "QLabel#SwitcherEmptyLabel { color: %4; font-size: 12px; padding: 24px; background: transparent; }"
        "QFrame#DropIndicator { background-color: %5; border-radius: 2px; }"
    ).arg(t.bgWindow, t.textPrimary, t.borderDefault, t.textMuted, t.accent, t.bgSurface, t.borderSubtle);

    qss += QStringLiteral(
        "QPushButton#ZoomPresetBtn {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 4px; font-size: 10px; font-weight: 700; padding: 0px;"
        "}"
        "QPushButton#ZoomPresetBtn:hover { background-color: %4; color: %5; }"
        "QPushButton#ZoomPresetBtn:checked { background-color: %6; border-color: %7; color: %8; }"
        "QSlider#CardZoomSlider::groove:horizontal { height: 4px; background: %9; border-radius: 2px; }"
        "QSlider#CardZoomSlider::sub-page:horizontal { background: %6; border-radius: 2px; }"
        "QSlider#CardZoomSlider::handle:horizontal { background: %10; border: 1px solid %11; width: 10px; height: 10px; margin: -3px 0; border-radius: 5px; }"
    ).arg(t.bgButton, t.textSecondary, t.borderDefault, t.bgButtonHover, t.textPrimary,
          t.accent, t.accentBorder, t.accentText, t.sliderGroove)
     .arg(t.sliderHandle, t.sliderHandleBorder);

    qss += QStringLiteral(
        "QPushButton#SwitcherModeBtn {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 4px; padding: 2px 10px; font-size: 11px; font-weight: 700;"
        "}"
        "QPushButton#SwitcherModeBtn:hover { background-color: %4; color: %5; }"
        "QPushButton#AddCategoryBtn {"
        "  background-color: %6; color: %7; border: 1px dashed %3;"
        "  border-radius: 10px; padding: 0px 9px; font-weight: 700; font-size: 11px;"
        "}"
        "QPushButton#AddCategoryBtn:hover { background-color: %8; color: %9; }"
    ).arg(t.accentSubtleBg, t.accentSubtleFg, t.accentBorder, t.accent, t.accentText,
          t.bgSurface, t.textAccent, t.bgButtonHover, t.textPrimary);

    qss += QStringLiteral(
        "QPushButton#DockHeaderBtn {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 4px; font-size: 10px; font-weight: 600; padding: 1px 7px;"
        "}"
        "QPushButton#DockHeaderBtn:hover:enabled { background-color: %4; color: %5; }"
        "QPushButton#DockHeaderBtn:checked { background-color: %6; border-color: %7; color: %8; }"
        "QPushButton#DockHeaderBtn:focus { border-color: %9; }"
    ).arg(t.bgButton, t.textSecondary, t.borderDefault, t.bgButtonHover, t.textPrimary,
          t.accent, t.accentBorder, t.accentText, t.borderFocus);

    qss += QStringLiteral(
        "QPushButton#CategoryPillBtn {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 10px; padding: 0px 10px; font-size: 11px; font-weight: 600;"
        "}"
        "QPushButton#CategoryPillBtn:hover { background-color: %4; color: %5; }"
        "QPushButton#CategoryPillBtn:checked { background-color: %6; border-color: %7; color: %8; font-weight: 700; }"
        "QPushButton#CategoryPillBtn:focus { border-color: %9; }"
    ).arg(t.bgSurface, t.textSecondary, t.borderDefault, t.bgButtonHover, t.textPrimary,
          t.accent, t.accentBorder, t.accentText, t.borderFocus);

    setStyleSheet(qss);
}

void SwitcherDock::rebuildCategoryBar()
{
    if (!categoryBarLayout_ || !categoryGroup_ || !inputManager_) {
        return;
    }

    for (QPushButton *btn : categoryButtons_) {
        categoryGroup_->removeButton(btn);
        categoryBarLayout_->removeWidget(btn);
        btn->hide();
        btn->deleteLater();
    }
    categoryButtons_.clear();

    auto addPill = [this](const QString &catId, const QString &label, bool builtin) {
        auto *pillBtn = new QPushButton(label, categoryContainer_);
        pillBtn->setObjectName(QStringLiteral("CategoryPillBtn"));
        pillBtn->setFixedHeight(ThemeStyle::kBtnHeightCompact);
        pillBtn->setCheckable(true);
        pillBtn->setCursor(Qt::PointingHandCursor);
        pillBtn->setChecked(activeCategoryId_ == catId);
        connect(pillBtn, &QPushButton::clicked, this, [this, catId]() {
            if (activeCategoryId_ != catId) {
                activeCategoryId_ = catId;
                relayoutGrid(true);
            }
        });

        if (!builtin) {
            pillBtn->setContextMenuPolicy(Qt::CustomContextMenu);
            pillBtn->setToolTip(i18n::tr("Switcher.CategoryContextTip"));
            connect(pillBtn, &QPushButton::customContextMenuRequested,
                    this, [this, pillBtn, catId, label](const QPoint &pos) {
                        QMenu menu;
                        menu.addAction(i18n::tr("Switcher.RenameCategory"), this, [this, catId, label]() {
                            bool ok = false;
                            const QString next = QInputDialog::getText(
                                this, i18n::tr("Switcher.RenameCategoryTitle"),
                                i18n::trFmt("Switcher.RenamePrompt", label),
                                QLineEdit::Normal, label, &ok);
                            if (ok && !next.trimmed().isEmpty()) {
                                inputManager_->renameCustomCategory(catId, next);
                            }
                        });
                        menu.addAction(i18n::tr("Switcher.RemoveCategory"), this, [this, catId, label]() {
                            const auto res = QMessageBox::question(
                                this, i18n::tr("Switcher.RemoveCategoryTitle"),
                                i18n::trFmt("Switcher.RemoveCategoryConfirm", label));
                            if (res == QMessageBox::Yes) {
                                if (activeCategoryId_ == catId) {
                                    activeCategoryId_ = QString::fromLatin1(InputManager::kCatAll);
                                }
                                inputManager_->removeCustomCategory(catId);
                            }
                        });
                        menu.exec(pillBtn->mapToGlobal(pos));
                    });
        }

        categoryGroup_->addButton(pillBtn);
        categoryBarLayout_->addWidget(pillBtn);
        categoryButtons_.push_back(pillBtn);
    };

    bool foundActive = (activeCategoryId_ == QLatin1String(InputManager::kCatAll));
    addPill(QString::fromLatin1(InputManager::kCatAll), i18n::tr("Category.All"), true);

    const std::vector<InputCategoryInfo> cats = inputManager_->categories();
    for (const auto &cat : cats) {
        if (cat.id == activeCategoryId_) {
            foundActive = true;
        }
        addPill(cat.id, cat.name, cat.builtin);
    }

    if (!foundActive) {
        activeCategoryId_ = QString::fromLatin1(InputManager::kCatAll);
        if (!categoryButtons_.empty()) {
            categoryButtons_.front()->setChecked(true);
        }
    }
}

void SwitcherDock::onCategoriesChanged()
{
    const auto cats = inputManager_->categories();
    for (InputCardWidget *card : cards_) {
        card->setAvailableCategories(cats);
    }
    rebuildCategoryBar();
    relayoutGrid(true);
}

void SwitcherDock::onAddCategoryClicked()
{
    if (!inputManager_) {
        return;
    }

    bool ok = false;
    const QString name = QInputDialog::getText(
        this,
        i18n::tr("Switcher.NewCategoryTitle"),
        i18n::tr("Switcher.NewCategoryPrompt"),
        QLineEdit::Normal,
        QString(),
        &ok);

    if (!ok || name.trimmed().isEmpty()) {
        return;
    }

    const QString newId = inputManager_->addCustomCategory(name);
    if (!newId.isEmpty()) {
        activeCategoryId_ = newId;
        rebuildCategoryBar();
        relayoutGrid(true);
    }
}

void SwitcherDock::openAddInputDialog()
{
    if (!inputManager_) {
        return;
    }

    AddInputDialog dlg(inputManager_->categories(), this);
    if (dlg.exec() == QDialog::Accepted) {
        const QString typeId = dlg.selectedSourceTypeId();
        if (!typeId.isEmpty()) {
            if (typeId == QLatin1String(InputManager::kPlaylistSourceTypeId) &&
                inputManager_->playlistController() &&
                !inputManager_->playlistController()->canCreateNewPlaylist()) {
                LicenseDialog::showForFeature(
                    this, obs_inputswitcher::i18n::tr("License.ProLock.Playlist"));
                return;
            }
            QString catId = dlg.selectedCategoryId();
            if (catId.isEmpty() && activeCategoryId_ != QLatin1String(InputManager::kCatAll)) {
                // Keep automatic unless user is filtered into a custom category
                for (const auto &c : inputManager_->categories()) {
                    if (!c.builtin && c.id == activeCategoryId_) {
                        catId = c.id;
                        break;
                    }
                }
            }
            inputManager_->createInput(typeId,
                                       dlg.inputName(),
                                       catId,
                                       dlg.openPropertiesOnCreate());
        }
    }
}

void SwitcherDock::onStudioModeToggled(bool checked)
{
    if (obs_frontend_preview_program_mode_active() != checked) {
        obs_frontend_set_preview_program_mode(checked);
    }
}

void SwitcherDock::updateStudioModeState(bool enabled)
{
    if (studioModeBtn_ && studioModeBtn_->isChecked() != enabled) {
        const QSignalBlocker blocker(studioModeBtn_);
        studioModeBtn_->setChecked(enabled);
    }
}

void SwitcherDock::updateSwitcherModeState(bool enabled)
{
    if (studioModeBtn_) {
        // No Modo InputSwitcher o layout já trava em Studio Mode (PVW/PGM lado a lado)
        studioModeBtn_->setVisible(!enabled);
    }
    if (switcherModeBtn_) {
        const QSignalBlocker blocker(switcherModeBtn_);
        switcherModeBtn_->setChecked(enabled);
        // Em Modo InputSwitcher o botão "Modo Clássico" fica apenas na barra inferior
        switcherModeBtn_->setVisible(!enabled);
    }
}

void SwitcherDock::setAudioBusManager(AudioBusManager *audioBusManager)
{
    if (audioBusManager_ == audioBusManager) {
        return;
    }
    if (audioBusManager_) {
        disconnect(audioBusManager_, nullptr, this, nullptr);
    }
    audioBusManager_ = audioBusManager;
    if (audioBusManager_) {
        connect(audioBusManager_, &AudioBusManager::channelsChanged,
                this, &SwitcherDock::syncAfvButtons);
        connect(audioBusManager_, &AudioBusManager::channelStateChanged,
                this, &SwitcherDock::syncAfvButtons);
    }
    syncAfvButtons();
}

void SwitcherDock::setTriggerManager(TriggerManager *triggerManager)
{
    if (triggerManager_ == triggerManager) {
        return;
    }
    if (triggerManager_) {
        disconnect(triggerManager_, nullptr, this, nullptr);
    }
    triggerManager_ = triggerManager;
    if (triggerManager_) {
        connect(triggerManager_, &TriggerManager::triggersChanged,
                this, &SwitcherDock::syncTriggerBadges);
    }
    syncTriggerBadges();
}

void SwitcherDock::onInputsChanged(const std::vector<InputEntry> &entries)
{
    if (dropIndicator_) {
        dropIndicator_->hide();
    }

    const std::vector<InputCategoryInfo> cats = inputManager_->categories();
    PlaylistController *playlistController = inputManager_->playlistController();

    std::vector<InputCardWidget *> previousCards = std::move(cards_);
    std::vector<bool> reused(previousCards.size(), false);
    cards_.clear();
    cards_.reserve(entries.size());

    for (const InputEntry &entry : entries) {
        InputCardWidget *matched = nullptr;
        for (size_t i = 0; i < previousCards.size(); ++i) {
            if (!reused[i] && previousCards[i] &&
                previousCards[i]->weakSource() == entry.weakSource &&
                previousCards[i]->isPlaylistCard() == entry.isPlaylist) {
                reused[i] = true;
                matched = previousCards[i];
                break;
            }
        }

        if (matched) {
            matched->updateEntry(entry, cats);
            matched->setScaleFactor(static_cast<double>(cardZoomPct_) / 100.0);
            cards_.push_back(matched);
            continue;
        }

        auto *card = new InputCardWidget(entry, cats, playlistController, gridContainer_);
        card->setScaleFactor(static_cast<double>(cardZoomPct_) / 100.0);
        connect(card, &InputCardWidget::previewRequested, inputManager_, &InputManager::sendToPreview);
        connect(card, &InputCardWidget::cutRequested, inputManager_, &InputManager::cutToProgram);
        connect(card, &InputCardWidget::propertiesRequested, inputManager_, &InputManager::openInputProperties);
        connect(card, &InputCardWidget::playlistEditorRequested, this, &SwitcherDock::onPlaylistEditorRequested);
        connect(card, &InputCardWidget::filtersRequested, inputManager_, &InputManager::openInputFilters);
        connect(card, &InputCardWidget::copyFiltersRequested, inputManager_, &InputManager::copyInputFilters);
        connect(card, &InputCardWidget::pasteFiltersRequested, inputManager_, &InputManager::pasteInputFilters);
        connect(card, &InputCardWidget::transformRequested, inputManager_, &InputManager::openInputTransform);
        connect(card, &InputCardWidget::layersRequested, this, &SwitcherDock::onLayersInputRequested);
        connect(card, &InputCardWidget::triggersRequested, this, [this](const OBSWeakSource &, const QString &name) {
            if (layoutManager_) {
                layoutManager_->openTriggerManagerDialog(name);
            }
        });
        connect(card, &InputCardWidget::interactionRequested, inputManager_, &InputManager::openInputInteraction);
        connect(card, &InputCardWidget::refreshBrowserRequested, inputManager_, &InputManager::refreshBrowserInput);
        connect(card, &InputCardWidget::screenshotRequested, inputManager_, &InputManager::takeInputScreenshot);
        connect(card, &InputCardWidget::projectorRequested, inputManager_, &InputManager::openInputProjector);
        connect(card, &InputCardWidget::categoryChangeRequested, inputManager_, &InputManager::setInputCategory);
        connect(card, &InputCardWidget::renameRequested, this, &SwitcherDock::onRenameInputRequested);
        connect(card, &InputCardWidget::removeRequested, this, &SwitcherDock::onRemoveInputRequested);
        connect(card, &InputCardWidget::afvToggleRequested, this, &SwitcherDock::onCardAfvToggled);
        connect(card, &InputCardWidget::collapseToggleRequested, this, &SwitcherDock::onCardCollapsedToggled);
        connect(card, &InputCardWidget::tagColorChangeRequested, inputManager_, &InputManager::setInputTagColor);
        connect(card, &InputCardWidget::duplicateInputRequested, this, &SwitcherDock::onDuplicateInputRequested);
        connect(card, &InputCardWidget::virtualInputRequested, this, &SwitcherDock::onVirtualInputRequested);

        connect(card, &InputCardWidget::dragStarted, this, [this](InputCardWidget *) {
            if (dropIndicator_) {
                dropIndicator_->hide();
            }
        });
        connect(card, &InputCardWidget::dragMoved, this, [this](InputCardWidget *dragged, const QPoint &globalPos) {
            updateDropTarget(dragged, globalPos, false);
        });
        connect(card, &InputCardWidget::dragFinished, this, [this](InputCardWidget *dragged, const QPoint &globalPos) {
            updateDropTarget(dragged, globalPos, true);
        });

        if (dskEngine_) {
            connect(card, &InputCardWidget::dskAssignRequested, this,
                    [this](int slot, const OBSWeakSource &weak) {
                        if (!dskEngine_) {
                            return;
                        }
                        if (!dskEngine_->isSlotAllowedByLicense(slot)) {
                            LicenseDialog::showForFeature(
                                this, obs_inputswitcher::i18n::tr("License.ProLock.Dsk"));
                            syncDskButtons();
                            return;
                        }
                        dskEngine_->toggleSlotAssignment(slot, weak);
                    });
        }
        cards_.push_back(card);
    }

    for (size_t i = 0; i < previousCards.size(); ++i) {
        if (!reused[i] && previousCards[i]) {
            previousCards[i]->setViewportVisible(false);
            previousCards[i]->hide();
            previousCards[i]->deleteLater();
        }
    }

    syncDskButtons();
    syncAfvButtons();
    syncTriggerBadges();
    if (lastProgramWeak_ || lastPreviewWeak_) {
        onTallyChanged(lastProgramWeak_, lastPreviewWeak_);
    }
    if (playlistDialog_) {
        playlistDialog_->refreshPlaylistSelector();
    }
    relayoutGrid(true);
}

void SwitcherDock::onLayersInputRequested(const OBSWeakSource &weakSource)
{
    const OBSWeakSource targetWeak = weakSource;
    if (!targetWeak) {
        return;
    }

    if (layersDialog_) {
        if (layersDialog_->inputSceneWeak() == targetWeak) {
            layersDialog_->show();
            layersDialog_->raise();
            layersDialog_->activateWindow();
            return;
        }
        layersDialog_->close();
    }

    auto *dlg = new InputLayersDialog(targetWeak, window());
    layersDialog_ = dlg;

    auto scheduleRefresh = [this]() {
        if (inputManager_) {
            QMetaObject::invokeMethod(inputManager_, &InputManager::refreshInputs, Qt::QueuedConnection);
        }
    };
    connect(dlg, &InputLayersDialog::layersModified, this, scheduleRefresh);
    connect(dlg, &QDialog::finished, this, scheduleRefresh);

    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

void SwitcherDock::onPlaylistEditorRequested(const OBSWeakSource &weakSource)
{
    const OBSWeakSource targetWeak = weakSource;
    if (!targetWeak || !inputManager_ || !inputManager_->playlistController()) {
        return;
    }

    if (!playlistDialog_) {
        playlistDialog_ = new PlaylistEditorDialog(inputManager_->playlistController(), targetWeak, nullptr);
    }
    playlistDialog_->openForScene(targetWeak);
}

void SwitcherDock::onRenameInputRequested(const OBSWeakSource &weakSource, const QString &currentName)
{
    if (!inputManager_) {
        return;
    }

    bool ok = false;
    const QString newName = QInputDialog::getText(
        this,
        i18n::tr("Switcher.RenameInputTitle"),
        i18n::trFmt("Switcher.RenamePrompt", currentName),
        QLineEdit::Normal,
        currentName,
        &ok);

    if (!ok) {
        return;
    }

    if (!inputManager_->renameInput(weakSource, newName)) {
        QMessageBox::warning(
            this,
            i18n::tr("Switcher.RenameFailedTitle"),
            i18n::tr("Switcher.RenameFailedMsg"));
    }
}

void SwitcherDock::onRemoveInputRequested(const OBSWeakSource &weakSource, const QString &currentName)
{
    if (!inputManager_) {
        return;
    }

    const QMessageBox::StandardButton answer = QMessageBox::question(
        this,
        i18n::tr("Switcher.RemoveInputTitle"),
        i18n::trFmt("Switcher.RemoveInputConfirm", currentName),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);

    if (answer != QMessageBox::Yes) {
        return;
    }

    QString errorMsg;
    if (!inputManager_->removeInput(weakSource, &errorMsg) && !errorMsg.isEmpty()) {
        QMessageBox::information(this, i18n::tr("Switcher.RemoveInputTitle"), errorMsg);
    }
}

void SwitcherDock::onDuplicateInputRequested(const OBSWeakSource &weakSource, const QString &currentName)
{
    if (!inputManager_ || !weakSource) {
        return;
    }

    if (inputManager_->playlistController() &&
        inputManager_->playlistController()->isPlaylistScene(weakSource) &&
        !inputManager_->playlistController()->canCreateNewPlaylist()) {
        LicenseDialog::showForFeature(
            this, obs_inputswitcher::i18n::tr("License.ProLock.Playlist"));
        return;
    }

    Q_UNUSED(currentName);
    inputManager_->duplicateInput(weakSource);
}

void SwitcherDock::onVirtualInputRequested(const OBSWeakSource &weakSource, const QString &currentName)
{
    if (!inputManager_ || !weakSource) {
        return;
    }

    Q_UNUSED(currentName);
    inputManager_->createVirtualInput(weakSource);
}

void SwitcherDock::onCardAfvToggled(const OBSWeakSource &weakSource, bool enabled)
{
    if (!audioBusManager_ || !weakSource) {
        return;
    }

    audioBusManager_->setSceneAfvEnabled(weakSource, enabled);
    syncAfvButtons();
}

void SwitcherDock::onCardCollapsedToggled(const OBSWeakSource &weakSource, bool collapsed)
{
    for (InputCardWidget *card : cards_) {
        if (card->weakSource() == weakSource) {
            card->setCollapsed(collapsed);
        }
    }
    if (inputManager_) {
        inputManager_->setInputCollapsed(weakSource, collapsed);
    }
    relayoutGrid(true);
}

void SwitcherDock::onDskSlotsChanged()
{
    syncDskButtons();
}

void SwitcherDock::syncAfvButtons()
{
    for (InputCardWidget *card : cards_) {
        const bool afv = audioBusManager_ && audioBusManager_->isSceneAfvEnabled(card->weakSource());
        card->setAfvState(afv);
    }
}

void SwitcherDock::syncTriggerBadges()
{
    for (InputCardWidget *card : cards_) {
        if (!triggerManager_) {
            card->setTriggerCount(0, 0, true);
            continue;
        }
        int active = 0;
        int exhausted = 0;
        triggerManager_->countSummaryForScene(card->name(), active, exhausted);
        const bool enabled = triggerManager_->isInputTriggersEnabled(card->name());
        card->setTriggerCount(active, exhausted, enabled);
    }
}

void SwitcherDock::syncDskButtons()
{
    for (InputCardWidget *card : cards_) {
        for (int slot = 0; slot < DskEngine::kSlotCount; ++slot) {
            const bool proLocked = dskEngine_ && !dskEngine_->isSlotAllowedByLicense(slot);
            if (!dskEngine_ || !dskEngine_->isSlotAssigned(slot)) {
                card->setDskSlotState(slot, false, false, QString(), proLocked);
                continue;
            }
            const bool assignedHere = dskEngine_->isSceneAssignedInSlot(slot, card->weakSource());
            const bool onAirHere = assignedHere && dskEngine_->isSlotActive(slot);
            const QString elsewhereName = assignedHere ? QString() : dskEngine_->slotSceneName(slot);
            card->setDskSlotState(slot, assignedHere, onAirHere, elsewhereName, proLocked);
        }
    }
}

void SwitcherDock::onTallyChanged(const OBSWeakSource &programWeak, const OBSWeakSource &previewWeak)
{
    lastProgramWeak_ = programWeak;
    lastPreviewWeak_ = previewWeak;
    OBSSource programSrc = programWeak ? OBSGetStrongRef(programWeak) : OBSSource();
    OBSSource previewSrc = previewWeak ? OBSGetStrongRef(previewWeak) : OBSSource();

    for (InputCardWidget *card : cards_) {
        const bool isProgram = programSrc && obs_weak_source_references_source(card->weakSource(), programSrc);
        const bool isPreview = previewSrc && obs_weak_source_references_source(card->weakSource(), previewSrc);

        if (isProgram) {
            card->setTallyState(InputCardWidget::TallyState::Program);
        } else if (isPreview) {
            card->setTallyState(InputCardWidget::TallyState::Preview);
        } else {
            card->setTallyState(InputCardWidget::TallyState::None);
        }
    }
}

void SwitcherDock::updateCountLabel(size_t visibleCount)
{
    const size_t total = cards_.size();
    if (activeCategoryId_ == QLatin1String(InputManager::kCatAll)) {
        countLabel_->setText(i18n::trPluralFmt(total, "Switcher.InputCount.One", "Switcher.InputCount.Many", total));
    } else {
        countLabel_->setText(i18n::trFmt("Switcher.InputCountFiltered", visibleCount, total));
    }
}

void SwitcherDock::setCardZoomPercent(int zoomPct, bool persist)
{
    const int clamped = std::clamp(zoomPct, InputCardWidget::kMinZoomPct, InputCardWidget::kMaxZoomPct);
    const double scale = static_cast<double>(clamped) / 100.0;
    cardZoomPct_ = clamped;

    if (zoomSlider_) {
        const QSignalBlocker blocker(zoomSlider_);
        zoomSlider_->setValue(clamped);
    }
    if (zoomPctLabel_) {
        zoomPctLabel_->setText(QStringLiteral("%1%").arg(clamped));
    }
    if (zoomSmallBtn_) {
        const QSignalBlocker blocker(zoomSmallBtn_);
        zoomSmallBtn_->setChecked(clamped == 80);
    }
    if (zoomMedBtn_) {
        const QSignalBlocker blocker(zoomMedBtn_);
        zoomMedBtn_->setChecked(clamped == 100);
    }
    if (zoomLargeBtn_) {
        const QSignalBlocker blocker(zoomLargeBtn_);
        zoomLargeBtn_->setChecked(clamped == 130);
    }

    for (InputCardWidget *card : cards_) {
        if (card) {
            card->setScaleFactor(scale);
        }
    }
    if (dropIndicator_) {
        dropIndicator_->setFixedSize(3, InputCardWidget::scaledCardHeight(scale));
    }
    if (persist) {
        QSettings settings(QStringLiteral("InputSwitcher"), QStringLiteral("InputSwitcher"));
        settings.setValue(QStringLiteral("switcher/cardZoomPct"), clamped);
    }
    relayoutGrid(true);
}

void SwitcherDock::relayoutGrid(bool force)
{
    if (!gridContainer_ || !scrollArea_ || !scrollArea_->viewport()) {
        return;
    }

    constexpr int kMargin = 3;
    constexpr int kSpacing = 4;
    const double scale = static_cast<double>(cardZoomPct_) / 100.0;
    const int scaledBaseW = InputCardWidget::scaledCardWidth(scale);
    const int scaledCardH = InputCardWidget::scaledCardHeight(scale);
    const int availWidth = scrollArea_->viewport()->width();
    if (!force && availWidth == lastLayoutWidth_) {
        return;
    }
    lastLayoutWidth_ = availWidth;

    const bool showAll = (activeCategoryId_ == QLatin1String(InputManager::kCatAll));
    std::vector<InputCardWidget *> visibleCards;
    visibleCards.reserve(cards_.size());

    for (InputCardWidget *card : cards_) {
        const bool matches = showAll || (card->categoryId() == activeCategoryId_);
        card->setVisible(matches);
        if (matches) {
            visibleCards.push_back(card);
        }
    }

    updateCountLabel(visibleCards.size());

    if (visibleCards.empty()) {
        const QString catLabel = inputManager_
            ? inputManager_->categoryDisplayName(activeCategoryId_)
            : activeCategoryId_;
        emptyLabel_->setText(
            cards_.empty()
                ? i18n::tr("Switcher.EmptyCollectionHint")
                : i18n::trFmt("Switcher.EmptyCategory", catLabel));
        emptyLabel_->setGeometry(kMargin, kMargin, std::max(200, availWidth - kMargin * 2), 90);
        emptyLabel_->show();
        gridContainer_->setMinimumSize(0, 100);
        return;
    }

    emptyLabel_->hide();

    const int wrapRight = std::max(availWidth - kMargin, kMargin + scaledBaseW);
    int x = kMargin;
    int y = kMargin;
    int maxUsedRight = kMargin;

    for (InputCardWidget *card : visibleCards) {
        const int cardW = card->currentWidth();
        const int cardH = card->currentHeight();

        if (x > kMargin && (x + cardW) > wrapRight) {
            x = kMargin;
            y += cardH + kSpacing;
        }

        card->setGeometry(x, y, cardW, cardH);
        maxUsedRight = std::max(maxUsedRight, x + cardW);
        x += cardW + kSpacing;
    }

    const int totalHeight = y + scaledCardH + kMargin;
    const int minWidth = (availWidth < maxUsedRight + kMargin) ? (maxUsedRight + kMargin) : 0;
    gridContainer_->setMinimumSize(minWidth, totalHeight);
    updateVisibleCardPreviews();
}

void SwitcherDock::updateVisibleCardPreviews()
{
    if (!scrollArea_ || !scrollArea_->viewport()) {
        return;
    }
    if (!isVisible()) {
        for (InputCardWidget *card : cards_) {
            if (card) {
                card->setViewportVisible(false);
            }
        }
        return;
    }

    const int sx = scrollArea_->horizontalScrollBar() ? scrollArea_->horizontalScrollBar()->value() : 0;
    const int sy = scrollArea_->verticalScrollBar() ? scrollArea_->verticalScrollBar()->value() : 0;
    const QSize vp = scrollArea_->viewport()->size();
    const QRect visibleRect(sx - 40, sy - 60, vp.width() + 80, vp.height() + 120);

    for (InputCardWidget *card : cards_) {
        if (!card) {
            continue;
        }
        const bool inView = card->isVisible() && card->geometry().intersects(visibleRect);
        card->setViewportVisible(inView);
    }
}

void SwitcherDock::updateDropTarget(InputCardWidget *draggedCard, const QPoint &globalPos, bool commitMove)
{
    if (!draggedCard || !dropIndicator_ || !gridContainer_) {
        if (dropIndicator_) {
            dropIndicator_->hide();
        }
        return;
    }

    const QPoint localPos = gridContainer_->mapFromGlobal(globalPos);
    if (draggedCard->isVisible() && draggedCard->geometry().contains(localPos)) {
        dropIndicator_->hide();
        return;
    }

    InputCardWidget *bestCard = nullptr;
    long long bestDistSq = std::numeric_limits<long long>::max();

    for (InputCardWidget *card : cards_) {
        if (!card || card == draggedCard || !card->isVisible()) {
            continue;
        }
        const QRect rect = card->geometry();
        if (rect.adjusted(-4, -4, 4, 4).contains(localPos)) {
            bestCard = card;
            break;
        }
        const int clampedX = std::clamp(localPos.x(), rect.left(), rect.right());
        const int clampedY = std::clamp(localPos.y(), rect.top(), rect.bottom());
        const long long dx = localPos.x() - clampedX;
        const long long dy = localPos.y() - clampedY;
        const long long distSq = dx * dx + dy * dy;
        if (distSq < bestDistSq) {
            bestDistSq = distSq;
            bestCard = card;
        }
    }

    if (!bestCard) {
        dropIndicator_->hide();
        return;
    }

    const bool insertAfter = (localPos.x() >= (bestCard->x() + bestCard->width() / 2));

    if (!commitMove) {
        const int rawX = insertAfter
            ? (bestCard->x() + bestCard->width() + 1)
            : std::max(0, bestCard->x() - 4);
        const int maxX = std::max(0, gridContainer_->width() - dropIndicator_->width());
        dropIndicator_->setGeometry(std::clamp(rawX, 0, maxX),
                                    bestCard->y(),
                                    3,
                                    bestCard->height());
        dropIndicator_->show();
        dropIndicator_->raise();
        return;
    }

    dropIndicator_->hide();
    if (inputManager_) {
        const OBSWeakSource draggedWeak = draggedCard->weakSource();
        const OBSWeakSource targetWeak = bestCard->weakSource();
        inputManager_->moveInputOrder(draggedWeak, targetWeak, insertAfter);
    }
}

void SwitcherDock::updateFloatButtonState()
{
    if (!floatToggleBtn_) {
        return;
    }
    const bool floating = isDetached();
    floatToggleBtn_->setText(floating ? i18n::tr("Common.Dock") : i18n::tr("Common.Undock"));
    floatToggleBtn_->setToolTip(floating
        ? i18n::tr("Switcher.RedockTip")
        : i18n::tr("Switcher.UndockTip"));
}

void SwitcherDock::ensureDockFeatures()
{
    if (dockController_) {
        dockController_->attachToCurrentHostDock();
    }
    updateFloatButtonState();
}

bool SwitcherDock::isDetached() const
{
    return dockController_ && dockController_->isDetached();
}

void SwitcherDock::setDetached(bool detached)
{
    if (dockController_) {
        dockController_->setDetached(detached);
    }
}

void SwitcherDock::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    ensureDockFeatures();
    relayoutGrid(true);
    updateVisibleCardPreviews();
}

void SwitcherDock::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    updateVisibleCardPreviews();
}

void SwitcherDock::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    relayoutGrid(false);
    updateVisibleCardPreviews();
}

void SwitcherDock::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

bool SwitcherDock::eventFilter(QObject *watched, QEvent *event)
{
    if (scrollArea_ && watched == scrollArea_->viewport() && event) {
        if (event->type() == QEvent::Resize) {
            relayoutGrid(false);
            updateVisibleCardPreviews();
        } else if (event->type() == QEvent::Wheel) {
            auto *wheel = static_cast<QWheelEvent *>(event);
            if ((wheel->modifiers() & Qt::ControlModifier) != 0) {
                const int dy = wheel->angleDelta().y();
                if (dy != 0) {
                    setCardZoomPercent(cardZoomPct_ + (dy > 0 ? 5 : -5));
                    wheel->accept();
                    return true;
                }
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

QSize SwitcherDock::sizeHint() const
{
    return QSize(500, 320);
}

QSize SwitcherDock::minimumSizeHint() const
{
    return QSize(250, 220);
}
