#include "ui/VerticalMixerDock.hpp"
#include "core/FilterClipboard.hpp"
#include "core/I18n.hpp"
#include "core/InputManager.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"
#include "ui/AudioRoutingDialog.hpp"
#include "ui/AudioVuMeterWidget.hpp"
#include "ui/FloatingDockController.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <QApplication>
#include <QEvent>
#include <QFontMetrics>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QMenu>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QSettings>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QSplitter>
#include <QStringList>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

namespace i18n = obs_inputswitcher::i18n;

constexpr int kStripWidth = 104;
constexpr int kCollapsedStripWidth = 36;
constexpr int kBusStripWidth = 74;
constexpr int kCollapsedBusStripWidth = 30;
constexpr int kStripMinHeight = 228;
constexpr int kStripMaxHeight = 340;
constexpr int kFaderMinHeight = 76;
constexpr int kFaderMaxHeight = 204;
constexpr int kMeterIntervalMs = 50;
constexpr int kMinInputsWidth = 84;
constexpr int kMinOutputsWidth = 82;
constexpr int kSplitterSaveDebounceMs = 300;
constexpr const char *kMixerSettingsOrg = "InputSwitcher";
constexpr const char *kMixerSettingsApp = "InputSwitcher";
constexpr const char *kOutputsWidthKey = "mixer/outputsSectionWidth";
constexpr float kMinDb = -60.0f;

float linearGainToDb(float linear)
{
    if (!std::isfinite(linear) || linear <= 1e-6f) {
        return -100.0f;
    }
    return 20.0f * std::log10(linear);
}

float deflectionToLinear(float def)
{
    const float c = std::clamp(def, 0.0f, 1.0f);
    return c * c * c;
}

float linearToDeflection(float linear)
{
    const float c = std::clamp(linear, 0.0f, 1.0f);
    return std::cbrt(c);
}

QString formatDbShort(float db)
{
    if (!std::isfinite(db) || db <= kMinDb + 0.5f) {
        return QStringLiteral("-∞");
    }
    return QStringLiteral("%1 dB").arg(db, 0, 'f', 1);
}

void updatePeakReadoutLabel(QLabel *label, float peakDb, int &lastTier, bool preFader = false)
{
    if (!label) {
        return;
    }
    int tier = 0;
    const char *tierProp = "silent";
    if (!std::isfinite(peakDb) || peakDb <= kMinDb + 0.5f) {
        label->setText(preFader ? QStringLiteral("PFL: -∞") : QStringLiteral("VU: -∞"));
    } else {
        label->setText((preFader ? QStringLiteral("PFL:%1") : QStringLiteral("VU:%1")).arg(peakDb, 0, 'f', 1));
        if (peakDb >= -3.0f) {
            tier = 3;
            tierProp = "clip";
        } else if (peakDb >= -12.0f) {
            tier = 2;
            tierProp = "warn";
        } else {
            tier = 1;
            tierProp = "nominal";
        }
    }
    if (tier != lastTier) {
        lastTier = tier;
        label->setProperty("peakTier", QString::fromLatin1(tierProp));
        ThemeStyle::repolish(label);
    }
}

} // namespace

// ============================================================================
// ChannelStripWidget
// ============================================================================

ChannelStripWidget::ChannelStripWidget(const AudioChannelInfo &info,
                                       AudioBusManager *busManager,
                                       QWidget *parent)
    : QFrame(parent),
      info_(info),
      busManager_(busManager)
{
    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    const float baseVol = busManager_ ? busManager_->channelBaseVolume(info_.id) : 1.0f;
    applyLinearVolumeToSlider(baseVol);

    OBSSourceAutoRelease src = OBSGetStrongRef(info_.audioWeak);
    if (src) {
        if (signal_handler_t *sh = obs_source_get_signal_handler(src)) {
            volumeSignal_.Connect(sh, "volume", &ChannelStripWidget::onObsVolumeChanged, this);
            muteSignal_.Connect(sh, "mute", &ChannelStripWidget::onObsMuteChanged, this);
            filterAddSignal_.Connect(sh, "filter_add", &ChannelStripWidget::onObsFiltersChanged, this);
            filterRemoveSignal_.Connect(sh, "filter_remove", &ChannelStripWidget::onObsFiltersChanged, this);
        }
        onMuteSignalFromObs(obs_source_muted(src));
    }

    syncFromManager(info_);
    refreshFilterButtonState();
}

ChannelStripWidget::~ChannelStripWidget()
{
    volumeSignal_.Disconnect();
    muteSignal_.Disconnect();
    filterAddSignal_.Disconnect();
    filterRemoveSignal_.Disconnect();
}

void ChannelStripWidget::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void ChannelStripWidget::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();

    const QColor tagColor(tagColor_);
    const bool hasTag = tagColor.isValid();
    const QString stripBg = hasTag
        ? ThemeStyle::blendTagColor(tagColor, t, t.dark ? 0.16 : 0.14).name()
        : t.bgSurface;
    const QString stripBorder = hasTag ? tagColor.name() : t.borderSubtle;
    const QString accentBg = hasTag ? tagColor.name() : t.borderStrong;

    QString qss;
    qss.reserve(2400);
    qss += QStringLiteral(
        "QFrame#MixerChannelStrip { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
        "QFrame#StripTagAccent { background-color: %10; border: none; border-radius: 2px; }"
        "QLabel#StripNameLabel { color: %3; font-size: 10px; font-weight: bold; background: transparent; }"
        "QLabel#StripBusSummary { color: %4; font-size: 9px; font-weight: bold; background: transparent; }"
        "QLabel#StripDbLabel { color: %5; font-family: monospace; font-size: 9px; background: transparent; }"
        "QLabel#StripPeakLabel { font-family: monospace; font-size: 9px; font-weight: bold; background: transparent; color: %6; }"
        "QLabel#StripPeakLabel[peakTier=\"nominal\"] { color: %7; }"
        "QLabel#StripPeakLabel[peakTier=\"warn\"] { color: %8; }"
        "QLabel#StripPeakLabel[peakTier=\"clip\"] { color: %9; }"
    ).arg(stripBg, stripBorder, t.textPrimary, t.textAccent, t.textMuted,
          t.vuReadoutSilent, t.vuReadoutNominal, t.vuReadoutWarn, t.vuReadoutClip)
     .arg(accentBg);

    qss += QStringLiteral(
        "QPushButton {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 3px; font-size: 9px; font-weight: bold; padding: 0px;"
        "}"
        "QPushButton:hover:enabled { background-color: %4; color: %5; }"
        "QPushButton:disabled { color: %6; background-color: %7; border-color: %8; }"
        "QPushButton#StripCollapseBtn { background-color: %1; color: %9; border: 1px solid %3; border-radius: 3px; font-size: 10px; font-weight: bold; padding: 0px; }"
    ).arg(t.bgButton, t.textSecondary, t.borderDefault, t.bgButtonHover, t.textPrimary,
          t.textDisabled, t.bgButtonDisabled, t.borderSubtle, t.textMuted);

    qss += QStringLiteral(
        "QPushButton#StripBusBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#StripBusMasterBtn:checked { background-color: %4; border-color: %5; color: %3; }"
        "QPushButton#StripMuteBtn:checked { background-color: %6; border-color: %7; color: %3; }"
        "QPushButton#StripAfvBtn:checked { background-color: %8; border-color: %9; color: %3; }"
        "QPushButton#StripFiltersBtn { font-size: 11px; }"
        "QPushButton#StripFiltersBtn[hasFilters=\"true\"] { background-color: %10; border-color: %11; color: %12; }"
    ).arg(t.busActiveBg, t.busActiveBorder, t.onAirFg,
          t.accent, t.accentBorder,
          t.muteActiveBg, t.muteActiveBorder,
          t.afvActiveBg, t.afvActiveBorder)
     .arg(t.accentSubtleBg, t.accentSubtleBorder, t.accentSubtleFg);

    qss += QStringLiteral(
        "QPushButton#StripSoloBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#StripMonitorBtn:checked { background-color: %4; border-color: %5; color: %3; }"
        "QSlider::groove:vertical { width: 6px; background: %6; border: 1px solid %7; border-radius: 3px; }"
        "QSlider::add-page:vertical { background: %8; border-radius: 3px; }"
        "QSlider::handle:vertical { background: %9; border: 1px solid %10; height: 7px; margin: 0 -8px; border-radius: 2px; }"
        "QSlider::handle:vertical:hover { background: %11; }"
    ).arg(t.soloActiveBg, t.soloActiveBorder, t.onAirFg,
          t.monitorActiveBg, t.monitorActiveBorder,
          t.sliderGroove, t.borderDefault, t.accent,
          t.sliderHandle)
     .arg(t.sliderHandleBorder, t.sliderHandleHover);

    setStyleSheet(qss);
}

