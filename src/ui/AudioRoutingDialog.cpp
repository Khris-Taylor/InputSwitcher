#include "ui/AudioRoutingDialog.hpp"
#include "core/I18n.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <QComboBox>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace i18n = obs_inputswitcher::i18n;

AudioRoutingDialog::AudioRoutingDialog(AudioBusManager *busManager, QWidget *parent)
    : QDialog(parent),
      busManager_(busManager)
{
    setWindowTitle(i18n::tr("AudioRouting.WindowTitle"));
    ThemeStyle::applyAppIcon(this);
    resize(660, 480);
    setMinimumSize(520, 400);

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    if (busManager_) {
        connect(busManager_, &AudioBusManager::outputDevicesChanged,
                this, &AudioRoutingDialog::syncFromManager);
        connect(busManager_, &AudioBusManager::busStatesChanged,
                this, &AudioRoutingDialog::updateBusStatusLabels);
        connect(busManager_, &AudioBusManager::asioOutputChanged,
                this, &AudioRoutingDialog::syncAsioFromManager);
    }

    syncFromManager();
}

void AudioRoutingDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void AudioRoutingDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();

    QString qss = ThemeStyle::dialogBaseQss(t);
    qss += QStringLiteral(
        "QLabel#MasterBusBadge {"
        "  background-color: %1; border: 1px solid %2; color: %3;"
        "  font-weight: bold; font-size: 12px; border-radius: 4px;"
        "}"
        "QLabel#AuxBusBadge {"
        "  background-color: %4; border: 1px solid %5; color: %6;"
        "  font-weight: bold; font-size: 12px; border-radius: 4px;"
        "}"
        "QLabel#AsioChBadge {"
        "  background-color: %4; border: 1px solid %5; color: %6;"
        "  font-weight: bold; font-size: 10px; border-radius: 3px;"
        "}"
        "QTabWidget::pane {"
        "  border: 1px solid %7; border-radius: 4px; background-color: %8; top: -1px;"
        "}"
        "QTabWidget[singleTab=\"true\"]::pane {"
        "  border: none; background: transparent; top: 0px;"
        "}"
        "QTabBar::tab {"
        "  background-color: %9; color: %10; border: 1px solid %7;"
        "  border-bottom: none; border-top-left-radius: 4px; border-top-right-radius: 4px;"
        "  padding: 6px 14px; margin-right: 2px; font-weight: 600;"
        "}"
        "QTabBar::tab:selected {"
        "  background-color: %8; color: %6; border-bottom: 1px solid %8;"
        "}"
        "QTabBar::tab:hover:!selected {"
        "  background-color: %11; color: %6;"
        "}"
        "QFrame#AsioUnavailableCard {"
        "  background-color: %4; border: 1px solid %5; border-radius: 6px;"
        "}"
        "QScrollArea#AsioMatrixScroll {"
        "  background: transparent; border: none;"
        "}"
        "QWidget#AsioMatrixContainer {"
        "  background: transparent;"
        "}"
    ).arg(t.accent, t.accentBorder, t.accentText, t.bgSurfaceRaised, t.borderStrong, t.textPrimary)
     .arg(t.borderSubtle, t.bgSurface, t.bgButton, t.textSecondary, t.bgButtonHover);

    setStyleSheet(qss);
    updateBusStatusLabels();
    if (busManager_) {
        updateAsioStatusBadge(busManager_->asioOutputState());
    }
}

void AudioRoutingDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                             ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    root->setSpacing(10);

    tabs_ = new QTabWidget(this);

    auto *systemTab = new QWidget(tabs_);
    setupSystemTab(systemTab);
    tabs_->addTab(systemTab, i18n::tr("AudioRouting.Tab.System"));

    asioTab_ = new QWidget(tabs_);
    setupAsioTab(asioTab_);
    tabs_->addTab(asioTab_, i18n::tr("AudioRouting.Tab.Asio"));

    root->addWidget(tabs_, 1);

    // Rodapé compartilhado
    auto *footer = new QHBoxLayout();
    footer->setSpacing(8);
    refreshBtn_ = new QPushButton(i18n::tr("AudioRouting.RefreshDevices"), this);
    refreshBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    refreshBtn_->setCursor(Qt::PointingHandCursor);
    connect(refreshBtn_, &QPushButton::clicked, this, &AudioRoutingDialog::onRefreshClicked);
    footer->addWidget(refreshBtn_);
    footer->addStretch(1);

    auto *closeBtn = new QPushButton(i18n::tr("Common.Close"), this);
    closeBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    closeBtn->setMinimumWidth(90);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footer->addWidget(closeBtn);
    root->addLayout(footer);
}

void AudioRoutingDialog::setupSystemTab(QWidget *tab)
{
    systemTabLayout_ = new QVBoxLayout(tab);
    auto *layout = systemTabLayout_;
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(10);

    // 1. Roteamento por Bus (M, A, B, C, D, E)
    auto *busGroup = new QGroupBox(i18n::tr("AudioRouting.DirectBusSection"), tab);
    auto *busGrid = new QGridLayout(busGroup);
    busGrid->setContentsMargins(10, 14, 10, 10);
    busGrid->setHorizontalSpacing(10);
    busGrid->setVerticalSpacing(7);

    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        const bool isMaster = (bus == 0);
        auto *badge = new QLabel(AudioBusManager::busShortLabel(bus), busGroup);
        badge->setObjectName(isMaster ? QStringLiteral("MasterBusBadge") : QStringLiteral("AuxBusBadge"));
        badge->setAlignment(Qt::AlignCenter);
        badge->setFixedSize(26, 24);

        auto *nameLbl = new QLabel(AudioBusManager::busFullLabel(bus), busGroup);
        nameLbl->setMinimumWidth(120);

        auto *combo = new QComboBox(busGroup);
        combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, bus, combo](int idx) {
            if (syncingUi_ || !busManager_ || idx < 0) {
                return;
            }
            const QString devId = combo->itemData(idx).toString();
            busManager_->setBusOutputDevice(bus, devId);
        });
        busCombos_[static_cast<size_t>(bus)] = combo;

        auto *statusLbl = new QLabel(i18n::tr("AudioRouting.Status.Disabled"), busGroup);
        statusLbl->setMinimumWidth(92);
        statusLbl->setAlignment(Qt::AlignCenter);
        busStatusLabels_[static_cast<size_t>(bus)] = statusLbl;

        busGrid->addWidget(badge, bus, 0);
        busGrid->addWidget(nameLbl, bus, 1);
        busGrid->addWidget(combo, bus, 2);
        busGrid->addWidget(statusLbl, bus, 3);
    }
    busGrid->setColumnStretch(2, 1);
    layout->addWidget(busGroup);

    // 2. Barramento de Fones / Monitoração (Solo PFL + Monitor)
    auto *hpGroup = new QGroupBox(i18n::tr("AudioRouting.HeadphonesSection"), tab);
    auto *hpLayout = new QVBoxLayout(hpGroup);
    hpLayout->setContentsMargins(10, 14, 10, 10);
    hpLayout->setSpacing(6);

    auto *hpRow = new QHBoxLayout();
    hpRow->setSpacing(8);
    auto *hpLbl = new QLabel(i18n::tr("AudioRouting.HeadphonesDeviceLabel"), hpGroup);
    headphoneCombo_ = new QComboBox(hpGroup);
    headphoneCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(headphoneCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (syncingUi_ || !busManager_ || idx < 0) {
            return;
        }
        const QString devId = headphoneCombo_->itemData(idx).toString();
        const QString devName = headphoneCombo_->itemText(idx);
        busManager_->setHeadphoneDevice(devId, devName);
    });
    hpRow->addWidget(hpLbl);
    hpRow->addWidget(headphoneCombo_, 1);
    hpLayout->addLayout(hpRow);

    auto *hpHint = new QLabel(i18n::tr("AudioRouting.HeadphonesHint"), hpGroup);
    hpHint->setObjectName(QStringLiteral("MutedLabel"));
    hpHint->setWordWrap(true);
    hpLayout->addWidget(hpHint);
    layout->addWidget(hpGroup);

    layout->addStretch(1);
}

void AudioRoutingDialog::setupAsioTab(QWidget *tab)
{
    auto *layout = new QVBoxLayout(tab);
    layout->setContentsMargins(10, 10, 10, 10);
    layout->setSpacing(10);

    // Estado indisponível (Linux ou OBS < 33.1 / sem win-asio / Modo Seguro)
    asioUnavailableCard_ = new QFrame(tab);
    asioUnavailableCard_->setObjectName(QStringLiteral("AsioUnavailableCard"));
    auto *unavailLayout = new QVBoxLayout(asioUnavailableCard_);
    unavailLayout->setContentsMargins(18, 22, 18, 22);
    unavailLayout->setSpacing(8);

    asioUnavailableLabel_ = new QLabel(
#if defined(__linux__)
        i18n::tr("AudioRouting.Asio.UnavailableLinux"),
#else
        i18n::tr("AudioRouting.Asio.UnavailableModule"),
#endif
        asioUnavailableCard_);
    asioUnavailableLabel_->setWordWrap(true);
    asioUnavailableLabel_->setAlignment(Qt::AlignCenter);
    unavailLayout->addWidget(asioUnavailableLabel_);
    layout->addWidget(asioUnavailableCard_);

    // Estado disponível (OBS 33.1+ Windows com módulo win-asio)
    asioAvailableContainer_ = new QWidget(tab);
    auto *availLayout = new QVBoxLayout(asioAvailableContainer_);
    availLayout->setContentsMargins(0, 0, 0, 0);
    availLayout->setSpacing(8);

    // Linha 1: Driver ASIO + Status
    auto *driverRow = new QHBoxLayout();
    driverRow->setSpacing(8);
    auto *driverLbl = new QLabel(i18n::tr("AudioRouting.Asio.DriverLabel"), asioAvailableContainer_);
    asioDriverCombo_ = new QComboBox(asioAvailableContainer_);
    asioDriverCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    connect(asioDriverCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &AudioRoutingDialog::onAsioDriverChanged);

    asioStatusLabel_ = new QLabel(i18n::tr("AudioRouting.Asio.Status.Disabled"), asioAvailableContainer_);
    asioStatusLabel_->setMinimumWidth(100);
    asioStatusLabel_->setAlignment(Qt::AlignCenter);

    driverRow->addWidget(driverLbl);
    driverRow->addWidget(asioDriverCombo_, 1);
    driverRow->addWidget(asioStatusLabel_);
    availLayout->addLayout(driverRow);

    // Linha 2: Painel / Reiniciar / Auto-Mapear / Limpar
    auto *btnRow = new QHBoxLayout();
    btnRow->setSpacing(6);

    asioControlPanelBtn_ = new QPushButton(i18n::tr("AudioRouting.Asio.ControlPanelBtn"), asioAvailableContainer_);
    asioControlPanelBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    asioControlPanelBtn_->setCursor(Qt::PointingHandCursor);
    connect(asioControlPanelBtn_, &QPushButton::clicked, this, [this]() {
        if (busManager_) {
            busManager_->openAsioControlPanel();
        }
    });

    asioResetBtn_ = new QPushButton(i18n::tr("AudioRouting.Asio.ResetDriverBtn"), asioAvailableContainer_);
    asioResetBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    asioResetBtn_->setCursor(Qt::PointingHandCursor);
    connect(asioResetBtn_, &QPushButton::clicked, this, [this]() {
        if (busManager_) {
            busManager_->resetAsioOutputDevice();
        }
    });

    asioAutoMapBtn_ = new QPushButton(i18n::tr("AudioRouting.Asio.AutoMapBtn"), asioAvailableContainer_);
    asioAutoMapBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    asioAutoMapBtn_->setCursor(Qt::PointingHandCursor);
    asioAutoMapBtn_->setToolTip(i18n::tr("AudioRouting.Asio.AutoMapTip"));
    connect(asioAutoMapBtn_, &QPushButton::clicked, this, &AudioRoutingDialog::onAsioAutoMapStereo);

    asioClearAllBtn_ = new QPushButton(i18n::tr("AudioRouting.Asio.ClearAllBtn"), asioAvailableContainer_);
    asioClearAllBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    asioClearAllBtn_->setCursor(Qt::PointingHandCursor);
    connect(asioClearAllBtn_, &QPushButton::clicked, this, &AudioRoutingDialog::onAsioClearAll);

    btnRow->addWidget(asioControlPanelBtn_);
    btnRow->addWidget(asioResetBtn_);
    btnRow->addStretch(1);
    btnRow->addWidget(asioAutoMapBtn_);
    btnRow->addWidget(asioClearAllBtn_);
    availLayout->addLayout(btnRow);

    // Matriz de roteamento dos canais físicos
    auto *matrixGroup = new QGroupBox(i18n::tr("AudioRouting.Asio.RoutingSection"), asioAvailableContainer_);
    auto *matrixGroupLayout = new QVBoxLayout(matrixGroup);
    matrixGroupLayout->setContentsMargins(8, 12, 8, 8);
    matrixGroupLayout->setSpacing(6);

    asioMatrixScroll_ = new QScrollArea(matrixGroup);
    asioMatrixScroll_->setObjectName(QStringLiteral("AsioMatrixScroll"));
    asioMatrixScroll_->setWidgetResizable(true);
    asioMatrixScroll_->setFrameShape(QFrame::NoFrame);

    asioMatrixContainer_ = new QWidget(asioMatrixScroll_);
    asioMatrixContainer_->setObjectName(QStringLiteral("AsioMatrixContainer"));
    asioMatrixGrid_ = new QGridLayout(asioMatrixContainer_);
    asioMatrixGrid_->setContentsMargins(2, 2, 2, 2);
    asioMatrixGrid_->setHorizontalSpacing(10);
    asioMatrixGrid_->setVerticalSpacing(6);
    asioMatrixGrid_->setColumnStretch(2, 1);

    asioPromptLabel_ = new QLabel(i18n::tr("AudioRouting.Asio.SelectDriverPrompt"), asioMatrixContainer_);
    asioPromptLabel_->setObjectName(QStringLiteral("MutedLabel"));
    asioPromptLabel_->setWordWrap(true);
    asioPromptLabel_->setAlignment(Qt::AlignCenter);
    asioMatrixGrid_->addWidget(asioPromptLabel_, 0, 0, 1, 3);

    asioMatrixScroll_->setWidget(asioMatrixContainer_);
    matrixGroupLayout->addWidget(asioMatrixScroll_, 1);
    availLayout->addWidget(matrixGroup, 1);

    auto *asioHint = new QLabel(i18n::tr("AudioRouting.Asio.Hint"), asioAvailableContainer_);
    asioHint->setObjectName(QStringLiteral("MutedLabel"));
    asioHint->setWordWrap(true);
    availLayout->addWidget(asioHint);

    layout->addWidget(asioAvailableContainer_, 1);
}