void ChannelStripWidget::setupUi()
{
    setObjectName(QStringLiteral("MixerChannelStrip"));
    setFixedWidth(kStripWidth);
    setMinimumHeight(kStripMinHeight);
    setMaximumHeight(kStripMaxHeight);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setCursor(Qt::OpenHandCursor);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(3, 5, 3, 5);
    layout->setSpacing(4);

    tagAccentBar_ = new QFrame(this);
    tagAccentBar_->setObjectName(QStringLiteral("StripTagAccent"));
    tagAccentBar_->setFixedHeight(4);
    tagAccentBar_->setCursor(Qt::OpenHandCursor);
    layout->addWidget(tagAccentBar_);

    // Cabeçalho compacto: nome da fonte + botão colapsar/expandir (« / »)
    headerGrid_ = new QGridLayout();
    headerGrid_->setContentsMargins(0, 0, 0, 0);
    headerGrid_->setHorizontalSpacing(2);
    headerGrid_->setVerticalSpacing(2);

    nameLabel_ = new QLabel(info_.label, this);
    nameLabel_->setObjectName(QStringLiteral("StripNameLabel"));
    nameLabel_->setAlignment(Qt::AlignCenter);
    nameLabel_->setMinimumWidth(0);
    nameLabel_->setCursor(Qt::OpenHandCursor);
    nameLabel_->setToolTip(i18n::trFmt("Mixer.DragReorderTip", info_.label));
    nameLabel_->setMaximumHeight(16);

    collapseBtn_ = new QPushButton(QStringLiteral("«"), this);
    collapseBtn_->setObjectName(QStringLiteral("StripCollapseBtn"));
    collapseBtn_->setFixedSize(16, 15);
    collapseBtn_->setCursor(Qt::PointingHandCursor);
    collapseBtn_->setToolTip(i18n::tr("Mixer.CollapseChannelTip"));
    connect(collapseBtn_, &QPushButton::clicked, this, [this]() {
        const bool next = !collapsed_;
        if (busManager_) {
            busManager_->setChannelCollapsed(info_.id, next);
        } else {
            setCollapsed(next);
        }
    });

    headerGrid_->addWidget(nameLabel_, 0, 0);
    headerGrid_->addWidget(collapseBtn_, 0, 1);
    headerGrid_->setColumnStretch(0, 1);
    layout->addLayout(headerGrid_);

    // Botões de roteamento para Buses M, A, B, C, D, E
    busRowWidget_ = new QWidget(this);
    auto *busRow = new QHBoxLayout(busRowWidget_);
    busRow->setContentsMargins(0, 0, 0, 0);
    busRow->setSpacing(1);
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        auto *btn = new QPushButton(AudioBusManager::busShortLabel(bus), busRowWidget_);
        btn->setObjectName(bus == 0 ? QStringLiteral("StripBusMasterBtn")
                                    : QStringLiteral("StripBusBtn"));
        btn->setCheckable(true);
        btn->setFixedSize(15, 17);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(i18n::trFmt("Mixer.SendToBusTip", AudioBusManager::busFullLabel(bus)));
        connect(btn, &QPushButton::toggled, this, [this, bus, btn](bool checked) {
            if (!busManager_) {
                return;
            }
            if (!busManager_->isBusAllowedByLicense(bus)) {
                const QSignalBlocker blocker(btn);
                btn->setChecked(false);
                LicenseDialog::showForFeature(
                    this, obs_inputswitcher::i18n::tr("License.ProLock.AudioBuses"));
                return;
            }
            busManager_->setChannelBusEnabled(info_.id, bus, checked);
        });
        busButtons_[static_cast<size_t>(bus)] = btn;
        busRow->addWidget(btn);
    }
    layout->addWidget(busRowWidget_);

    busSummaryLabel_ = new QLabel(QStringLiteral("M"), this);
    busSummaryLabel_->setObjectName(QStringLiteral("StripBusSummary"));
    busSummaryLabel_->setAlignment(Qt::AlignCenter);
    busSummaryLabel_->setMinimumWidth(0);
    busSummaryLabel_->setFixedHeight(14);
    busSummaryLabel_->hide();
    layout->addWidget(busSummaryLabel_);

    // Fader vertical + VU Meter estéreo
    auto *faderRow = new QHBoxLayout();
    faderRow->setContentsMargins(2, 2, 2, 2);
    faderRow->setSpacing(5);

    faderSlider_ = new QSlider(Qt::Vertical, this);
    faderSlider_->setRange(0, 1000);
    faderSlider_->setValue(1000);
    faderSlider_->setFixedWidth(26);
    faderSlider_->setMinimumHeight(kFaderMinHeight);
    faderSlider_->setMaximumHeight(kFaderMaxHeight);
    faderSlider_->setCursor(Qt::PointingHandCursor);
    faderSlider_->setToolTip(i18n::tr("Mixer.ChannelVolumeTip"));
    connect(faderSlider_, &QSlider::valueChanged, this, [this](int val) {
        if (updatingFromObs_) {
            return;
        }
        const float def = static_cast<float>(val) / 1000.0f;
        const float linear = deflectionToLinear(def);
        updateVolumeLabel(linear);
        if (busManager_) {
            busManager_->setChannelFaderDeflection(info_.id, def);
        }
    });
    faderRow->addWidget(faderSlider_, 1, Qt::AlignHCenter);

    vuMeter_ = new AudioVuMeterWidget(info_.audioWeak, this);
    vuMeter_->setAuxiliarySource(info_.auxAudioWeak);
    vuMeter_->setShowScale(true);
    vuMeter_->setHasAudio(true);
    vuMeter_->setToolTip(i18n::tr("Mixer.ChannelVuTip"));
    faderRow->addWidget(vuMeter_, 0, Qt::AlignHCenter);

    layout->addLayout(faderRow, 1);

    peakDbLabel_ = new QLabel(QStringLiteral("VU: -∞"), this);
    peakDbLabel_->setObjectName(QStringLiteral("StripPeakLabel"));
    peakDbLabel_->setAlignment(Qt::AlignCenter);
    peakDbLabel_->setToolTip(i18n::tr("Mixer.ChannelPeakTip"));
    updatePeakReadoutLabel(peakDbLabel_, -100.0f, lastPeakTier_);
    connect(vuMeter_, &AudioVuMeterWidget::peakDbChanged, this, [this](float db) {
        updatePeakReadoutLabel(peakDbLabel_, db, lastPeakTier_, vuMeter_ && vuMeter_->isPreFaderMode());
    });
    layout->addWidget(peakDbLabel_);

    // Leitura dB do fader
    dbLabel_ = new QLabel(QStringLiteral("0.0 dB"), this);
    dbLabel_->setObjectName(QStringLiteral("StripDbLabel"));
    dbLabel_->setAlignment(Qt::AlignCenter);
    layout->addWidget(dbLabel_);

    // Mute + Filtros de Áudio (engrenagem)
    muteRowWidget_ = new QWidget(this);
    auto *muteRow = new QHBoxLayout(muteRowWidget_);
    muteRow->setContentsMargins(0, 0, 0, 0);
    muteRow->setSpacing(2);

    muteBtn_ = new QPushButton(i18n::tr("Card.Mute"), muteRowWidget_);
    muteBtn_->setObjectName(QStringLiteral("StripMuteBtn"));
    muteBtn_->setCheckable(true);
    muteBtn_->setFixedHeight(20);
    muteBtn_->setMinimumWidth(0);
    muteBtn_->setCursor(Qt::PointingHandCursor);
    muteBtn_->setToolTip(i18n::tr("Mixer.MuteTip"));
    connect(muteBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (updatingFromObs_) {
            return;
        }
        OBSSourceAutoRelease src = OBSGetStrongRef(info_.audioWeak);
        if (src) {
            obs_source_set_muted(src, checked);
        }
        if (info_.auxAudioWeak) {
            if (OBSSourceAutoRelease auxSrc = OBSGetStrongRef(info_.auxAudioWeak)) {
                obs_source_set_muted(auxSrc, checked);
            }
        }
    });
    muteRow->addWidget(muteBtn_, 1);

    filtersBtn_ = new QPushButton(QStringLiteral("⚙"), muteRowWidget_);
    filtersBtn_->setObjectName(QStringLiteral("StripFiltersBtn"));
    filtersBtn_->setProperty("hasFilters", false);
    filtersBtn_->setFixedSize(22, 20);
    filtersBtn_->setCursor(Qt::PointingHandCursor);
    filtersBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    filtersBtn_->setToolTip(i18n::tr("Mixer.ChannelFiltersTip"));
    connect(filtersBtn_, &QPushButton::clicked, this, [this]() {
        openGearContextMenu();
    });
    connect(filtersBtn_, &QWidget::customContextMenuRequested, this, [this](const QPoint &) {
        openGearContextMenu();
    });
    muteRow->addWidget(filtersBtn_, 0);

    layout->addWidget(muteRowWidget_);

    // Linha inferior: AFV + Solo (S) + Monitor (MON)
    bottomRowWidget_ = new QWidget(this);
    auto *bottomRow = new QHBoxLayout(bottomRowWidget_);
    bottomRow->setContentsMargins(0, 0, 0, 0);
    bottomRow->setSpacing(2);

    afvBtn_ = new QPushButton(i18n::tr("Card.Afv"), bottomRowWidget_);
    afvBtn_->setObjectName(QStringLiteral("StripAfvBtn"));
    afvBtn_->setCheckable(true);
    afvBtn_->setFixedHeight(19);
    afvBtn_->setEnabled(!info_.isGlobal);
    afvBtn_->setCursor(Qt::PointingHandCursor);
    afvBtn_->setToolTip(info_.isGlobal
        ? i18n::tr("Mixer.AfvUnavailableGlobalTip")
        : i18n::tr("Mixer.AfvTip"));
    connect(afvBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (busManager_) {
            busManager_->setChannelAfv(info_.id, checked);
        }
    });
    bottomRow->addWidget(afvBtn_, 3);

    soloBtn_ = new QPushButton(QStringLiteral("S"), bottomRowWidget_);
    soloBtn_->setObjectName(QStringLiteral("StripSoloBtn"));
    soloBtn_->setCheckable(true);
    soloBtn_->setFixedHeight(19);
    soloBtn_->setCursor(Qt::PointingHandCursor);
    soloBtn_->setToolTip(i18n::tr("Mixer.SoloTip"));
    connect(soloBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (busManager_) {
            busManager_->setChannelSolo(info_.id, checked);
        }
    });
    bottomRow->addWidget(soloBtn_, 2);

    monitorBtn_ = new QPushButton(QStringLiteral("MON"), bottomRowWidget_);
    monitorBtn_->setObjectName(QStringLiteral("StripMonitorBtn"));
    monitorBtn_->setCheckable(true);
    monitorBtn_->setFixedHeight(19);
    monitorBtn_->setCursor(Qt::PointingHandCursor);
    monitorBtn_->setToolTip(i18n::tr("Mixer.MonitorTip"));
    connect(monitorBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (busManager_) {
            busManager_->setChannelMonitor(info_.id, checked);
        }
    });
    bottomRow->addWidget(monitorBtn_, 3);

    layout->addWidget(bottomRowWidget_);

    if (busManager_) {
        connect(busManager_, &AudioBusManager::soloStateChanged, this, [this](bool anySolo) {
            const bool pflVu = info_.monitorEnabled && !anySolo;
            if (vuMeter_) {
                vuMeter_->setPreFaderMode(pflVu);
                updatePeakReadoutLabel(peakDbLabel_, vuMeter_->currentPeakDb(), lastPeakTier_, pflVu);
            }
        });
    }
}

void ChannelStripWidget::setTagColor(const QString &hexColor)
{
    const QString cleaned = hexColor.trimmed();
    if (tagColorInitialized_ && tagColor_.compare(cleaned, Qt::CaseInsensitive) == 0) {
        return;
    }
    tagColorInitialized_ = true;
    tagColor_ = cleaned;
    applyTheme();
}

void ChannelStripWidget::setCollapsed(bool collapsed)
{
    if (collapsedInitialized_ && collapsed_ == collapsed) {
        return;
    }
    collapsedInitialized_ = true;
    collapsed_ = collapsed;
    setFixedWidth(collapsed_ ? kCollapsedStripWidth : kStripWidth);

    if (headerGrid_ && nameLabel_ && collapseBtn_) {
        headerGrid_->removeWidget(nameLabel_);
        headerGrid_->removeWidget(collapseBtn_);
        if (collapsed_) {
            collapseBtn_->setFixedSize(26, 14);
            headerGrid_->addWidget(collapseBtn_, 0, 0, 1, 2, Qt::AlignCenter);
            headerGrid_->addWidget(nameLabel_, 1, 0, 1, 2);
        } else {
            collapseBtn_->setFixedSize(16, 15);
            headerGrid_->addWidget(nameLabel_, 0, 0);
            headerGrid_->addWidget(collapseBtn_, 0, 1);
        }
    }

    if (collapseBtn_) {
        collapseBtn_->setText(collapsed_ ? QStringLiteral("»") : QStringLiteral("«"));
        collapseBtn_->setToolTip(collapsed_
            ? i18n::trFmt("Mixer.ExpandChannelTip", info_.label)
            : i18n::tr("Mixer.CollapseChannelTip"));
    }
    if (busRowWidget_) {
        busRowWidget_->setVisible(!collapsed_);
    }
    if (busSummaryLabel_) {
        busSummaryLabel_->setVisible(collapsed_);
    }
    if (faderSlider_) {
        faderSlider_->setVisible(!collapsed_);
    }
    if (vuMeter_) {
        vuMeter_->setShowScale(!collapsed_);
    }
    if (peakDbLabel_) {
        peakDbLabel_->setVisible(!collapsed_);
    }
    if (dbLabel_) {
        dbLabel_->setVisible(!collapsed_);
    }
    if (bottomRowWidget_) {
        bottomRowWidget_->setVisible(!collapsed_);
    }
    if (muteBtn_) {
        muteBtn_->setText(collapsed_ ? QStringLiteral("M") : i18n::tr("Card.Mute"));
    }
    if (filtersBtn_) {
        filtersBtn_->setVisible(!collapsed_);
    }
    if (nameLabel_) {
        const int maxTextW = collapsed_ ? (kCollapsedStripWidth - 8) : (kStripWidth - 26);
        const QFontMetrics fm(nameLabel_->font());
        nameLabel_->setText(fm.elidedText(info_.label, Qt::ElideRight, maxTextW));
    }
}