void AudioRoutingDialog::syncFromManager()
{
    syncingUi_ = true;
    rebuildDeviceCombos();
    rebuildHeadphoneCombo();
    updateBusStatusLabels();
    syncingUi_ = false;
    syncAsioFromManager();
}

void AudioRoutingDialog::syncAsioFromManager()
{
    if (!busManager_ || !asioUnavailableCard_ || !asioAvailableContainer_) {
        return;
    }

    const AudioBusManager::AsioOutputState st = busManager_->asioOutputState();
    const bool showAsioTab = st.moduleAvailable && (!st.drivers.empty() || !st.deviceName.isEmpty());

    if (tabs_ && asioTab_) {
        const int asioIdx = tabs_->indexOf(asioTab_);
        if (asioIdx >= 0) {
            tabs_->setTabVisible(asioIdx, showAsioTab);
            if (!showAsioTab && tabs_->currentIndex() == asioIdx) {
                tabs_->setCurrentIndex(0);
            }
        }
        if (QTabBar *tb = tabs_->tabBar()) {
            tb->setVisible(showAsioTab);
        }
        const bool singleTab = !showAsioTab;
        if (tabs_->property("singleTab").toBool() != singleTab) {
            tabs_->setProperty("singleTab", singleTab);
            ThemeStyle::repolish(tabs_);
        }
    }
    if (systemTabLayout_) {
        const int m = showAsioTab ? 10 : 0;
        systemTabLayout_->setContentsMargins(m, m, m, m);
    }

    asioUnavailableCard_->setVisible(!st.moduleAvailable);
    asioAvailableContainer_->setVisible(st.moduleAvailable);
    if (!showAsioTab) {
        return;
    }

    syncingAsio_ = true;
    if (asioDriverCombo_) {
        const QSignalBlocker blocker(asioDriverCombo_);
        asioDriverCombo_->clear();
        asioDriverCombo_->addItem(i18n::tr("AudioRouting.Asio.Disabled"), QString());

        auto *model = qobject_cast<QStandardItemModel *>(asioDriverCombo_->model());
        for (const auto &drv : st.drivers) {
            asioDriverCombo_->addItem(drv.name, drv.name);
            if (!drv.loadable && model) {
                if (QStandardItem *item = model->item(asioDriverCombo_->count() - 1)) {
                    item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
                }
            }
        }

        int matchIdx = asioDriverCombo_->findData(st.deviceName);
        if (matchIdx < 0 && !st.deviceName.isEmpty()) {
            asioDriverCombo_->addItem(i18n::trFmt("Common.UnavailablePrefix", st.deviceName), st.deviceName);
            matchIdx = asioDriverCombo_->count() - 1;
        }
        asioDriverCombo_->setCurrentIndex(std::max(0, matchIdx));
    }

    const bool hasDevice = !st.deviceName.isEmpty();
    if (asioControlPanelBtn_) {
        asioControlPanelBtn_->setEnabled(hasDevice && !st.driverError);
    }
    if (asioResetBtn_) {
        asioResetBtn_->setEnabled(hasDevice);
    }
    const bool hasChannels = !st.channels.empty();
    if (asioAutoMapBtn_) {
        asioAutoMapBtn_->setEnabled(hasDevice && hasChannels);
    }
    if (asioClearAllBtn_) {
        asioClearAllBtn_->setEnabled(hasDevice && hasChannels);
    }

    updateAsioStatusBadge(st);
    rebuildAsioMatrix(st);
    syncingAsio_ = false;
}

void AudioRoutingDialog::rebuildAsioMatrix(const AudioBusManager::AsioOutputState &state)
{
    if (!asioMatrixGrid_ || !asioMatrixContainer_) {
        return;
    }

    asioChannelCombos_.clear();
    asioChannelIndices_.clear();

    while (QLayoutItem *item = asioMatrixGrid_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            if (w != asioPromptLabel_) {
                w->deleteLater();
            }
        }
        delete item;
    }

    if (state.deviceName.isEmpty()) {
        asioPromptLabel_->setText(i18n::tr("AudioRouting.Asio.SelectDriverPrompt"));
        asioPromptLabel_->show();
        asioMatrixGrid_->addWidget(asioPromptLabel_, 0, 0, 1, 3);
        asioMatrixGrid_->setRowStretch(1, 1);
        return;
    }

    if (state.channels.empty()) {
        asioPromptLabel_->setText(i18n::tr("AudioRouting.Asio.DriverErrorPrompt"));
        asioPromptLabel_->show();
        asioMatrixGrid_->addWidget(asioPromptLabel_, 0, 0, 1, 3);
        asioMatrixGrid_->setRowStretch(1, 1);
        return;
    }

    asioPromptLabel_->hide();
    int row = 0;
    for (const auto &ch : state.channels) {
        auto *badge = new QLabel(QStringLiteral("Ch %1").arg(ch.index + 1), asioMatrixContainer_);
        badge->setObjectName(QStringLiteral("AsioChBadge"));
        badge->setAlignment(Qt::AlignCenter);
        badge->setFixedSize(44, 22);

        auto *nameLbl = new QLabel(ch.name, asioMatrixContainer_);
        nameLbl->setMinimumWidth(140);

        auto *combo = new QComboBox(asioMatrixContainer_);
        combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        populateAsioRouteCombo(combo, state.obsTrackChannels, ch.encodedRoute);

        const int deviceChIdx = ch.index;
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
                [this, combo, deviceChIdx](int idx) {
                    if (syncingAsio_ || !busManager_ || idx < 0) {
                        return;
                    }
                    const int64_t route = combo->itemData(idx).toLongLong();
                    int trackIdx = -1;
                    int obsCh = -1;
                    if (AudioBusManager::decodeAsioRoute(route, trackIdx, obsCh) &&
                        trackIdx >= 0 && trackIdx < AudioBusManager::kBusCount &&
                        !busManager_->isBusAllowedByLicense(trackIdx)) {
                        syncAsioFromManager();
                        LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.AudioBuses"));
                        return;
                    }
                    busManager_->setAsioOutputChannelRoute(deviceChIdx, route);
                });

        asioMatrixGrid_->addWidget(badge, row, 0);
        asioMatrixGrid_->addWidget(nameLbl, row, 1);
        asioMatrixGrid_->addWidget(combo, row, 2);

        asioChannelCombos_.push_back(combo);
        asioChannelIndices_.push_back(deviceChIdx);
        ++row;
    }
    asioMatrixGrid_->setRowStretch(row, 1);
}