void ChannelStripWidget::syncFromManager(const AudioChannelInfo &info)
{
    info_ = info;

    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        QPushButton *btn = busButtons_[static_cast<size_t>(bus)];
        if (!btn) {
            continue;
        }
        const bool allowed = !busManager_ || busManager_->isBusAllowedByLicense(bus);
        const QSignalBlocker blocker(btn);
        btn->setChecked(allowed && (info_.desiredBusMask & (1u << bus)) != 0);
        btn->setText(allowed ? AudioBusManager::busShortLabel(bus)
                             : QStringLiteral("%1★").arg(AudioBusManager::busShortLabel(bus)));
        btn->setToolTip(allowed
                            ? i18n::trFmt("Mixer.SendToBusTip", AudioBusManager::busFullLabel(bus))
                            : i18n::tr("License.ProLock.AudioBuses"));
    }

    if (busSummaryLabel_) {
        QStringList activeBuses;
        for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
            if ((info_.desiredBusMask & (1u << bus)) != 0) {
                activeBuses.push_back(AudioBusManager::busShortLabel(bus));
            }
        }
        QString summary = activeBuses.isEmpty() ? QStringLiteral("-") : activeBuses.join(QString());
        if (info_.afvEnabled) {
            summary += QStringLiteral("•A");
        }
        busSummaryLabel_->setText(summary);
        const QString busList = activeBuses.isEmpty()
            ? i18n::tr("Common.None")
            : activeBuses.join(QStringLiteral(", "));
        busSummaryLabel_->setToolTip(
            info_.afvEnabled
                ? i18n::trFmt("Mixer.ChannelBusesAfvTip", info_.label, busList)
                : i18n::trFmt("Mixer.ChannelBusesTip", info_.label, busList));
    }

    if (afvBtn_) {
        const QSignalBlocker blocker(afvBtn_);
        afvBtn_->setEnabled(!info_.isGlobal);
        afvBtn_->setChecked(info_.afvEnabled);
    }

    if (soloBtn_) {
        const QSignalBlocker blocker(soloBtn_);
        soloBtn_->setChecked(info_.soloEnabled);
    }

    if (monitorBtn_) {
        const QSignalBlocker blocker(monitorBtn_);
        monitorBtn_->setChecked(info_.monitorEnabled);
    }

    const bool pflVu = info_.monitorEnabled && !(busManager_ && busManager_->hasAnySolo());
    if (vuMeter_) {
        vuMeter_->setAuxiliarySource(info_.auxAudioWeak);
        vuMeter_->setPreFaderMode(pflVu);
        updatePeakReadoutLabel(peakDbLabel_, vuMeter_->currentPeakDb(), lastPeakTier_, pflVu);
    }

    if (busManager_) {
        applyLinearVolumeToSlider(busManager_->channelBaseVolume(info_.id));
    }

    if (nameLabel_) {
        nameLabel_->setToolTip(i18n::trFmt("Mixer.DragReorderTip", info_.label));
        const int maxTextW = collapsed_ ? (kCollapsedStripWidth - 8) : (kStripWidth - 26);
        const QFontMetrics fm(nameLabel_->font());
        nameLabel_->setText(fm.elidedText(info_.label, Qt::ElideRight, maxTextW));
    }

    refreshFilterButtonState();
    setCollapsed(info_.collapsed);
}

void ChannelStripWidget::applyLinearVolumeToSlider(float linearVol)
{
    if (!faderSlider_) {
        return;
    }
    updatingFromObs_ = true;
    const int sliderVal = std::clamp(qRound(linearToDeflection(linearVol) * 1000.0f), 0, 1000);
    if (faderSlider_->value() != sliderVal) {
        const QSignalBlocker blocker(faderSlider_);
        faderSlider_->setValue(sliderVal);
    }
    updateVolumeLabel(linearVol);
    updatingFromObs_ = false;
}

void ChannelStripWidget::updateVolumeLabel(float linearVol)
{
    if (dbLabel_) {
        dbLabel_->setText(formatDbShort(linearGainToDb(linearVol)));
    }
}

void ChannelStripWidget::onObsVolumeChanged(void *param, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("ChannelStripWidget::onObsVolumeChanged", [&]() {
        auto *self = static_cast<ChannelStripWidget *>(param);
        if (!self || !cd) {
            return;
        }
        if (self->busManager_ && self->busManager_->isApplyingBusVolume()) {
            return;
        }
        const float vol = obs_inputswitcher::safeFiniteClamp(
            static_cast<float>(calldata_float(cd, "volume")), 0.0f, 100.0f, 0.0f);
        QPointer<ChannelStripWidget> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, vol]() {
                if (guard) {
                    guard->onExternalVolumeChanged(vol);
                }
            },
            Qt::QueuedConnection);
    });
}

void ChannelStripWidget::onExternalVolumeChanged(float linearVol)
{
    if (!busManager_) {
        return;
    }
    busManager_->notifyChannelUserVolumeEdited(info_.id, linearVol);
    applyLinearVolumeToSlider(busManager_->channelBaseVolume(info_.id));
}

void ChannelStripWidget::onObsMuteChanged(void *param, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("ChannelStripWidget::onObsMuteChanged", [&]() {
        auto *self = static_cast<ChannelStripWidget *>(param);
        if (!self || !cd) {
            return;
        }
        const bool muted = calldata_bool(cd, "muted");
        QPointer<ChannelStripWidget> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, muted]() {
                if (guard) {
                    guard->onMuteSignalFromObs(muted);
                }
            },
            Qt::QueuedConnection);
    });
}

void ChannelStripWidget::onMuteSignalFromObs(bool muted)
{
    updatingFromObs_ = true;
    if (muteBtn_) {
        const QSignalBlocker blocker(muteBtn_);
        muteBtn_->setChecked(muted);
    }
    if (vuMeter_) {
        vuMeter_->setMuted(muted);
    }
    updatingFromObs_ = false;
    if (busManager_) {
        QMetaObject::invokeMethod(busManager_, &AudioBusManager::updateAudioStates, Qt::QueuedConnection);
    }
}

void ChannelStripWidget::onObsFiltersChanged(void *param, calldata_t *)
{
    obs_inputswitcher::safeInvoke("ChannelStripWidget::onObsFiltersChanged", [&]() {
        auto *self = static_cast<ChannelStripWidget *>(param);
        if (!self) {
            return;
        }
        QPointer<ChannelStripWidget> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (guard) {
                    guard->refreshFilterButtonState();
                }
            },
            Qt::QueuedConnection);
    });
}

void ChannelStripWidget::refreshFilterButtonState()
{
    if (!filtersBtn_) {
        return;
    }
    size_t filterCount = 0;
    OBSSourceAutoRelease src = OBSGetStrongRef(info_.audioWeak);
    if (src) {
        filterCount = obs_source_filter_count(src);
    }
    const bool hasFilters = (filterCount > 0);
    if (filtersBtn_->property("hasFilters").toBool() != hasFilters) {
        filtersBtn_->setProperty("hasFilters", hasFilters);
        ThemeStyle::repolish(filtersBtn_);
    }
    filtersBtn_->setToolTip(hasFilters
                                ? i18n::trFmt("Mixer.ChannelFiltersCountTip", filterCount)
                                : i18n::tr("Mixer.ChannelFiltersTip"));
}

void ChannelStripWidget::mousePressEvent(QMouseEvent *event)
{
    if (event && event->button() == Qt::LeftButton) {
        leftPressed_ = true;
        dragging_ = false;
        dragStartGlobalPos_ = event->globalPosition().toPoint();
        event->accept();
        return;
    }
    QFrame::mousePressEvent(event);
}

void ChannelStripWidget::mouseMoveEvent(QMouseEvent *event)
{
    if (leftPressed_ && event && (event->buttons() & Qt::LeftButton)) {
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

void ChannelStripWidget::mouseReleaseEvent(QMouseEvent *event)
{
    if (event && event->button() == Qt::LeftButton && leftPressed_) {
        const bool wasDragging = dragging_;
        leftPressed_ = false;
        dragging_ = false;
        setCursor(Qt::OpenHandCursor);
        if (wasDragging) {
            emit dragFinished(this, event->globalPosition().toPoint());
        }
        event->accept();
        return;
    }
    QFrame::mouseReleaseEvent(event);
}

// ============================================================================
// BusMasterStripWidget
// ============================================================================

BusMasterStripWidget::BusMasterStripWidget(int busIdx,
                                           AudioBusManager *busManager,
                                           QWidget *parent)
    : QFrame(parent),
      busIdx_(busIdx),
      busManager_(busManager)
{
    setObjectName(QStringLiteral("BusMasterStrip"));
    setFixedWidth(kBusStripWidth);
    setMinimumHeight(kStripMinHeight);
    setMaximumHeight(kStripMaxHeight);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);

    const bool isMaster = (busIdx_ == 0);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 5, 4, 5);
    layout->setSpacing(3);

    auto *busAccentBar = new QFrame(this);
    busAccentBar->setObjectName(QStringLiteral("BusTagAccent"));
    busAccentBar->setFixedHeight(4);
    layout->addWidget(busAccentBar);

    collapseBtn_ = new QPushButton(QStringLiteral("«"), this);
    collapseBtn_->setObjectName(QStringLiteral("BusCollapseBtn"));
    collapseBtn_->setFixedHeight(14);
    collapseBtn_->setMinimumWidth(0);
    collapseBtn_->setCursor(Qt::PointingHandCursor);
    collapseBtn_->setToolTip(i18n::trFmt("Mixer.CollapseBusTip", AudioBusManager::busFullLabel(busIdx_)));
    connect(collapseBtn_, &QPushButton::clicked, this, [this]() {
        const bool next = !collapsed_;
        if (busManager_) {
            busManager_->setBusCollapsed(busIdx_, next);
        } else {
            setCollapsed(next);
        }
    });
    layout->addWidget(collapseBtn_);

    titleLabel_ = new QLabel(AudioBusManager::busShortLabel(busIdx_), this);
    titleLabel_->setObjectName(isMaster ? QStringLiteral("BusTitleMaster") : QStringLiteral("BusTitleAux"));
    titleLabel_->setAlignment(Qt::AlignCenter);
    titleLabel_->setFixedHeight(19);
    titleLabel_->setMinimumWidth(0);
    titleLabel_->setToolTip(AudioBusManager::busFullLabel(busIdx_));
    layout->addWidget(titleLabel_);

    trackLabel_ = new QLabel(i18n::trFmt("AudioBus.TrackN", busIdx_ + 1), this);
    trackLabel_->setObjectName(QStringLiteral("BusTrackLabel"));
    trackLabel_->setAlignment(Qt::AlignCenter);
    layout->addWidget(trackLabel_);

    // Roteamento -> M para Buses A..D; indicador PGM para Master M
    if (!isMaster) {
        routeMasterBtn_ = new QPushButton(QStringLiteral("→M"), this);
        routeMasterBtn_->setObjectName(QStringLiteral("BusRouteMasterBtn"));
        routeMasterBtn_->setCheckable(true);
        routeMasterBtn_->setFixedHeight(17);
        routeMasterBtn_->setCursor(Qt::PointingHandCursor);
        routeMasterBtn_->setToolTip(i18n::trFmt("Mixer.BusRouteMasterTip", AudioBusManager::busShortLabel(busIdx_)));
        connect(routeMasterBtn_, &QPushButton::toggled, this, [this](bool checked) {
            if (!syncingUi_ && busManager_) {
                busManager_->setBusRouteToMaster(busIdx_, checked);
            }
        });
        routeWidget_ = routeMasterBtn_;
        layout->addWidget(routeMasterBtn_);
    } else {
        auto *pgmBadge = new QLabel(QStringLiteral("PGM"), this);
        pgmBadge->setObjectName(QStringLiteral("BusPgmBadge"));
        pgmBadge->setAlignment(Qt::AlignCenter);
        pgmBadge->setFixedHeight(17);
        routeWidget_ = pgmBadge;
        layout->addWidget(pgmBadge);
    }

    // Fader vertical + VU Meter lado a lado
    auto *faderRow = new QHBoxLayout();
    faderRow->setContentsMargins(2, 2, 2, 2);
    faderRow->setSpacing(5);

    faderSlider_ = new QSlider(Qt::Vertical, this);
    faderSlider_->setRange(0, 1000);
    faderSlider_->setValue(1000);
    faderSlider_->setFixedWidth(24);
    faderSlider_->setMinimumHeight(kFaderMinHeight);
    faderSlider_->setMaximumHeight(kFaderMaxHeight);
    faderSlider_->setCursor(Qt::PointingHandCursor);
    faderSlider_->setToolTip(i18n::trFmt("Mixer.BusGainTip", AudioBusManager::busShortLabel(busIdx_)));
    connect(faderSlider_, &QSlider::valueChanged, this, [this](int val) {
        const float def = static_cast<float>(val) / 1000.0f;
        updateDbLabel(def);
        if (!syncingUi_ && busManager_) {
            busManager_->setBusFaderDeflection(busIdx_, def);
        }
    });
    faderRow->addWidget(faderSlider_, 1, Qt::AlignHCenter);

    vuMeter_ = new AudioVuMeterWidget(this);
    vuMeter_->setExternalMode(true);
    vuMeter_->setShowScale(true);
    vuMeter_->setToolTip(i18n::trFmt("Mixer.BusVuTip", AudioBusManager::busFullLabel(busIdx_), busIdx_ + 1));
    faderRow->addWidget(vuMeter_, 0, Qt::AlignHCenter);

    layout->addLayout(faderRow, 1);

    peakDbLabel_ = new QLabel(QStringLiteral("VU: -∞"), this);
    peakDbLabel_->setObjectName(QStringLiteral("BusPeakLabel"));
    peakDbLabel_->setAlignment(Qt::AlignCenter);
    peakDbLabel_->setToolTip(i18n::tr("Mixer.BusPeakTip"));
    updatePeakReadoutLabel(peakDbLabel_, -100.0f, lastPeakTier_);
    connect(vuMeter_, &AudioVuMeterWidget::peakDbChanged, this, [this](float db) {
        updatePeakReadoutLabel(peakDbLabel_, db, lastPeakTier_, vuMeter_ && vuMeter_->isPreFaderMode());
    });
    layout->addWidget(peakDbLabel_);

    dbLabel_ = new QLabel(QStringLiteral("0.0 dB"), this);
    dbLabel_->setObjectName(QStringLiteral("BusDbLabel"));
    dbLabel_->setAlignment(Qt::AlignCenter);
    layout->addWidget(dbLabel_);

    auto *muteRow = new QHBoxLayout();
    muteRow->setContentsMargins(0, 0, 0, 0);
    muteRow->setSpacing(2);

    muteBtn_ = new QPushButton(i18n::tr("Card.Mute"), this);
    muteBtn_->setObjectName(QStringLiteral("BusMuteBtn"));
    muteBtn_->setCheckable(true);
    muteBtn_->setFixedHeight(19);
    muteBtn_->setMinimumWidth(0);
    muteBtn_->setCursor(Qt::PointingHandCursor);
    muteBtn_->setToolTip(i18n::trFmt("Mixer.BusMuteTip", AudioBusManager::busShortLabel(busIdx_)));
    connect(muteBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (!syncingUi_ && busManager_) {
            busManager_->setBusMuted(busIdx_, checked);
        }
    });
    muteRow->addWidget(muteBtn_, 1);

    filtersBtn_ = new QPushButton(QStringLiteral("⚙"), this);
    filtersBtn_->setObjectName(QStringLiteral("BusFiltersBtn"));
    filtersBtn_->setProperty("hasFilters", false);
    filtersBtn_->setFixedSize(20, 19);
    filtersBtn_->setCursor(Qt::PointingHandCursor);
    filtersBtn_->setContextMenuPolicy(Qt::CustomContextMenu);
    filtersBtn_->setToolTip(i18n::trFmt("Mixer.BusFiltersTip", AudioBusManager::busFullLabel(busIdx_)));
    connect(filtersBtn_, &QPushButton::clicked, this, [this]() {
        openGearContextMenu();
    });
    connect(filtersBtn_, &QWidget::customContextMenuRequested, this, [this](const QPoint &) {
        openGearContextMenu();
    });
    muteRow->addWidget(filtersBtn_, 0);

    layout->addLayout(muteRow);

    // Linha inferior: Solo (S) + Monitor (MON)
    bottomRowWidget_ = new QWidget(this);
    auto *bottomRow = new QHBoxLayout(bottomRowWidget_);
    bottomRow->setContentsMargins(0, 0, 0, 0);
    bottomRow->setSpacing(2);

    soloBtn_ = new QPushButton(QStringLiteral("S"), bottomRowWidget_);
    soloBtn_->setObjectName(QStringLiteral("BusSoloBtn"));
    soloBtn_->setCheckable(true);
    soloBtn_->setFixedHeight(19);
    soloBtn_->setCursor(Qt::PointingHandCursor);
    soloBtn_->setToolTip(isMaster
        ? i18n::tr("Mixer.MasterSoloTip")
        : i18n::trFmt("Mixer.BusSoloTip", AudioBusManager::busShortLabel(busIdx_)));
    connect(soloBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (!syncingUi_ && busManager_) {
            busManager_->setBusSolo(busIdx_, checked);
        }
    });
    bottomRow->addWidget(soloBtn_, 2);

    monitorBtn_ = new QPushButton(QStringLiteral("MON"), bottomRowWidget_);
    monitorBtn_->setObjectName(QStringLiteral("BusMonitorBtn"));
    monitorBtn_->setCheckable(true);
    monitorBtn_->setFixedHeight(19);
    monitorBtn_->setCursor(Qt::PointingHandCursor);
    monitorBtn_->setToolTip(isMaster
        ? i18n::tr("Mixer.MasterMonitorTip")
        : i18n::trFmt("Mixer.BusMonitorTip", AudioBusManager::busShortLabel(busIdx_)));
    connect(monitorBtn_, &QPushButton::toggled, this, [this](bool checked) {
        if (!syncingUi_ && busManager_) {
            busManager_->setBusMonitor(busIdx_, checked);
        }
    });
    bottomRow->addWidget(monitorBtn_, 3);

    layout->addWidget(bottomRowWidget_);

    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    if (busManager_) {
        syncFromState(busManager_->busState(busIdx_));
    }
}

void BusMasterStripWidget::changeEvent(QEvent *event)
{
    QFrame::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void BusMasterStripWidget::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const bool isMaster = (busIdx_ == 0);
    const QString fillColor = isMaster ? t.accent : t.busActiveBg;

    QString qss;
    qss.reserve(2200);
    qss += QStringLiteral(
        "QFrame#BusMasterStrip { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
        "QFrame#BusTagAccent { background-color: %13; border: none; border-radius: 2px; }"
        "QLabel#BusTitleMaster { background-color: %3; border: 1px solid %4; color: %5; font-weight: bold; font-size: 11px; border-radius: 3px; }"
        "QLabel#BusTitleAux { background-color: %6; border: 1px solid %7; color: %8; font-weight: bold; font-size: 11px; border-radius: 3px; }"
        "QLabel#BusTrackLabel { color: %9; font-size: 9px; background: transparent; }"
        "QLabel#BusPgmBadge { color: %10; font-size: 9px; font-weight: bold; border: 1px solid %11; border-radius: 3px; background: %12; }"
    ).arg(t.bgSurface, t.borderSubtle, t.accent, t.accentBorder, t.accentText,
          t.bgSurfaceRaised, t.borderStrong, t.textPrimary, t.textMuted)
     .arg(t.accentSubtleFg, t.accentSubtleBorder, t.accentSubtleBg, isMaster ? t.accent : t.borderStrong);

    qss += QStringLiteral(
        "QLabel#BusDbLabel { color: %1; font-family: monospace; font-size: 9px; background: transparent; }"
        "QLabel#BusPeakLabel { font-family: monospace; font-size: 9px; font-weight: bold; background: transparent; color: %2; }"
        "QLabel#BusPeakLabel[peakTier=\"nominal\"] { color: %3; }"
        "QLabel#BusPeakLabel[peakTier=\"warn\"] { color: %4; }"
        "QLabel#BusPeakLabel[peakTier=\"clip\"] { color: %5; }"
        "QPushButton { background-color: %6; color: %7; border: 1px solid %8; border-radius: 3px; font-size: 9px; font-weight: bold; padding: 0px; }"
        "QPushButton:hover { background-color: %9; color: %10; }"
        "QPushButton#BusCollapseBtn { background-color: %6; color: %1; border: 1px solid %8; border-radius: 3px; font-size: 9px; font-weight: bold; padding: 0px; }"
    ).arg(t.textMuted, t.vuReadoutSilent, t.vuReadoutNominal, t.vuReadoutWarn, t.vuReadoutClip,
          t.bgButton, t.textSecondary, t.borderDefault, t.bgButtonHover)
     .arg(t.textPrimary);

    qss += QStringLiteral(
        "QPushButton#BusRouteMasterBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#BusMuteBtn:checked { background-color: %4; border-color: %5; color: %3; }"
        "QPushButton#BusSoloBtn:checked { background-color: %6; border-color: %7; color: %3; }"
        "QPushButton#BusMonitorBtn:checked { background-color: %8; border-color: %9; color: %3; }"
        "QPushButton#BusFiltersBtn { font-size: 10px; }"
        "QPushButton#BusFiltersBtn[hasFilters=\"true\"] { background-color: %10; border-color: %11; color: %12; }"
    ).arg(t.accent, t.accentBorder, t.onAirFg,
          t.muteActiveBg, t.muteActiveBorder,
          t.soloActiveBg, t.soloActiveBorder,
          t.monitorActiveBg, t.monitorActiveBorder)
     .arg(t.accentSubtleBg, t.accentSubtleBorder, t.accentSubtleFg);

    qss += QStringLiteral(
        "QSlider::groove:vertical { width: 6px; background: %1; border: 1px solid %2; border-radius: 3px; }"
        "QSlider::add-page:vertical { background: %3; border-radius: 3px; }"
        "QSlider::handle:vertical { background: %4; border: 1px solid %5; height: 7px; margin: 0 -7px; border-radius: 2px; }"
        "QSlider::handle:vertical:hover { background: %6; }"
    ).arg(t.sliderGroove, t.borderDefault, fillColor, t.sliderHandle, t.sliderHandleBorder, t.sliderHandleHover);

    setStyleSheet(qss);
}