QString AudioRoutingDialog::formatAsioTrackChannelLabel(int trackIdx, int channelIdx) const
{
    const QString trackName = (trackIdx == AudioBusManager::kAsioMonitoringTrackIndex)
        ? i18n::tr("AudioRouting.Asio.MonitoringLabel")
        : AudioBusManager::busFullLabel(trackIdx);

    if (channelIdx == 0) {
        return i18n::trFmt("AudioRouting.Asio.ChannelLeft", trackName);
    }
    if (channelIdx == 1) {
        return i18n::trFmt("AudioRouting.Asio.ChannelRight", trackName);
    }
    return i18n::trFmt("AudioRouting.Asio.ChannelN", trackName, channelIdx + 1);
}

void AudioRoutingDialog::populateAsioRouteCombo(QComboBox *combo,
                                                int obsTrackChannels,
                                                int64_t currentRoute)
{
    if (!combo) {
        return;
    }
    const QSignalBlocker blocker(combo);
    combo->clear();
    combo->addItem(i18n::tr("AudioRouting.Asio.ChannelMute"), QVariant::fromValue<qlonglong>(-1));

    const int safeObsChannels = std::clamp(obsTrackChannels, 1, MAX_AUDIO_CHANNELS);

    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        const bool allowed = !busManager_ || busManager_->isBusAllowedByLicense(bus);
        for (int c = 0; c < safeObsChannels; ++c) {
            QString label = formatAsioTrackChannelLabel(bus, c);
            if (!allowed) {
                label += QStringLiteral(" ★ PRO");
            }
            const int64_t encoded = AudioBusManager::encodeAsioRoute(bus, c);
            combo->addItem(label, QVariant::fromValue<qlonglong>(encoded));
        }
    }

    for (int c = 0; c < safeObsChannels; ++c) {
        const int64_t encoded = AudioBusManager::encodeAsioRoute(
            AudioBusManager::kAsioMonitoringTrackIndex, c);
        combo->addItem(
            formatAsioTrackChannelLabel(AudioBusManager::kAsioMonitoringTrackIndex, c),
            QVariant::fromValue<qlonglong>(encoded));
    }

    const int matchIdx = combo->findData(QVariant::fromValue<qlonglong>(currentRoute));
    combo->setCurrentIndex(matchIdx >= 0 ? matchIdx : 0);
}