void BusMasterStripWidget::setCollapsed(bool collapsed)
{
    if (collapsedInitialized_ && collapsed_ == collapsed) {
        return;
    }
    collapsedInitialized_ = true;
    collapsed_ = collapsed;
    setFixedWidth(collapsed_ ? kCollapsedBusStripWidth : kBusStripWidth);

    if (collapseBtn_) {
        collapseBtn_->setText(collapsed_ ? QStringLiteral("»") : QStringLiteral("«"));
        collapseBtn_->setToolTip(collapsed_
            ? i18n::trFmt("Mixer.ExpandBusTip", AudioBusManager::busFullLabel(busIdx_))
            : i18n::trFmt("Mixer.CollapseBusTip", AudioBusManager::busFullLabel(busIdx_)));
    }
    if (trackLabel_) {
        trackLabel_->setVisible(!collapsed_);
    }
    if (routeWidget_) {
        routeWidget_->setVisible(!collapsed_);
    }
    if (faderSlider_) {
        faderSlider_->setVisible(!collapsed_);
    }
    if (vuMeter_) {
        vuMeter_->setShowScale(!collapsed_);
    }
    if (peakDbLabel_) {
        peakDbLabel_->setVisible(!collapsed_);
    }
    if (dbLabel_) {
        dbLabel_->setVisible(!collapsed_);
    }
    if (bottomRowWidget_) {
        bottomRowWidget_->setVisible(!collapsed_);
    }
    if (muteBtn_) {
        muteBtn_->setText(collapsed_ ? QStringLiteral("M") : i18n::tr("Card.Mute"));
    }
    if (filtersBtn_) {
        filtersBtn_->setVisible(!collapsed_);
    }
}

void BusMasterStripWidget::tickMeter(float peakL, float peakR)
{
    if (vuMeter_) {
        vuMeter_->setExternalLevels(peakL, peakR);
    }
}

void BusMasterStripWidget::syncFromState(const AudioBusState &state)
{
    syncingUi_ = true;
    const bool busAllowed = !busManager_ || busManager_->isBusAllowedByLicense(busIdx_);

    if (titleLabel_) {
        titleLabel_->setText(busAllowed
                                 ? AudioBusManager::busShortLabel(busIdx_)
                                 : QStringLiteral("%1 ★").arg(AudioBusManager::busShortLabel(busIdx_)));
        titleLabel_->setToolTip(busAllowed ? AudioBusManager::busFullLabel(busIdx_)
                                           : i18n::tr("License.ProLock.AudioBuses"));
    }
    if (routeMasterBtn_) {
        routeMasterBtn_->setEnabled(busAllowed);
        const QSignalBlocker blocker(routeMasterBtn_);
        routeMasterBtn_->setChecked(busAllowed && state.routeToMaster);
    }

    if (faderSlider_) {
        faderSlider_->setEnabled(busAllowed);
        const int targetVal = std::clamp(qRound(state.faderDeflection * 1000.0f), 0, 1000);
        if (faderSlider_->value() != targetVal) {
            const QSignalBlocker blocker(faderSlider_);
            faderSlider_->setValue(targetVal);
        }
    }
    updateDbLabel(state.faderDeflection);

    if (muteBtn_) {
        muteBtn_->setEnabled(busAllowed);
        const QSignalBlocker blocker(muteBtn_);
        muteBtn_->setChecked(!busAllowed || state.muted);
    }
    if (filtersBtn_) {
        filtersBtn_->setEnabled(busAllowed);
        const bool hasActiveFilters = busAllowed && state.activeFilterCount > 0;
        if (filtersBtn_->property("hasFilters").toBool() != hasActiveFilters) {
            filtersBtn_->setProperty("hasFilters", hasActiveFilters);
            ThemeStyle::repolish(filtersBtn_);
        }
        if (!busAllowed) {
            filtersBtn_->setToolTip(i18n::tr("License.ProLock.AudioBuses"));
        } else if (state.filterCount > 0) {
            filtersBtn_->setToolTip(i18n::trFmt("Mixer.BusFiltersCountTip",
                                                AudioBusManager::busFullLabel(busIdx_),
                                                state.activeFilterCount,
                                                state.filterCount));
        } else {
            filtersBtn_->setToolTip(i18n::trFmt("Mixer.BusFiltersTip",
                                                AudioBusManager::busFullLabel(busIdx_)));
        }
    }
    if (soloBtn_) {
        soloBtn_->setEnabled(busAllowed);
        const QSignalBlocker blocker(soloBtn_);
        soloBtn_->setChecked(busAllowed && state.soloEnabled);
    }
    if (monitorBtn_) {
        monitorBtn_->setEnabled(busAllowed);
        const QSignalBlocker blocker(monitorBtn_);
        monitorBtn_->setChecked(busAllowed && state.monitorEnabled);
    }
    const bool pflVu = state.monitorEnabled && !(busManager_ && busManager_->hasAnySolo());
    if (vuMeter_) {
        vuMeter_->setMuted(state.muted && !pflVu);
        vuMeter_->setPreFaderMode(pflVu);
        updatePeakReadoutLabel(peakDbLabel_, vuMeter_->currentPeakDb(), lastPeakTier_, pflVu);
    }

    setCollapsed(state.collapsed);

    syncingUi_ = false;
}

void BusMasterStripWidget::updateDbLabel(float deflection)
{
    if (dbLabel_) {
        dbLabel_->setText(formatDbShort(linearGainToDb(deflectionToLinear(deflection))));
    }
}

void ChannelStripWidget::openGearContextMenu()
{
    OBSSourceAutoRelease src = OBSGetStrongRef(info_.audioWeak);
    if (!src) {
        return;
    }

    int filterCount = 0;
    obs_source_enum_filters(
        src,
        [](obs_source_t *, obs_source_t *, void *param) {
            ++(*static_cast<int *>(param));
        },
        &filterCount);

    QMenu menu(this);
    QAction *filtersAct = menu.addAction(i18n::tr("Mixer.Menu.AudioFilters"));
    QFont f = filtersAct->font();
    f.setBold(true);
    filtersAct->setFont(f);
    connect(filtersAct, &QAction::triggered, this, [weak = info_.audioWeak]() {
        OBSSourceAutoRelease s = OBSGetStrongRef(weak);
        if (s) {
            obs_frontend_open_source_filters(s);
        }
    });

    QAction *copyAct = menu.addAction(i18n::tr("Mixer.Menu.CopyFilters"));
    copyAct->setEnabled(filterCount > 0);
    connect(copyAct, &QAction::triggered, this, [weak = info_.audioWeak]() {
        OBSSourceAutoRelease s = OBSGetStrongRef(weak);
        if (s) {
            obs_inputswitcher::FilterClipboard::copyFromSource(s);
        }
    });

    QAction *pasteAct = menu.addAction(i18n::tr("Mixer.Menu.PasteFilters"));
    pasteAct->setEnabled(obs_inputswitcher::FilterClipboard::hasFilters());
    connect(pasteAct, &QAction::triggered, this, [this, weak = info_.audioWeak]() {
        OBSSourceAutoRelease s = OBSGetStrongRef(weak);
        if (s && obs_inputswitcher::FilterClipboard::pasteToSource(s)) {
            refreshFilterButtonState();
        }
    });

    menu.addSeparator();

    const bool isMono = (obs_source_get_flags(src) & OBS_SOURCE_FLAG_FORCE_MONO) != 0;
    QAction *monoAct = menu.addAction(i18n::tr("Mixer.Menu.ForceMono"));
    monoAct->setCheckable(true);
    monoAct->setChecked(isMono);
    connect(monoAct, &QAction::toggled, this, [weak = info_.audioWeak, auxWeak = info_.auxAudioWeak](bool checked) {
        auto applyMono = [checked](obs_source_t *target) {
            if (!target) {
                return;
            }
            uint32_t flags = obs_source_get_flags(target);
            if (checked) {
                flags |= OBS_SOURCE_FLAG_FORCE_MONO;
            } else {
                flags &= ~OBS_SOURCE_FLAG_FORCE_MONO;
            }
            obs_source_set_flags(target, flags);
        };
        if (OBSSourceAutoRelease s = OBSGetStrongRef(weak)) {
            applyMono(s);
        }
        if (auxWeak) {
            if (OBSSourceAutoRelease aux = OBSGetStrongRef(auxWeak)) {
                applyMono(aux);
            }
        }
    });

    // Sync Offset (ms)
    auto *syncWidget = new QWidget(&menu);
    auto *syncLay = new QHBoxLayout(syncWidget);
    syncLay->setContentsMargins(10, 4, 10, 4);
    syncLay->setSpacing(6);
    auto *syncLbl = new QLabel(i18n::tr("Mixer.Menu.SyncOffset"), syncWidget);
    auto *syncSpin = new QSpinBox(syncWidget);
    syncSpin->setRange(-950, 20000);
    syncSpin->setSingleStep(10);
    syncSpin->setSuffix(QStringLiteral(" ms"));
    const int curOffsetMs = static_cast<int>(obs_source_get_sync_offset(src) / 1000000LL);
    syncSpin->setValue(std::clamp(curOffsetMs, -950, 20000));
    auto *syncResetBtn = new QPushButton(QStringLiteral("0"), syncWidget);
    syncResetBtn->setFixedSize(22, 22);
    syncResetBtn->setCursor(Qt::PointingHandCursor);
    syncResetBtn->setToolTip(i18n::tr("Mixer.Menu.ResetTip"));
    connect(syncSpin, QOverload<int>::of(&QSpinBox::valueChanged), this,
            [weak = info_.audioWeak, auxWeak = info_.auxAudioWeak](int ms) {
                const int64_t ns = static_cast<int64_t>(ms) * 1000000LL;
                if (OBSSourceAutoRelease s = OBSGetStrongRef(weak)) {
                    obs_source_set_sync_offset(s, ns);
                }
                if (auxWeak) {
                    if (OBSSourceAutoRelease aux = OBSGetStrongRef(auxWeak)) {
                        obs_source_set_sync_offset(aux, ns);
                    }
                }
            });
    connect(syncResetBtn, &QPushButton::clicked, syncSpin, [syncSpin]() {
        syncSpin->setValue(0);
    });
    syncLay->addWidget(syncLbl);
    syncLay->addWidget(syncSpin, 1);
    syncLay->addWidget(syncResetBtn);
    auto *syncAction = new QWidgetAction(&menu);
    syncAction->setDefaultWidget(syncWidget);
    menu.addAction(syncAction);

    // Balance / Pan (L-R)
    auto *balWidget = new QWidget(&menu);
    auto *balLay = new QHBoxLayout(balWidget);
    balLay->setContentsMargins(10, 4, 10, 6);
    balLay->setSpacing(6);
    auto *balLbl = new QLabel(i18n::tr("Mixer.Menu.Balance"), balWidget);
    auto *balSlider = new QSlider(Qt::Horizontal, balWidget);
    balSlider->setRange(0, 100);
    balSlider->setMinimumWidth(90);
    const int curBal = std::clamp(static_cast<int>(std::lround(obs_source_get_balance_value(src) * 100.0f)), 0, 100);
    balSlider->setValue(curBal);
    auto formatBal = [](int v) -> QString {
        if (v == 50) {
            return QStringLiteral("C");
        }
        if (v < 50) {
            return QStringLiteral("L %1%").arg((50 - v) * 2);
        }
        return QStringLiteral("R %1%").arg((v - 50) * 2);
    };
    auto *balValLbl = new QLabel(formatBal(curBal), balWidget);
    balValLbl->setFixedWidth(40);
    balValLbl->setAlignment(Qt::AlignCenter);
    auto *balResetBtn = new QPushButton(QStringLiteral("C"), balWidget);
    balResetBtn->setFixedSize(22, 22);
    balResetBtn->setCursor(Qt::PointingHandCursor);
    balResetBtn->setToolTip(i18n::tr("Mixer.Menu.ResetTip"));
    connect(balSlider, &QSlider::valueChanged, this,
            [weak = info_.audioWeak, auxWeak = info_.auxAudioWeak, balValLbl, formatBal](int val) {
                balValLbl->setText(formatBal(val));
                const float fval = static_cast<float>(val) / 100.0f;
                if (OBSSourceAutoRelease s = OBSGetStrongRef(weak)) {
                    obs_source_set_balance_value(s, fval);
                }
                if (auxWeak) {
                    if (OBSSourceAutoRelease aux = OBSGetStrongRef(auxWeak)) {
                        obs_source_set_balance_value(aux, fval);
                    }
                }
            });
    connect(balResetBtn, &QPushButton::clicked, balSlider, [balSlider]() {
        balSlider->setValue(50);
    });
    balLay->addWidget(balLbl);
    balLay->addWidget(balSlider, 1);
    balLay->addWidget(balValLbl);
    balLay->addWidget(balResetBtn);
    auto *balAction = new QWidgetAction(&menu);
    balAction->setDefaultWidget(balWidget);
    menu.addAction(balAction);

    if (filtersBtn_) {
        menu.exec(filtersBtn_->mapToGlobal(QPoint(0, filtersBtn_->height())));
    } else {
        menu.exec(QCursor::pos());
    }
}

void BusMasterStripWidget::openGearContextMenu()
{
    if (!busManager_) {
        return;
    }
    if (!busManager_->isBusAllowedByLicense(busIdx_)) {
        LicenseDialog::showForFeature(
            this, obs_inputswitcher::i18n::tr("License.ProLock.AudioBuses"));
        return;
    }

    QMenu menu(this);
    QAction *filtersAct = menu.addAction(
        i18n::trFmt("Mixer.Menu.BusAudioFilters", AudioBusManager::busFullLabel(busIdx_)));
    QFont f = filtersAct->font();
    f.setBold(true);
    filtersAct->setFont(f);
    connect(filtersAct, &QAction::triggered, this, [this]() {
        if (busManager_) {
            busManager_->openBusFilters(busIdx_);
        }
    });

    QAction *copyAct = menu.addAction(i18n::tr("Mixer.Menu.CopyFilters"));
    copyAct->setEnabled(busManager_->busFilterCount(busIdx_) > 0);
    connect(copyAct, &QAction::triggered, this, [this]() {
        if (busManager_) {
            busManager_->copyBusFilters(busIdx_);
        }
    });

    QAction *pasteAct = menu.addAction(i18n::tr("Mixer.Menu.PasteFilters"));
    pasteAct->setEnabled(obs_inputswitcher::FilterClipboard::hasFilters());
    connect(pasteAct, &QAction::triggered, this, [this]() {
        if (busManager_) {
            busManager_->pasteBusFilters(busIdx_);
        }
    });

    if (filtersBtn_) {
        menu.exec(filtersBtn_->mapToGlobal(QPoint(0, filtersBtn_->height())));
    } else {
        menu.exec(QCursor::pos());
    }
}

// ============================================================================
// VerticalMixerDock
// ============================================================================

VerticalMixerDock::VerticalMixerDock(AudioBusManager *busManager, QWidget *parent)
    : QWidget(parent),
      busManager_(busManager)
{
    dockController_ = new FloatingDockController(
        this,
        i18n::tr("Mixer.WindowTitle"),
        Qt::BottomDockWidgetArea,
        this,
        QStringLiteral("mixer"));
    connect(dockController_, &FloatingDockController::detachedChanged,
            this, [this](bool) { updateFloatButtonState(); });

    splitterSaveTimer_ = new QTimer(this);
    splitterSaveTimer_->setSingleShot(true);
    splitterSaveTimer_->setInterval(kSplitterSaveDebounceMs);
    connect(splitterSaveTimer_, &QTimer::timeout, this, [this]() {
        saveSplitterPreferences();
    });
    loadSplitterPreferences();

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    if (busManager_) {
        connect(busManager_, &AudioBusManager::channelsChanged, this, &VerticalMixerDock::rebuildChannels);
        connect(busManager_, &AudioBusManager::channelStateChanged, this, &VerticalMixerDock::onChannelStateChanged);
        connect(busManager_, &AudioBusManager::busStatesChanged, this, &VerticalMixerDock::onBusStatesChanged);
        connect(busManager_, &AudioBusManager::soloStateChanged, this, &VerticalMixerDock::onSoloStateChanged);
        connect(busManager_, &AudioBusManager::outputDevicesChanged, this, &VerticalMixerDock::onBusStatesChanged);
        connect(busManager_, &AudioBusManager::asioOutputChanged, this, &VerticalMixerDock::updateOutputsButtonTooltip);
    }

    busMeterTimer_ = new QTimer(this);
    busMeterTimer_->setInterval(kMeterIntervalMs);
    connect(busMeterTimer_, &QTimer::timeout, this, &VerticalMixerDock::onBusMeterTick);

    rebuildChannels();
    onBusStatesChanged();
    onSoloStateChanged(busManager_ ? busManager_->hasAnySolo() : false);
}

VerticalMixerDock::~VerticalMixerDock()
{
    if (splitterSaveTimer_ && splitterSaveTimer_->isActive()) {
        splitterSaveTimer_->stop();
        saveSplitterPreferences();
    }
    if (busMeterTimer_) {
        busMeterTimer_->stop();
    }
    if (routingDialog_) {
        routingDialog_->close();
        delete routingDialog_.data();
    }
    if (dockController_) {
        dockController_->prepareForShutdown();
    }
}

void VerticalMixerDock::setupUi()
{
    setObjectName(QStringLiteral("VerticalMixerDock"));

    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(6, 6, 6, 6);
    mainLayout->setSpacing(6);

    // Cabeçalho (também funciona como barra de arrasto quando destacado em Wayland)
    headerWidget_ = new QFrame(this);
    headerWidget_->setObjectName(QStringLiteral("MixerHeaderBar"));
    auto *headerRow = new QHBoxLayout(headerWidget_);
    headerRow->setContentsMargins(6, 3, 6, 3);
    headerRow->setSpacing(4);

    headerTitle_ = new QLabel(i18n::tr("Mixer.HeaderTitle"), headerWidget_);
    headerTitle_->setObjectName(QStringLiteral("MixerHeaderTitle"));
    headerTitle_->setMinimumWidth(0);
    headerTitle_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    headerRow->addWidget(headerTitle_, 1);

    outputsBtn_ = new QPushButton(i18n::tr("Mixer.OutputsBtn"), headerWidget_);
    outputsBtn_->setObjectName(QStringLiteral("MixerOutputsBtn"));
    outputsBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    outputsBtn_->setCursor(Qt::PointingHandCursor);
    connect(outputsBtn_, &QPushButton::clicked, this, &VerticalMixerDock::openAudioRoutingDialog);
    headerRow->addWidget(outputsBtn_);

    clearSoloBtn_ = new QPushButton(i18n::tr("Mixer.ClearSoloBtn"), headerWidget_);
    clearSoloBtn_->setObjectName(QStringLiteral("MixerClearSoloBtn"));
    clearSoloBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    clearSoloBtn_->setEnabled(false);
    clearSoloBtn_->setCursor(Qt::PointingHandCursor);
    connect(clearSoloBtn_, &QPushButton::clicked, this, [this]() {
        if (busManager_) {
            busManager_->clearAllSolo();
        }
    });
    headerRow->addWidget(clearSoloBtn_);

    moveDockBtn_ = new QPushButton(i18n::tr("Common.Move"), headerWidget_);
    moveDockBtn_->setObjectName(QStringLiteral("MixerDockBtn"));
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
    headerRow->addWidget(moveDockBtn_);

    floatToggleBtn_ = new QPushButton(i18n::tr("Common.Undock"), headerWidget_);
    floatToggleBtn_->setObjectName(QStringLiteral("MixerDockBtn"));
    floatToggleBtn_->setFixedHeight(ThemeStyle::kBtnHeightCompact);
    floatToggleBtn_->setCursor(Qt::PointingHandCursor);
    floatToggleBtn_->setToolTip(i18n::tr("Mixer.UndockTip"));
    connect(floatToggleBtn_, &QPushButton::clicked, this, [this]() {
        if (dockController_) {
            dockController_->setDetached(!dockController_->isDetached());
        }
    });
    headerRow->addWidget(floatToggleBtn_);

    mainLayout->addWidget(headerWidget_);

    // Corpo: splitter redimensionável entre Inputs (esquerda) e Saídas/Buses M..E (direita)
    bodySplitter_ = new QSplitter(Qt::Horizontal, this);
    bodySplitter_->setObjectName(QStringLiteral("MixerBodySplitter"));
    bodySplitter_->setChildrenCollapsible(false);
    bodySplitter_->setHandleWidth(6);
    bodySplitter_->setOpaqueResize(true);

    channelsScroll_ = new QScrollArea(bodySplitter_);
    channelsScroll_->setObjectName(QStringLiteral("MixerScrollArea"));
    channelsScroll_->setWidgetResizable(true);
    channelsScroll_->setFrameShape(QFrame::NoFrame);
    channelsScroll_->setMinimumWidth(kMinInputsWidth);
    channelsScroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    channelsScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    channelsScroll_->viewport()->installEventFilter(this);

    channelsContainer_ = new QWidget(channelsScroll_);
    channelsContainer_->setObjectName(QStringLiteral("MixerScrollContainer"));

    dropIndicator_ = new QFrame(channelsContainer_);
    dropIndicator_->setObjectName(QStringLiteral("MixerDropIndicator"));
    dropIndicator_->setFixedSize(3, kStripMinHeight);
    dropIndicator_->hide();

    emptyLabel_ = new QLabel(i18n::tr("Mixer.EmptyState"), channelsContainer_);
    emptyLabel_->setObjectName(QStringLiteral("MixerEmptyLabel"));
    emptyLabel_->setAlignment(Qt::AlignCenter);

    channelsScroll_->setWidget(channelsContainer_);
    bodySplitter_->addWidget(channelsScroll_);

    // 6 Bus Masters (M, A, B, C, D, E) com wrap vertical responsivo e largura ajustável
    busesScroll_ = new QScrollArea(bodySplitter_);
    busesScroll_->setObjectName(QStringLiteral("MixerScrollArea"));
    busesScroll_->setWidgetResizable(true);
    busesScroll_->setFrameShape(QFrame::NoFrame);
    busesScroll_->setMinimumWidth(kMinOutputsWidth);
    busesScroll_->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    busesScroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    busesScroll_->viewport()->installEventFilter(this);

    busesContainer_ = new QWidget(busesScroll_);
    busesContainer_->setObjectName(QStringLiteral("MixerScrollContainer"));
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        auto *strip = new BusMasterStripWidget(bus, busManager_, busesContainer_);
        busStrips_[static_cast<size_t>(bus)] = strip;
    }
    busesScroll_->setWidget(busesContainer_);
    bodySplitter_->addWidget(busesScroll_);

    bodySplitter_->setStretchFactor(0, 1);
    bodySplitter_->setStretchFactor(1, 0);
    if (QSplitterHandle *handle = bodySplitter_->handle(1)) {
        handle->setCursor(Qt::SplitHCursor);
        handle->setToolTip(i18n::tr("Mixer.SplitterHandleTip"));
    }
    connect(bodySplitter_, &QSplitter::splitterMoved,
            this, &VerticalMixerDock::onSplitterMoved);

    mainLayout->addWidget(bodySplitter_, 1);
    updateResponsiveLayout();
}