void AudioRoutingDialog::updateAsioStatusBadge(const AudioBusManager::AsioOutputState &state)
{
    if (!asioStatusLabel_) {
        return;
    }
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    if (state.deviceName.isEmpty()) {
        asioStatusLabel_->setText(i18n::tr("AudioRouting.Asio.Status.Disabled"));
        asioStatusLabel_->setStyleSheet(
            ThemeStyle::badgeQss(t, ThemeStyle::Tone::Neutral, 3, 10, QStringLiteral("2px 6px"), false));
    } else if (state.driverError) {
        asioStatusLabel_->setText(i18n::tr("AudioRouting.Asio.Status.Error"));
        asioStatusLabel_->setStyleSheet(
            ThemeStyle::badgeQss(t, ThemeStyle::Tone::Danger, 3, 10, QStringLiteral("2px 6px"), true));
    } else if (state.active) {
        asioStatusLabel_->setText(i18n::tr("AudioRouting.Asio.Status.Active"));
        asioStatusLabel_->setStyleSheet(
            ThemeStyle::badgeQss(t, ThemeStyle::Tone::Success, 3, 10, QStringLiteral("2px 6px"), true));
    } else {
        asioStatusLabel_->setText(i18n::tr("AudioRouting.Status.Waiting"));
        asioStatusLabel_->setStyleSheet(
            ThemeStyle::badgeQss(t, ThemeStyle::Tone::Warning, 3, 10, QStringLiteral("2px 6px"), false));
    }
}

void AudioRoutingDialog::onAsioDriverChanged(int index)
{
    if (syncingAsio_ || !busManager_ || !asioDriverCombo_ || index < 0) {
        return;
    }
    const QString driverName = asioDriverCombo_->itemData(index).toString();
    busManager_->setAsioOutputDevice(driverName);
}

void AudioRoutingDialog::onAsioAutoMapStereo()
{
    if (!busManager_) {
        return;
    }
    const AudioBusManager::AsioOutputState st = busManager_->asioOutputState();
    if (!st.moduleAvailable || st.channels.empty()) {
        return;
    }

    std::vector<std::pair<int, int64_t>> batch;
    batch.reserve(st.channels.size());

    int pairBusIdx = 0;
    for (size_t i = 0; i < st.channels.size(); ++i) {
        const int hwIdx = st.channels[i].index;
        int64_t target = -1;
        if (pairBusIdx < AudioBusManager::kBusCount &&
            busManager_->isBusAllowedByLicense(pairBusIdx)) {
            const int stereoCh = static_cast<int>(i % 2);
            if (stereoCh < st.obsTrackChannels) {
                target = AudioBusManager::encodeAsioRoute(pairBusIdx, stereoCh);
            }
        }
        batch.emplace_back(hwIdx, target);
        if ((i % 2) == 1) {
            ++pairBusIdx;
            while (pairBusIdx < AudioBusManager::kBusCount &&
                   !busManager_->isBusAllowedByLicense(pairBusIdx)) {
                ++pairBusIdx;
            }
        }
    }

    busManager_->setAsioOutputChannelRoutes(batch);
}

void AudioRoutingDialog::onAsioClearAll()
{
    if (!busManager_) {
        return;
    }
    const AudioBusManager::AsioOutputState st = busManager_->asioOutputState();
    if (!st.moduleAvailable || st.channels.empty()) {
        return;
    }

    std::vector<std::pair<int, int64_t>> batch;
    batch.reserve(st.channels.size());
    for (const auto &ch : st.channels) {
        batch.emplace_back(ch.index, -1);
    }
    busManager_->setAsioOutputChannelRoutes(batch);
}

void AudioRoutingDialog::rebuildDeviceCombos()
{
    if (!busManager_) {
        return;
    }
    const std::vector<AudioOutputDeviceInfo> devices = busManager_->availableOutputDevices();

    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        QComboBox *combo = busCombos_[static_cast<size_t>(bus)];
        if (!combo) {
            continue;
        }
        const QSignalBlocker blocker(combo);
        const QString desiredId = busManager_->busState(bus).outputDeviceId;

        combo->clear();
        combo->addItem(i18n::tr("AudioRouting.DisabledNoDirect"), QString());
        combo->addItem(i18n::tr("Common.SystemDefault"), QString::fromLatin1(AudioOutputRouter::kDefaultDeviceId));

        for (const auto &dev : devices) {
            combo->addItem(dev.description, dev.id);
        }

        int matchIdx = combo->findData(desiredId);
        if (matchIdx < 0 && !desiredId.isEmpty()) {
            combo->addItem(i18n::trFmt("Common.UnavailablePrefix", busManager_->outputDeviceDisplayName(desiredId)), desiredId);
            matchIdx = combo->count() - 1;
        }
        combo->setCurrentIndex(std::max(0, matchIdx));
        const bool busAllowed = busManager_->isBusAllowedByLicense(bus);
        combo->setEnabled(busAllowed);
        combo->setToolTip(busAllowed ? QString() : i18n::tr("License.ProLock.AudioBuses"));
    }
}

void AudioRoutingDialog::rebuildHeadphoneCombo()
{
    if (!headphoneCombo_ || !busManager_) {
        return;
    }
    const QSignalBlocker blocker(headphoneCombo_);
    const QString curId = busManager_->headphoneDeviceId();
    const auto devices = busManager_->availableMonitoringDevices();

    headphoneCombo_->clear();
    for (const auto &pair : devices) {
        headphoneCombo_->addItem(pair.first, pair.second);
    }

    int idx = headphoneCombo_->findData(curId);
    if (idx < 0 && !curId.isEmpty()) {
        const QString curName = busManager_->headphoneDeviceName();
        headphoneCombo_->addItem(curName.isEmpty() ? curId : curName, curId);
        idx = headphoneCombo_->count() - 1;
    }
    if (idx >= 0) {
        headphoneCombo_->setCurrentIndex(idx);
    }
}

void AudioRoutingDialog::updateBusStatusLabels()
{
    if (!busManager_) {
        return;
    }
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        QLabel *lbl = busStatusLabels_[static_cast<size_t>(bus)];
        if (!lbl) {
            continue;
        }
        const AudioBusState st = busManager_->busState(bus);
        if (!busManager_->isBusAllowedByLicense(bus)) {
            lbl->setText(QStringLiteral("PRO"));
            lbl->setToolTip(i18n::tr("License.ProLock.AudioBuses"));
            lbl->setStyleSheet(ThemeStyle::badgeQss(t, ThemeStyle::Tone::Warning, 3, 10, QStringLiteral("2px 6px"), true));
        } else if (st.outputDeviceId.isEmpty()) {
            lbl->setText(i18n::tr("AudioRouting.Status.Disabled"));
            lbl->setStyleSheet(ThemeStyle::badgeQss(t, ThemeStyle::Tone::Neutral, 3, 10, QStringLiteral("2px 6px"), false));
        } else if (st.outputActive && st.muted) {
            lbl->setText(i18n::tr("AudioRouting.Status.Muted"));
            lbl->setStyleSheet(ThemeStyle::badgeQss(t, ThemeStyle::Tone::Danger, 3, 10, QStringLiteral("2px 6px"), true));
        } else if (st.outputActive) {
            lbl->setText(i18n::tr("AudioRouting.Status.Active"));
            lbl->setStyleSheet(ThemeStyle::badgeQss(t, ThemeStyle::Tone::Success, 3, 10, QStringLiteral("2px 6px"), true));
        } else {
            lbl->setText(i18n::tr("AudioRouting.Status.Waiting"));
            lbl->setStyleSheet(ThemeStyle::badgeQss(t, ThemeStyle::Tone::Warning, 3, 10, QStringLiteral("2px 6px"), false));
        }
    }
}

void AudioRoutingDialog::onRefreshClicked()
{
    if (busManager_) {
        busManager_->refreshOutputDevices();
    }
}