void VerticalMixerDock::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();

    QString qss;
    qss.reserve(1600);
    qss += QStringLiteral(
        "QWidget#VerticalMixerDock { background-color: %1; color: %2; }"
        "QFrame#MixerHeaderBar { background-color: %6; border: 1px solid %3; border-radius: 6px; }"
        "QScrollArea#MixerScrollArea { background: transparent; border: none; }"
        "QWidget#MixerScrollContainer { background-color: %1; }"
        "QSplitter#MixerBodySplitter::handle { background-color: %3; margin: 12px 2px; border-radius: 1px; }"
        "QSplitter#MixerBodySplitter::handle:hover, QSplitter#MixerBodySplitter::handle:pressed { background-color: %5; margin: 4px 1px; border-radius: 2px; }"
        "QFrame#MixerDropIndicator { background-color: %5; border: none; border-radius: 1px; }"
        "QLabel#MixerHeaderTitle { color: %2; font-size: 11px; font-weight: bold; background: transparent; }"
        "QLabel#MixerEmptyLabel { color: %4; font-size: 11px; padding: 16px; background: transparent; }"
    ).arg(t.bgWindow, t.textPrimary, t.borderSubtle, t.textMuted, t.accent, t.bgSurface);

    qss += QStringLiteral(
        "QPushButton#MixerOutputsBtn {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 4px; font-size: 10px; font-weight: 700; padding: 1px 7px;"
        "}"
        "QPushButton#MixerOutputsBtn:hover { background-color: %4; color: %5; }"
        "QPushButton#MixerClearSoloBtn {"
        "  background-color: %6; color: %7; border: 1px solid %8;"
        "  border-radius: 4px; font-size: 10px; font-weight: 700; padding: 1px 7px;"
        "}"
        "QPushButton#MixerClearSoloBtn:enabled { background-color: %9; border-color: %10; color: %11; }"
    ).arg(t.accentSubtleBg, t.accentSubtleFg, t.accentSubtleBorder, t.accent, t.accentText,
          t.bgButtonDisabled, t.textDisabled, t.borderSubtle, t.soloActiveBg)
     .arg(t.soloActiveBorder, t.onAirFg);

    qss += QStringLiteral(
        "QPushButton#MixerDockBtn {"
        "  background-color: %1; color: %2; border: 1px solid %3;"
        "  border-radius: 4px; font-size: 10px; font-weight: 600; padding: 1px 7px;"
        "}"
        "QPushButton#MixerDockBtn:hover { background-color: %4; color: %5; }"
        "QPushButton#MixerDockBtn:focus { border-color: %6; }"
    ).arg(t.bgButton, t.textSecondary, t.borderDefault, t.bgButtonHover, t.textPrimary, t.borderFocus);

    setStyleSheet(qss);
}

void VerticalMixerDock::updateResponsiveLayout()
{
    const int w = width() > 0 ? width() : sizeHint().width();
    if (headerTitle_) {
        headerTitle_->setVisible(w >= 360);
    }
    if (clearSoloBtn_) {
        clearSoloBtn_->setText(w < 310 ? i18n::tr("Mixer.ClearSoloShortBtn") : i18n::tr("Mixer.ClearSoloBtn"));
    }
    applySplitterSizes();
    relayoutChannels(true);
    relayoutBuses(true);
}

void VerticalMixerDock::applySplitterSizes()
{
    if (!bodySplitter_ || applyingSplitterSizes_) {
        return;
    }
    const int totalW = bodySplitter_->width() - bodySplitter_->handleWidth();
    if (totalW <= 0) {
        return;
    }

    int desiredOutputs = 0;
    if (hasUserOutputsWidth_ && userOutputsWidth_ > 0) {
        desiredOutputs = userOutputsWidth_;
    } else {
        int neededBusW = 8;
        for (BusMasterStripWidget *strip : busStrips_) {
            if (strip) {
                neededBusW += strip->width() + 3;
            }
        }
        desiredOutputs = (totalW >= 620)
            ? neededBusW
            : std::max(kMinOutputsWidth, totalW / 2);
    }

    const int maxOutputs = std::max(kMinOutputsWidth, totalW - kMinInputsWidth);
    desiredOutputs = std::clamp(desiredOutputs, kMinOutputsWidth, maxOutputs);
    const int inputsW = std::max(kMinInputsWidth, totalW - desiredOutputs);

    const QList<int> cur = bodySplitter_->sizes();
    if (cur.size() == 2 &&
        std::abs(cur[0] - inputsW) <= 1 &&
        std::abs(cur[1] - desiredOutputs) <= 1) {
        return;
    }

    applyingSplitterSizes_ = true;
    bodySplitter_->setSizes({inputsW, desiredOutputs});
    applyingSplitterSizes_ = false;
}

void VerticalMixerDock::onSplitterMoved(int, int)
{
    if (applyingSplitterSizes_ || !bodySplitter_) {
        return;
    }
    const QList<int> sizes = bodySplitter_->sizes();
    if (sizes.size() == 2 && sizes[1] >= kMinOutputsWidth) {
        userOutputsWidth_ = sizes[1];
        hasUserOutputsWidth_ = true;
        if (splitterSaveTimer_) {
            splitterSaveTimer_->start();
        }
    }
    relayoutChannels(false);
    relayoutBuses(false);
}

void VerticalMixerDock::loadSplitterPreferences()
{
    QSettings settings(QString::fromLatin1(kMixerSettingsOrg), QString::fromLatin1(kMixerSettingsApp));
    if (settings.contains(QString::fromLatin1(kOutputsWidthKey))) {
        const int saved = settings.value(QString::fromLatin1(kOutputsWidthKey)).toInt();
        if (saved >= kMinOutputsWidth && saved <= 2000) {
            userOutputsWidth_ = saved;
            hasUserOutputsWidth_ = true;
        }
    }
}

void VerticalMixerDock::saveSplitterPreferences() const
{
    if (!hasUserOutputsWidth_ || userOutputsWidth_ < kMinOutputsWidth) {
        return;
    }
    QSettings settings(QString::fromLatin1(kMixerSettingsOrg), QString::fromLatin1(kMixerSettingsApp));
    settings.setValue(QString::fromLatin1(kOutputsWidthKey), userOutputsWidth_);
    settings.sync();
}

void VerticalMixerDock::relayoutChannels(bool force)
{
    if (!channelsContainer_ || !channelsScroll_ || !channelsScroll_->viewport()) {
        return;
    }

    constexpr int kMargin = 2;
    constexpr int kSpacing = 4;
    const QSize vp = channelsScroll_->viewport()->size();
    const int availWidth = std::max(0, vp.width());
    const int availHeight = std::max(kStripMinHeight + kMargin * 2, vp.height());

    if (!force && vp == lastChannelsViewportSize_) {
        return;
    }
    lastChannelsViewportSize_ = vp;

    if (channelStrips_.empty()) {
        if (emptyLabel_) {
            emptyLabel_->setGeometry(kMargin, kMargin, std::max(160, availWidth - kMargin * 2), 90);
            emptyLabel_->show();
        }
        channelsContainer_->setMinimumSize(0, 100);
        return;
    }
    if (emptyLabel_) {
        emptyLabel_->hide();
    }

    const int wrapRight = std::max(availWidth - kMargin, kMargin + kStripWidth);

    // First pass: count how many wrapped rows are needed at current width.
    int rowCount = 1;
    int testX = kMargin;
    for (ChannelStripWidget *strip : channelStrips_) {
        if (!strip) {
            continue;
        }
        const int stripW = strip->width();
        if (testX > kMargin && (testX + stripW) > wrapRight) {
            ++rowCount;
            testX = kMargin;
        }
        testX += stripW + kSpacing;
    }

    // Clamp row height so strips never grow excessively tall or get squashed.
    const int fitRows = std::max(1, (availHeight - 2 * kMargin + kSpacing) / (kStripMinHeight + kSpacing));
    const int rowsToFill = std::min(std::max(1, rowCount), fitRows);
    const int rawRowH = (availHeight - 2 * kMargin - (rowsToFill - 1) * kSpacing) / rowsToFill;
    const int rowHeight = std::clamp(rawRowH, kStripMinHeight, kStripMaxHeight);

    int x = kMargin;
    int y = kMargin;
    int maxUsedRight = kMargin;
    for (ChannelStripWidget *strip : channelStrips_) {
        if (!strip) {
            continue;
        }
        const int stripW = strip->width();
        if (x > kMargin && (x + stripW) > wrapRight) {
            x = kMargin;
            y += rowHeight + kSpacing;
        }
        strip->setFixedHeight(rowHeight);
        strip->setGeometry(x, y, stripW, rowHeight);
        strip->show();
        maxUsedRight = std::max(maxUsedRight, x + stripW);
        x += stripW + kSpacing;
    }

    const int totalHeight = y + rowHeight + kMargin;
    const int minWidth = (availWidth < maxUsedRight + kMargin) ? (maxUsedRight + kMargin) : 0;
    channelsContainer_->setMinimumSize(minWidth, totalHeight);
}

void VerticalMixerDock::relayoutBuses(bool force)
{
    if (!busesContainer_ || !busesScroll_ || !busesScroll_->viewport()) {
        return;
    }

    constexpr int kMargin = 2;
    constexpr int kSpacing = 3;
    const QSize vp = busesScroll_->viewport()->size();
    const int availWidth = std::max(0, vp.width());
    const int availHeight = std::max(kStripMinHeight + kMargin * 2, vp.height());

    if (!force && vp == lastBusesViewportSize_) {
        return;
    }
    lastBusesViewportSize_ = vp;

    const int wrapRight = std::max(availWidth - kMargin, kMargin + kBusStripWidth);

    int rowCount = 1;
    int testX = kMargin;
    for (BusMasterStripWidget *strip : busStrips_) {
        if (!strip) {
            continue;
        }
        const int stripW = strip->width();
        if (testX > kMargin && (testX + stripW) > wrapRight) {
            ++rowCount;
            testX = kMargin;
        }
        testX += stripW + kSpacing;
    }

    const int fitRows = std::max(1, (availHeight - 2 * kMargin + kSpacing) / (kStripMinHeight + kSpacing));
    const int rowsToFill = std::min(std::max(1, rowCount), fitRows);
    const int rawRowH = (availHeight - 2 * kMargin - (rowsToFill - 1) * kSpacing) / rowsToFill;
    const int rowHeight = std::clamp(rawRowH, kStripMinHeight, kStripMaxHeight);

    int x = kMargin;
    int y = kMargin;
    int maxUsedRight = kMargin;
    for (BusMasterStripWidget *strip : busStrips_) {
        if (!strip) {
            continue;
        }
        const int stripW = strip->width();
        if (x > kMargin && (x + stripW) > wrapRight) {
            x = kMargin;
            y += rowHeight + kSpacing;
        }
        strip->setFixedHeight(rowHeight);
        strip->setGeometry(x, y, stripW, rowHeight);
        strip->show();
        maxUsedRight = std::max(maxUsedRight, x + stripW);
        x += stripW + kSpacing;
    }

    const int totalHeight = y + rowHeight + kMargin;
    const int minWidth = (availWidth < maxUsedRight + kMargin) ? (maxUsedRight + kMargin) : 0;
    busesContainer_->setMinimumSize(minWidth, totalHeight);
}

void VerticalMixerDock::updateDropTarget(ChannelStripWidget *draggedStrip,
                                         const QPoint &globalPos,
                                         bool commitMove)
{
    if (!draggedStrip || !dropIndicator_ || !channelsContainer_) {
        if (dropIndicator_) {
            dropIndicator_->hide();
        }
        return;
    }

    const QPoint localPos = channelsContainer_->mapFromGlobal(globalPos);
    if (draggedStrip->isVisible() && draggedStrip->geometry().contains(localPos)) {
        dropIndicator_->hide();
        return;
    }

    ChannelStripWidget *bestStrip = nullptr;
    long long bestDistSq = std::numeric_limits<long long>::max();

    for (ChannelStripWidget *strip : channelStrips_) {
        if (!strip || strip == draggedStrip || !strip->isVisible()) {
            continue;
        }
        const QRect rect = strip->geometry();
        if (rect.adjusted(-4, -4, 4, 4).contains(localPos)) {
            bestStrip = strip;
            break;
        }
        const int clampedX = std::clamp(localPos.x(), rect.left(), rect.right());
        const int clampedY = std::clamp(localPos.y(), rect.top(), rect.bottom());
        const long long dx = localPos.x() - clampedX;
        const long long dy = localPos.y() - clampedY;
        const long long distSq = dx * dx + dy * dy;
        if (distSq < bestDistSq) {
            bestDistSq = distSq;
            bestStrip = strip;
        }
    }

    if (!bestStrip) {
        dropIndicator_->hide();
        return;
    }

    const bool insertAfter = (localPos.x() >= (bestStrip->x() + bestStrip->width() / 2));

    if (!commitMove) {
        const int rawX = insertAfter
            ? (bestStrip->x() + bestStrip->width() + 1)
            : std::max(0, bestStrip->x() - 3);
        const int maxX = std::max(0, channelsContainer_->width() - dropIndicator_->width());
        dropIndicator_->setGeometry(std::clamp(rawX, 0, maxX),
                                    bestStrip->y(),
                                    3,
                                    bestStrip->height());
        dropIndicator_->show();
        dropIndicator_->raise();
        return;
    }

    dropIndicator_->hide();
    if (busManager_) {
        busManager_->moveChannel(draggedStrip->channelId(), bestStrip->channelId(), insertAfter);
    }
}

void VerticalMixerDock::rebuildChannels()
{
    if (!channelsContainer_ || !busManager_) {
        return;
    }

    const std::vector<AudioChannelInfo> &channels = busManager_->channels();
    if (dropIndicator_) {
        dropIndicator_->hide();
    }

    std::vector<ChannelStripWidget *> previousStrips = std::move(channelStrips_);
    std::vector<bool> reused(previousStrips.size(), false);
    channelStrips_.clear();
    channelStrips_.reserve(channels.size());

    for (const AudioChannelInfo &info : channels) {
        ChannelStripWidget *matched = nullptr;
        for (size_t i = 0; i < previousStrips.size(); ++i) {
            if (!reused[i] && previousStrips[i] &&
                previousStrips[i]->channelId() == info.id &&
                previousStrips[i]->audioWeak() == info.audioWeak) {
                reused[i] = true;
                matched = previousStrips[i];
                break;
            }
        }
        if (matched) {
            matched->syncFromManager(info);
            matched->setTagColor(resolveChannelTagColor(info));
            channelStrips_.push_back(matched);
        } else {
            auto *strip = new ChannelStripWidget(info, busManager_, channelsContainer_);
            strip->setTagColor(resolveChannelTagColor(info));
            connect(strip, &ChannelStripWidget::dragStarted, this, [this](ChannelStripWidget *) {
                if (dropIndicator_) {
                    dropIndicator_->hide();
                }
            });
            connect(strip, &ChannelStripWidget::dragMoved, this,
                    [this](ChannelStripWidget *s, const QPoint &globalPos) {
                        updateDropTarget(s, globalPos, false);
                    });
            connect(strip, &ChannelStripWidget::dragFinished, this,
                    [this](ChannelStripWidget *s, const QPoint &globalPos) {
                        updateDropTarget(s, globalPos, true);
                    });
            channelStrips_.push_back(strip);
        }
    }

    for (size_t i = 0; i < previousStrips.size(); ++i) {
        if (!reused[i] && previousStrips[i]) {
            previousStrips[i]->hide();
            previousStrips[i]->deleteLater();
        }
    }

    relayoutChannels(true);
}

void VerticalMixerDock::onChannelStateChanged(const QString &channelId)
{
    if (!busManager_) {
        return;
    }
    bool widthChanged = false;
    for (const AudioChannelInfo &info : busManager_->channels()) {
        if (info.id == channelId) {
            const QString tagColor = resolveChannelTagColor(info);
            for (ChannelStripWidget *strip : channelStrips_) {
                if (strip->channelId() == channelId) {
                    const int prevW = strip->width();
                    strip->syncFromManager(info);
                    strip->setTagColor(tagColor);
                    widthChanged = (strip->width() != prevW);
                    break;
                }
            }
            break;
        }
    }
    if (widthChanged) {
        relayoutChannels(true);
    }
}

void VerticalMixerDock::setInputManager(InputManager *inputManager)
{
    if (inputManager_ == inputManager) {
        return;
    }
    if (inputManager_) {
        disconnect(inputManager_, &InputManager::inputsChanged,
                   this, &VerticalMixerDock::refreshChannelTagColors);
    }
    inputManager_ = inputManager;
    if (inputManager_) {
        connect(inputManager_, &InputManager::inputsChanged,
                this, &VerticalMixerDock::refreshChannelTagColors);
    }
    refreshChannelTagColors();
}

QString VerticalMixerDock::resolveChannelTagColor(const AudioChannelInfo &info) const
{
    if (!inputManager_ || info.isGlobal || !info.ownerSceneWeak) {
        return {};
    }
    for (const InputEntry &entry : inputManager_->cachedEntries()) {
        if (entry.weakSource == info.ownerSceneWeak) {
            return entry.tagColor;
        }
    }
    return {};
}

void VerticalMixerDock::refreshChannelTagColors()
{
    for (ChannelStripWidget *strip : channelStrips_) {
        if (strip) {
            strip->setTagColor(resolveChannelTagColor(strip->channelInfo()));
        }
    }
}

void VerticalMixerDock::onBusStatesChanged()
{
    if (!busManager_) {
        return;
    }
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        if (busStrips_[static_cast<size_t>(bus)]) {
            busStrips_[static_cast<size_t>(bus)]->syncFromState(busManager_->busState(bus));
        }
    }
    updateResponsiveLayout();
    updateOutputsButtonTooltip();
}

void VerticalMixerDock::updateOutputsButtonTooltip()
{
    if (!outputsBtn_ || !busManager_) {
        return;
    }
    QStringList lines;
    const QString hpName = busManager_->headphoneDeviceName();
    lines << i18n::trFmt("Mixer.HeadphonesLine", hpName.isEmpty() ? i18n::tr("Common.Default") : hpName);
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        const AudioBusState st = busManager_->busState(bus);
        if (!st.outputDeviceId.isEmpty()) {
            lines << QStringLiteral("%1 → %2")
                         .arg(AudioBusManager::busShortLabel(bus),
                              busManager_->outputDeviceDisplayName(st.outputDeviceId));
        }
    }
    const AudioBusManager::AsioOutputState asioState = busManager_->asioOutputState();
    if (asioState.active && !asioState.deviceName.isEmpty()) {
        lines << i18n::trFmt("Mixer.AsioLine", asioState.deviceName);
    }
    lines << i18n::tr("Mixer.OutputsBtnTip");
    outputsBtn_->setToolTip(lines.join(QLatin1Char('\n')));
}

void VerticalMixerDock::openAudioRoutingDialog()
{
    if (!busManager_) {
        return;
    }
    if (!routingDialog_) {
        routingDialog_ = new AudioRoutingDialog(busManager_, this);
    }
    routingDialog_->syncFromManager();
    routingDialog_->show();
    routingDialog_->raise();
    routingDialog_->activateWindow();
}

void VerticalMixerDock::onSoloStateChanged(bool anySolo)
{
    if (clearSoloBtn_) {
        clearSoloBtn_->setEnabled(anySolo);
    }
    if (!busManager_) {
        return;
    }
    const auto &channels = busManager_->channels();
    for (ChannelStripWidget *strip : channelStrips_) {
        for (const auto &info : channels) {
            if (strip->channelId() == info.id) {
                strip->syncFromManager(info);
                break;
            }
        }
    }
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        if (BusMasterStripWidget *strip = busStrips_[static_cast<size_t>(bus)]) {
            strip->syncFromState(busManager_->busState(bus));
        }
    }
}

void VerticalMixerDock::onBusMeterTick()
{
    if (!busManager_ || !isVisible()) {
        return;
    }
    const bool anySolo = busManager_->hasAnySolo();
    for (int bus = 0; bus < AudioBusManager::kBusCount; ++bus) {
        BusMasterStripWidget *strip = busStrips_[static_cast<size_t>(bus)];
        if (!strip) {
            continue;
        }
        const bool pflVu = !anySolo && busManager_->busState(bus).monitorEnabled;
        const auto [peakL, peakR] = busManager_->takeBusPeakLevels(bus, pflVu);
        strip->tickMeter(peakL, peakR);
    }
}

bool VerticalMixerDock::isDetached() const
{
    return dockController_ && dockController_->isDetached();
}

void VerticalMixerDock::setDetached(bool detached)
{
    if (dockController_) {
        dockController_->setDetached(detached);
    }
}

void VerticalMixerDock::updateFloatButtonState()
{
    if (!floatToggleBtn_) {
        return;
    }
    const bool floating = isDetached();
    floatToggleBtn_->setText(floating ? i18n::tr("Common.Dock") : i18n::tr("Common.Undock"));
    floatToggleBtn_->setToolTip(floating
        ? i18n::tr("Mixer.RedockTip")
        : i18n::tr("Mixer.UndockTip"));
}

void VerticalMixerDock::ensureDockFeatures()
{
    if (dockController_) {
        dockController_->attachToCurrentHostDock();
    }
    updateFloatButtonState();
}

bool VerticalMixerDock::eventFilter(QObject *watched, QEvent *event)
{
    if (event && event->type() == QEvent::Resize) {
        if (channelsScroll_ && watched == channelsScroll_->viewport()) {
            relayoutChannels(false);
        } else if (busesScroll_ && watched == busesScroll_->viewport()) {
            relayoutBuses(false);
        }
    }
    return QWidget::eventFilter(watched, event);
}

void VerticalMixerDock::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    ensureDockFeatures();
    updateResponsiveLayout();
    if (busMeterTimer_ && !busMeterTimer_->isActive()) {
        busMeterTimer_->start();
    }
}

void VerticalMixerDock::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    if (busMeterTimer_ && busMeterTimer_->isActive()) {
        busMeterTimer_->stop();
    }
}

void VerticalMixerDock::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    updateResponsiveLayout();
}

void VerticalMixerDock::changeEvent(QEvent *event)
{
    QWidget::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void VerticalMixerDock::mousePressEvent(QMouseEvent *event)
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

QSize VerticalMixerDock::sizeHint() const
{
    return QSize(540, 350);
}

QSize VerticalMixerDock::minimumSizeHint() const
{
    return QSize(240, 200);
}
