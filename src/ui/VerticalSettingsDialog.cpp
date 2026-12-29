#include "ui/VerticalSettingsDialog.hpp"
#include "core/I18n.hpp"
#include "core/LicenseManager.hpp"
#include "core/VerticalProgramManager.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ObsEncoderPropsDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace i18n = obs_inputswitcher::i18n;

VerticalSettingsDialog::VerticalSettingsDialog(VerticalProgramManager *manager, QWidget *parent)
    : QDialog(parent),
      manager_(manager)
{
    setWindowTitle(i18n::tr("Vertical.Settings.Title"));
    ThemeStyle::applyAppIcon(this);
    setMinimumSize(520, 480);
    resize(560, 680);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    setStyleSheet(ThemeStyle::dialogBaseQss(t) + QStringLiteral(
        "QPushButton#DskToggleBtn { padding: 2px; font-weight: 700; }"
        "QPushButton#DskToggleBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QFrame#VerticalProBanner { background-color: %4; border: 1px solid %5; border-radius: 6px; }"
        "QFrame#VerticalProBanner QLabel { color: %6; font-size: 11px; font-weight: 600; }")
        .arg(t.accent, t.accentBorder, t.onAirFg,
             ThemeStyle::badge(t, ThemeStyle::Tone::Warning).bg,
             ThemeStyle::badge(t, ThemeStyle::Tone::Warning).border,
             ThemeStyle::badge(t, ThemeStyle::Tone::Warning).fg));
    setupUi();
    if (manager_) {
        connect(manager_, &VerticalProgramManager::activeOutputsChanged,
                this, &VerticalSettingsDialog::updateResolutionLockUi);
        connect(manager_, &VerticalProgramManager::recordingStateChanged,
                this, &VerticalSettingsDialog::updateResolutionLockUi);
    }
    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged,
                this, &VerticalSettingsDialog::syncFromManager);
    }
    syncFromManager();
}

void VerticalSettingsDialog::openTab(int index)
{
    if (tabs_ && index >= 0 && index < tabs_->count()) {
        tabs_->setCurrentIndex(index);
    }
}

void VerticalSettingsDialog::updateColorButtonStyle(QPushButton *btn, const QString &hex)
{
    if (!btn) {
        return;
    }
    btn->setText(hex.toUpper());
    btn->setStyleSheet(QStringLiteral(
        "QPushButton { background-color: %1; color: %2; border: 1px solid #64748b; padding: 3px 10px; border-radius: 3px; }")
        .arg(hex, QColor(hex).lightness() < 128 ? QStringLiteral("#ffffff") : QStringLiteral("#000000")));
}

void VerticalSettingsDialog::pickColorForButton(QPushButton *btn, QString &targetHex)
{
    const QColor chosen = QColorDialog::getColor(QColor(targetHex), this, i18n::tr("Vertical.Settings.BgColorTitle"));
    if (chosen.isValid()) {
        targetHex = chosen.name(QColor::HexRgb);
        updateColorButtonStyle(btn, targetHex);
    }
}

void VerticalSettingsDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(10);

    auto *tabs = new QTabWidget(this);
    tabs_ = tabs;

    // --- Tab 1: Resolution & Global Framing ---
    auto *tabVideo = new QWidget(tabs);
    auto *vLay = new QVBoxLayout(tabVideo);
    vLay->setSpacing(10);

    auto *resGroup = new QGroupBox(i18n::tr("Vertical.Settings.ResolutionGroup"), tabVideo);
    auto *resForm = new QFormLayout(resGroup);

    resPresetCombo_ = new QComboBox(resGroup);
    resPresetCombo_->addItem(QStringLiteral("1080×1920 (Full HD 9:16)"), QSize(1080, 1920));
    resPresetCombo_->addItem(QStringLiteral("720×1280 (HD 9:16)"), QSize(720, 1280));
    resPresetCombo_->addItem(QStringLiteral("1440×2560 (2K 9:16)"), QSize(1440, 2560));
    resPresetCombo_->addItem(i18n::tr("Vertical.Settings.CustomRes"), QSize(0, 0));
    connect(resPresetCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (syncing_) {
            return;
        }
        const QSize sz = resPresetCombo_->currentData().toSize();
        if (sz.width() > 0 && sz.height() > 0) {
            {
                const QSignalBlocker b1(widthSpin_), b2(heightSpin_);
                widthSpin_->setValue(sz.width());
                heightSpin_->setValue(sz.height());
            }
            if (manager_) {
                manager_->setResolution(sz.width(), sz.height());
            }
        }
    });
    resForm->addRow(i18n::tr("Vertical.Settings.Preset"), resPresetCombo_);

    auto *dimRow = new QHBoxLayout();
    widthSpin_ = new QSpinBox(resGroup);
    widthSpin_->setRange(VerticalProgramManager::kMinWidth, VerticalProgramManager::kMaxWidth);
    widthSpin_->setSingleStep(2);
    heightSpin_ = new QSpinBox(resGroup);
    heightSpin_->setRange(VerticalProgramManager::kMinHeight, VerticalProgramManager::kMaxHeight);
    heightSpin_->setSingleStep(2);
    applyResBtn_ = new QPushButton(i18n::tr("Common.Apply"), resGroup);
    connect(applyResBtn_, &QPushButton::clicked, this, [this]() {
        if (manager_) {
            manager_->setResolution(widthSpin_->value(), heightSpin_->value());
        }
    });
    dimRow->addWidget(widthSpin_);
    dimRow->addWidget(new QLabel(QStringLiteral("×"), resGroup));
    dimRow->addWidget(heightSpin_);
    dimRow->addWidget(applyResBtn_);
    dimRow->addStretch(1);
    resForm->addRow(i18n::tr("Vertical.Settings.CustomDims"), dimRow);

    resLockLabel_ = new QLabel(i18n::tr("Vertical.Settings.ResLockedActive"), resGroup);
    resLockLabel_->setWordWrap(true);
    resLockLabel_->setStyleSheet(QStringLiteral("color: %1; font-size: 11px;")
                                     .arg(ThemeStyle::tokens().logDangerColor.name()));
    resLockLabel_->hide();
    resForm->addRow(QString(), resLockLabel_);
    vLay->addWidget(resGroup);

    auto *globalGroup = new QGroupBox(i18n::tr("Vertical.Settings.GlobalFramingGroup"), tabVideo);
    auto *gForm = new QFormLayout(globalGroup);

    globalModeCombo_ = new QComboBox(globalGroup);
    globalModeCombo_->addItem(i18n::tr("Vertical.Framing.CropFill"), static_cast<int>(VerticalFramingMode::CropFill));
    globalModeCombo_->addItem(i18n::tr("Vertical.Framing.FitBlur"), static_cast<int>(VerticalFramingMode::FitBlur));
    globalModeCombo_->addItem(i18n::tr("Vertical.Framing.FitSolid"), static_cast<int>(VerticalFramingMode::FitSolid));
    gForm->addRow(i18n::tr("Vertical.Settings.FramingMode"), globalModeCombo_);

    auto makeSliderRow = [&](QWidget *parent, QSlider *&slider, QLabel *&lbl) {
        auto *row = new QHBoxLayout();
        slider = new QSlider(Qt::Horizontal, parent);
        slider->setRange(-100, 100);
        lbl = new QLabel(QStringLiteral("0%"), parent);
        lbl->setFixedWidth(38);
        lbl->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        connect(slider, &QSlider::valueChanged, parent, [lbl](int v) {
            lbl->setText(QStringLiteral("%1%").arg(v));
        });
        row->addWidget(slider, 1);
        row->addWidget(lbl);
        return row;
    };

    gForm->addRow(i18n::tr("Vertical.PanX"), makeSliderRow(globalGroup, globalPanXSlider_, globalPanXLbl_));
    gForm->addRow(i18n::tr("Vertical.PanY"), makeSliderRow(globalGroup, globalPanYSlider_, globalPanYLbl_));

    globalZoomSpin_ = new QDoubleSpinBox(globalGroup);
    globalZoomSpin_->setRange(0.25, 3.0);
    globalZoomSpin_->setSingleStep(0.05);
    globalZoomSpin_->setSuffix(QStringLiteral("x"));
    gForm->addRow(i18n::tr("Vertical.Settings.Zoom"), globalZoomSpin_);

    globalBgColorBtn_ = new QPushButton(globalGroup);
    connect(globalBgColorBtn_, &QPushButton::clicked, this, [this]() {
        pickColorForButton(globalBgColorBtn_, globalBgColorHex_);
        if (!syncing_ && manager_) {
            VerticalFramingConfig f = manager_->config().globalFraming;
            f.bgColorHex = globalBgColorHex_;
            manager_->setGlobalFraming(f);
        }
    });
    gForm->addRow(i18n::tr("Vertical.Settings.BgColor"), globalBgColorBtn_);

    auto applyGlobal = [this]() {
        if (syncing_ || !manager_) {
            return;
        }
        VerticalFramingConfig f = manager_->config().globalFraming;
        const float nextPanX = static_cast<float>(globalPanXSlider_->value());
        const float nextPanY = static_cast<float>(globalPanYSlider_->value());
        if (std::abs(nextPanX - f.panX) > 0.5f || std::abs(nextPanY - f.panY) > 0.5f) {
            f.freePosition = false;
        }
        f.mode = static_cast<VerticalFramingMode>(globalModeCombo_->currentData().toInt());
        f.panX = nextPanX;
        f.panY = nextPanY;
        f.zoom = static_cast<float>(globalZoomSpin_->value());
        f.bgColorHex = globalBgColorHex_;
        manager_->setGlobalFraming(f);
    };
    connect(globalModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, applyGlobal);
    connect(globalPanXSlider_, &QSlider::valueChanged, this, applyGlobal);
    connect(globalPanYSlider_, &QSlider::valueChanged, this, applyGlobal);
    connect(globalZoomSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, applyGlobal);

    vLay->addWidget(globalGroup);
    vLay->addStretch(1);
    tabs->addTab(tabVideo, i18n::tr("Vertical.Settings.TabVideo"));

    // --- Tab 2: Per-Input Overrides ---
    auto *tabInputs = new QWidget(tabs);
    auto *iLay = new QVBoxLayout(tabInputs);
    iLay->setSpacing(10);

    overridesProBanner_ = createProBanner(tabInputs, i18n::tr("License.Gate.VerticalOverrides"));
    iLay->addWidget(overridesProBanner_);

    overridesContent_ = new QWidget(tabInputs);
    auto *icLay = new QVBoxLayout(overridesContent_);
    icLay->setContentsMargins(0, 0, 0, 0);
    icLay->setSpacing(10);

    auto *iForm = new QFormLayout();
    overrideInputCombo_ = new QComboBox(overridesContent_);
    connect(overrideInputCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &VerticalSettingsDialog::loadSelectedInputOverride);
    iForm->addRow(i18n::tr("Vertical.Settings.SelectInput"), overrideInputCombo_);

    overrideEnableCheck_ = new QCheckBox(i18n::tr("Vertical.Settings.EnableOverride"), tabInputs);
    iForm->addRow(QString(), overrideEnableCheck_);

    overrideAltSceneCombo_ = new QComboBox(tabInputs);
    iForm->addRow(i18n::tr("Vertical.Settings.AltScene"), overrideAltSceneCombo_);

    overrideModeCombo_ = new QComboBox(tabInputs);
    overrideModeCombo_->addItem(i18n::tr("Vertical.Framing.CropFill"), static_cast<int>(VerticalFramingMode::CropFill));
    overrideModeCombo_->addItem(i18n::tr("Vertical.Framing.FitBlur"), static_cast<int>(VerticalFramingMode::FitBlur));
    overrideModeCombo_->addItem(i18n::tr("Vertical.Framing.FitSolid"), static_cast<int>(VerticalFramingMode::FitSolid));
    iForm->addRow(i18n::tr("Vertical.Settings.FramingMode"), overrideModeCombo_);

    iForm->addRow(i18n::tr("Vertical.PanX"), makeSliderRow(tabInputs, overridePanXSlider_, overridePanXLbl_));
    iForm->addRow(i18n::tr("Vertical.PanY"), makeSliderRow(tabInputs, overridePanYSlider_, overridePanYLbl_));

    overrideZoomSpin_ = new QDoubleSpinBox(tabInputs);
    overrideZoomSpin_->setRange(0.25, 3.0);
    overrideZoomSpin_->setSingleStep(0.05);
    overrideZoomSpin_->setSuffix(QStringLiteral("x"));
    iForm->addRow(i18n::tr("Vertical.Settings.Zoom"), overrideZoomSpin_);

    overrideBgColorBtn_ = new QPushButton(tabInputs);
    connect(overrideBgColorBtn_, &QPushButton::clicked, this, [this]() {
        pickColorForButton(overrideBgColorBtn_, overrideBgColorHex_);
        saveSelectedInputOverride();
    });
    iForm->addRow(i18n::tr("Vertical.Settings.BgColor"), overrideBgColorBtn_);

    icLay->addLayout(iForm);

    auto *ovHint = new QLabel(i18n::tr("Vertical.Settings.OverrideHint"), overridesContent_);
    ovHint->setObjectName(QStringLiteral("MutedLabel"));
    ovHint->setWordWrap(true);
    icLay->addWidget(ovHint);
    iLay->addWidget(overridesContent_);
    iLay->addStretch(1);

    connect(overrideEnableCheck_, &QCheckBox::toggled, this, &VerticalSettingsDialog::saveSelectedInputOverride);
    connect(overrideAltSceneCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &VerticalSettingsDialog::saveSelectedInputOverride);
    connect(overrideModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &VerticalSettingsDialog::saveSelectedInputOverride);
    connect(overridePanXSlider_, &QSlider::valueChanged, this, &VerticalSettingsDialog::saveSelectedInputOverride);
    connect(overridePanYSlider_, &QSlider::valueChanged, this, &VerticalSettingsDialog::saveSelectedInputOverride);
    connect(overrideZoomSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
            this, &VerticalSettingsDialog::saveSelectedInputOverride);

    tabs->addTab(tabInputs, i18n::tr("Vertical.Settings.TabInputs"));

    // --- Tab 3: Vertical DSKs & Independent Overlay ---
    auto *tabDsk = new QWidget(tabs);
    auto *dLay = new QVBoxLayout(tabDsk);
    dLay->setSpacing(10);

    auto *dskGroup = new QGroupBox(i18n::tr("Vertical.Settings.DskGroup"), tabDsk);
    auto *dskForm = new QFormLayout(dskGroup);

    auto *dskHint = new QLabel(i18n::tr("Vertical.Settings.DskHint"), dskGroup);
    dskHint->setObjectName(QStringLiteral("MutedLabel"));
    dskHint->setWordWrap(true);
    dskForm->addRow(dskHint);

    for (int i = 0; i < 4; ++i) {
        auto *row = new QHBoxLayout();
        row->setSpacing(6);

        auto *modeCombo = new QComboBox(dskGroup);
        modeCombo->addItem(i18n::tr("Vertical.DskMode.Disabled"), static_cast<int>(VerticalDskMode::Disabled));
        modeCombo->addItem(i18n::tr("Vertical.DskMode.Mirror"), static_cast<int>(VerticalDskMode::MirrorHorizontal));
        modeCombo->addItem(i18n::tr("Vertical.DskMode.Linked"), static_cast<int>(VerticalDskMode::LinkedVerticalInput));
        row->addWidget(modeCombo, 1);

        auto *linkedCombo = new QComboBox(dskGroup);
        linkedCombo->setMinimumWidth(140);
        row->addWidget(linkedCombo, 1);

        auto applyDsk = [this, i, modeCombo, linkedCombo]() {
            const auto mode = static_cast<VerticalDskMode>(modeCombo->currentData().toInt());
            linkedCombo->setEnabled(mode == VerticalDskMode::LinkedVerticalInput);
            if (syncing_ || !manager_) {
                return;
            }
            VerticalDskSlotConfig dc = manager_->dskSlotConfig(i);
            dc.mode = mode;
            dc.linkedSceneName = linkedCombo->currentData().toString();
            manager_->setDskSlotConfig(i, dc);
        };
        connect(modeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, applyDsk);
        connect(linkedCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, applyDsk);

        dskModeCombos_[static_cast<size_t>(i)] = modeCombo;
        dskLinkedCombos_[static_cast<size_t>(i)] = linkedCombo;
        dskForm->addRow(i18n::trFmt("Common.DskN", i + 1), row);
    }
    dLay->addWidget(dskGroup);

    overlayGroup_ = new QGroupBox(i18n::tr("Vertical.Settings.OverlayGroup"), tabDsk);
    auto *ovForm = new QFormLayout(overlayGroup_);
    overlaySceneCombo_ = new QComboBox(overlayGroup_);
    connect(overlaySceneCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (!syncing_ && manager_) {
            manager_->setIndependentOverlayScene(overlaySceneCombo_->currentData().toString());
        }
    });
    ovForm->addRow(i18n::tr("Vertical.Settings.OverlayScene"), overlaySceneCombo_);

    overlayActiveCheck_ = new QCheckBox(i18n::tr("Vertical.Settings.OverlayActive"), overlayGroup_);
    connect(overlayActiveCheck_, &QCheckBox::toggled, this, [this](bool checked) {
        if (!syncing_ && manager_) {
            manager_->setIndependentOverlayActive(checked);
        }
    });
    ovForm->addRow(QString(), overlayActiveCheck_);
    dLay->addWidget(overlayGroup_);

    dskProBanner_ = createProBanner(tabDsk, i18n::tr("License.Gate.VerticalOverlay") + QStringLiteral(" ") +
                                                i18n::tr("License.Gate.VerticalDsk34"));
    dLay->addWidget(dskProBanner_);
    dLay->addStretch(1);

    tabs->addTab(tabDsk, i18n::tr("Vertical.Settings.TabDsk"));

    // --- Tab 4: Recording ---
    auto *tabRecScroll = new QScrollArea(tabs);
    tabRecScroll->setWidgetResizable(true);
    tabRecScroll->setFrameShape(QFrame::NoFrame);
    tabRecScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto *tabRec = new QWidget(tabRecScroll);
    auto *rLay = new QVBoxLayout(tabRec);
    rLay->setContentsMargins(6, 6, 10, 6);
    rLay->setSpacing(10);

    recProBanner_ = createProBanner(tabRec, i18n::tr("License.Gate.VerticalRec"));
    rLay->addWidget(recProBanner_);

    recActiveWarnLabel_ = new QLabel(i18n::tr("Vertical.Rec.ActiveWarn"), tabRec);
    recActiveWarnLabel_->setWordWrap(true);
    recActiveWarnLabel_->setStyleSheet(QStringLiteral("color: %1; font-size: 11px;")
                                           .arg(ThemeStyle::tokens().logDangerColor.name()));
    recActiveWarnLabel_->hide();
    rLay->addWidget(recActiveWarnLabel_);

    recFileGroup_ = new QGroupBox(i18n::tr("Vertical.Rec.FileGroup"), tabRec);
    auto *recFileGroup = recFileGroup_;
    recFileGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    auto *recFileForm = new QFormLayout(recFileGroup);

    recFormatCombo_ = new QComboBox(recFileGroup);
    recFormatCombo_->addItem(i18n::tr("Vertical.Rec.FormatHybridMp4"), static_cast<int>(VerticalRecordFormat::HybridMp4));
    recFormatCombo_->addItem(i18n::tr("Vertical.Rec.FormatMkv"), static_cast<int>(VerticalRecordFormat::Mkv));
    recFormatCombo_->addItem(i18n::tr("Vertical.Rec.FormatMp4"), static_cast<int>(VerticalRecordFormat::Mp4));
    recFileForm->addRow(i18n::tr("Vertical.Rec.FormatLabel"), recFormatCombo_);

    auto *dirRow = new QHBoxLayout();
    dirRow->setSpacing(6);
    recDirEdit_ = new QLineEdit(recFileGroup);
    recDirEdit_->setPlaceholderText(i18n::tr("Vertical.Rec.DirPlaceholder"));
    dirRow->addWidget(recDirEdit_, 1);

    auto *browseBtn = new QPushButton(i18n::tr("Vertical.Rec.BrowseBtn"), recFileGroup);
    connect(browseBtn, &QPushButton::clicked, this, [this]() {
        const QString startDir = !recDirEdit_->text().trimmed().isEmpty()
            ? recDirEdit_->text().trimmed()
            : (manager_ ? manager_->resolvedRecordDirectory() : QString());
        const QString picked = QFileDialog::getExistingDirectory(
            this, i18n::tr("Vertical.Rec.BrowseTitle"), startDir);
        if (!picked.isEmpty()) {
            recDirEdit_->setText(picked);
            saveRecordingConfig();
        }
    });
    dirRow->addWidget(browseBtn);

    auto *openDirBtn = new QPushButton(i18n::tr("Vertical.Rec.OpenDirBtn"), recFileGroup);
    connect(openDirBtn, &QPushButton::clicked, this, [this]() {
        const QString target = !recDirEdit_->text().trimmed().isEmpty()
            ? recDirEdit_->text().trimmed()
            : (manager_ ? manager_->resolvedRecordDirectory() : QString());
        if (!target.isEmpty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(target));
        }
    });
    dirRow->addWidget(openDirBtn);
    recFileForm->addRow(i18n::tr("Vertical.Rec.DirLabel"), dirRow);

    recPrefixEdit_ = new QLineEdit(recFileGroup);
    recPrefixEdit_->setPlaceholderText(QStringLiteral("Vertical_"));
    recFileForm->addRow(i18n::tr("Vertical.Rec.PrefixLabel"), recPrefixEdit_);

    recPreviewNameLabel_ = new QLabel(recFileGroup);
    recPreviewNameLabel_->setObjectName(QStringLiteral("DialogSubtitle"));
    recFileForm->addRow(QString(), recPreviewNameLabel_);

    recSyncMainCheck_ = new QCheckBox(i18n::tr("Vertical.Rec.SyncMainCheck"), recFileGroup);
    recSyncMainCheck_->setToolTip(i18n::tr("Vertical.Rec.SyncMainTip"));
    recFileForm->addRow(QString(), recSyncMainCheck_);

    auto *recLayersRow = new QHBoxLayout();
    recLayersRow->setSpacing(4);
    for (int d = 0; d < 4; ++d) {
        auto *btn = new QPushButton(QString::number(d + 1), recFileGroup);
        btn->setObjectName(QStringLiteral("DskToggleBtn"));
        btn->setCheckable(true);
        btn->setChecked(true);
        btn->setFixedSize(32, 26);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(i18n::trFmt("Vertical.Rec.DskToggleTip", d + 1));
        connect(btn, &QPushButton::toggled, this, [this](bool) {
            if (!syncing_) {
                updateRecModeUi();
                saveRecordingConfig();
            }
        });
        recDskBtns_[static_cast<size_t>(d)] = btn;
        recLayersRow->addWidget(btn);
    }
    recOverlayBtn_ = new QPushButton(i18n::tr("VideoOutputs.OverlayShort"), recFileGroup);
    recOverlayBtn_->setObjectName(QStringLiteral("DskToggleBtn"));
    recOverlayBtn_->setCheckable(true);
    recOverlayBtn_->setChecked(true);
    recOverlayBtn_->setFixedSize(36, 26);
    recOverlayBtn_->setCursor(Qt::PointingHandCursor);
    recOverlayBtn_->setToolTip(i18n::tr("Vertical.Rec.OverlayToggleTip"));
    connect(recOverlayBtn_, &QPushButton::toggled, this, [this](bool) {
        if (!syncing_) {
            updateRecModeUi();
            saveRecordingConfig();
        }
    });
    recLayersRow->addWidget(recOverlayBtn_);
    recLayersRow->addStretch(1);
    recFileForm->addRow(i18n::tr("Vertical.Rec.LayersLabel"), recLayersRow);

    rLay->addWidget(recFileGroup);

    recEncGroup_ = new QGroupBox(i18n::tr("Vertical.Rec.EncoderGroup"), tabRec);
    auto *recEncGroup = recEncGroup_;
    recEncGroup->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    auto *recEncLay = new QVBoxLayout(recEncGroup);
    recEncLay->setSpacing(6);

    auto *modeForm = new QFormLayout();
    recEncoderModeCombo_ = new QComboBox(recEncGroup);
    recEncoderModeCombo_->addItem(i18n::tr("Vertical.Rec.ModeDedicated"),
                                  static_cast<int>(VerticalRecordEncoderMode::Dedicated));
    recEncoderModeCombo_->addItem(i18n::tr("Vertical.Rec.ModeSharedVerticalPool"),
                                  static_cast<int>(VerticalRecordEncoderMode::SharedVerticalStreamPool));
    modeForm->addRow(i18n::tr("Vertical.Rec.EncoderModeLabel"), recEncoderModeCombo_);
    recEncLay->addLayout(modeForm);

    recEncoderModeHint_ = new QLabel(recEncGroup);
    recEncoderModeHint_->setObjectName(QStringLiteral("DialogSubtitle"));
    recEncoderModeHint_->setWordWrap(true);
    recEncoderModeHint_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    recEncLay->addWidget(recEncoderModeHint_);

    recDedicatedBox_ = new QWidget(recEncGroup);
    recDedicatedBox_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    auto *dedForm = new QFormLayout(recDedicatedBox_);
    dedForm->setContentsMargins(0, 4, 0, 0);
    dedForm->setSpacing(6);

    auto *encRow = new QHBoxLayout();
    encRow->setSpacing(6);
    recVideoEncoderCombo_ = new QComboBox(recDedicatedBox_);
    encRow->addWidget(recVideoEncoderCombo_, 1);

    recAdvancedEncBtn_ = new QPushButton(i18n::tr("EncoderProps.AdvancedBtn"), recDedicatedBox_);
    recAdvancedEncBtn_->setCursor(Qt::PointingHandCursor);
    connect(recAdvancedEncBtn_, &QPushButton::clicked, this, [this]() {
        const QString id = recVideoEncoderCombo_->currentData().toString();
        if (id.isEmpty() || id == QLatin1String("auto")) {
            return;
        }
        ObsEncoderPropsDialog dlg(
            id,
            recVideoEncoderCombo_->currentText(),
            recEncoderSettingsJson_,
            recVideoBitrateSpin_->value(),
            recKeyintSpin_->value(),
            this);
        if (dlg.exec() == QDialog::Accepted) {
            recEncoderSettingsJson_ = dlg.resultJson();
            {
                const QSignalBlocker b1(recVideoBitrateSpin_);
                const QSignalBlocker b2(recKeyintSpin_);
                recVideoBitrateSpin_->setValue(dlg.resultBitrateKbps(recVideoBitrateSpin_->value()));
                recKeyintSpin_->setValue(dlg.resultKeyintSec(recKeyintSpin_->value()));
            }
            updateRecAdvancedButton();
            saveRecordingConfig();
        }
    });
    encRow->addWidget(recAdvancedEncBtn_);
    dedForm->addRow(i18n::tr("Multistream.VideoEncoderLabel"), encRow);

    recVideoBitrateSpin_ = new QSpinBox(recDedicatedBox_);
    recVideoBitrateSpin_->setRange(500, 50000);
    recVideoBitrateSpin_->setSingleStep(500);
    dedForm->addRow(i18n::tr("Multistream.VideoBitrateLabel"), recVideoBitrateSpin_);

    recKeyintSpin_ = new QSpinBox(recDedicatedBox_);
    recKeyintSpin_->setRange(1, 10);
    dedForm->addRow(i18n::tr("Multistream.KeyframeLabel"), recKeyintSpin_);

    recScaleCombo_ = new QComboBox(recDedicatedBox_);
    recScaleCombo_->addItem(i18n::tr("Vertical.Rec.ScaleSameAsCanvas"), QSize(0, 0));
    recScaleCombo_->addItem(QStringLiteral("1080x1920"), QSize(1080, 1920));
    recScaleCombo_->addItem(QStringLiteral("720x1280"), QSize(720, 1280));
    recScaleCombo_->addItem(QStringLiteral("540x960"), QSize(540, 960));
    dedForm->addRow(i18n::tr("Multistream.ResolutionLabel"), recScaleCombo_);

    recAudioBusCombo_ = new QComboBox(recDedicatedBox_);
    recAudioBusCombo_->addItem(i18n::tr("AudioBus.BusMFull"), 0);
    recAudioBusCombo_->addItem(i18n::tr("AudioBus.BusA"), 1);
    recAudioBusCombo_->addItem(i18n::tr("AudioBus.BusB"), 2);
    recAudioBusCombo_->addItem(i18n::tr("AudioBus.BusC"), 3);
    recAudioBusCombo_->addItem(i18n::tr("AudioBus.BusD"), 4);
    recAudioBusCombo_->addItem(i18n::tr("AudioBus.BusE"), 5);
    dedForm->addRow(i18n::tr("Multistream.AudioBusLabel"), recAudioBusCombo_);

    recAudioBitrateCombo_ = new QComboBox(recDedicatedBox_);
    for (int br : {96, 128, 160, 192, 256, 320}) {
        recAudioBitrateCombo_->addItem(QStringLiteral("%1 kbps").arg(br), br);
    }
    dedForm->addRow(i18n::tr("Multistream.AudioBitrateLabel"), recAudioBitrateCombo_);

    recEncLay->addWidget(recDedicatedBox_);
    rLay->addWidget(recEncGroup);
    rLay->addStretch(1);

    connect(recFormatCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (syncing_) {
            return;
        }
        repopulateRecEncoderCombo(recVideoEncoderCombo_->currentData().toString());
        updateRecPrefixPreview();
        saveRecordingConfig();
    });
    connect(recDirEdit_, &QLineEdit::editingFinished, this, &VerticalSettingsDialog::saveRecordingConfig);
    connect(recPrefixEdit_, &QLineEdit::textChanged, this, [this]() {
        updateRecPrefixPreview();
    });
    connect(recPrefixEdit_, &QLineEdit::editingFinished, this, &VerticalSettingsDialog::saveRecordingConfig);
    connect(recSyncMainCheck_, &QCheckBox::toggled, this, &VerticalSettingsDialog::saveRecordingConfig);
    connect(recEncoderModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateRecModeUi();
        saveRecordingConfig();
    });
    connect(recVideoEncoderCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        if (syncing_) {
            return;
        }
        const QString id = recVideoEncoderCombo_->currentData().toString();
        if (id != recLastEncoderId_) {
            recEncoderSettingsJson_.clear();
            recLastEncoderId_ = id;
        }
        updateRecAdvancedButton();
        saveRecordingConfig();
    });
    auto syncRecBasicAndSave = [this]() {
        if (syncing_) {
            return;
        }
        if (!recEncoderSettingsJson_.trimmed().isEmpty()) {
            recEncoderSettingsJson_ = ObsEncoderPropsDialog::syncBasicFieldsIntoJson(
                recEncoderSettingsJson_, recVideoBitrateSpin_->value(), recKeyintSpin_->value());
        }
        saveRecordingConfig();
    };
    connect(recVideoBitrateSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, syncRecBasicAndSave);
    connect(recKeyintSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, syncRecBasicAndSave);
    connect(recScaleCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &VerticalSettingsDialog::saveRecordingConfig);
    connect(recAudioBusCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &VerticalSettingsDialog::saveRecordingConfig);
    connect(recAudioBitrateCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, &VerticalSettingsDialog::saveRecordingConfig);

    tabRecScroll->setWidget(tabRec);
    tabs->addTab(tabRecScroll, i18n::tr("Vertical.Settings.TabRecording"));
    root->addWidget(tabs, 1);

    auto *footer = new QHBoxLayout();
    footer->addStretch(1);
    auto *closeBtn = new QPushButton(i18n::tr("Common.Close"), this);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footer->addWidget(closeBtn);
    root->addLayout(footer);
}

void VerticalSettingsDialog::syncFromManager()
{
    if (!manager_) {
        return;
    }
    syncing_ = true;

    const VerticalProgramConfig cfg = manager_->config();
    widthSpin_->setValue(cfg.width);
    heightSpin_->setValue(cfg.height);

    int presetIdx = resPresetCombo_->findData(QSize(cfg.width, cfg.height));
    if (presetIdx < 0) {
        presetIdx = resPresetCombo_->findData(QSize(0, 0));
    }
    if (presetIdx >= 0) {
        resPresetCombo_->setCurrentIndex(presetIdx);
    }

    const int gmIdx = globalModeCombo_->findData(static_cast<int>(cfg.globalFraming.mode));
    if (gmIdx >= 0) {
        globalModeCombo_->setCurrentIndex(gmIdx);
    }
    globalPanXSlider_->setValue(static_cast<int>(std::lround(cfg.globalFraming.panX)));
    globalPanYSlider_->setValue(static_cast<int>(std::lround(cfg.globalFraming.panY)));
    globalZoomSpin_->setValue(static_cast<double>(cfg.globalFraming.zoom));
    globalBgColorHex_ = cfg.globalFraming.bgColorHex;
    updateColorButtonStyle(globalBgColorBtn_, globalBgColorHex_);

    const QStringList scenes = manager_->availableSceneNames();

    auto populateSceneCombo = [&](QComboBox *combo, bool allowNone, const QString &current) {
        combo->clear();
        if (allowNone) {
            combo->addItem(i18n::tr("Common.NoneParen"), QString());
        }
        for (const QString &name : scenes) {
            combo->addItem(name, name);
        }
        if (!current.isEmpty() && !scenes.contains(current)) {
            combo->addItem(current, current);
        }
        const int idx = combo->findData(current);
        if (idx >= 0) {
            combo->setCurrentIndex(idx);
        }
    };

    const QString prevOvInput = overrideInputCombo_->currentData().toString();
    const QString defaultOvInput = !prevOvInput.isEmpty() ? prevOvInput : manager_->activeProgramSceneName();
    populateSceneCombo(overrideInputCombo_, false, defaultOvInput);
    populateSceneCombo(overrideAltSceneCombo_, true, QString());

    for (int i = 0; i < 4; ++i) {
        const VerticalDskSlotConfig dc = cfg.dskSlots[static_cast<size_t>(i)];
        const int mIdx = dskModeCombos_[static_cast<size_t>(i)]->findData(static_cast<int>(dc.mode));
        if (mIdx >= 0) {
            dskModeCombos_[static_cast<size_t>(i)]->setCurrentIndex(mIdx);
        }
        populateSceneCombo(dskLinkedCombos_[static_cast<size_t>(i)], true, dc.linkedSceneName);
        dskLinkedCombos_[static_cast<size_t>(i)]->setEnabled(dc.mode == VerticalDskMode::LinkedVerticalInput);
    }

    populateSceneCombo(overlaySceneCombo_, true, cfg.independentOverlaySceneName);
    overlayActiveCheck_->setChecked(cfg.independentOverlayActive);

    // Tab 4: Recording
    const VerticalRecordConfig &rc = cfg.recordConfig;
    const int fmtIdx = recFormatCombo_->findData(static_cast<int>(rc.format));
    recFormatCombo_->setCurrentIndex(fmtIdx >= 0 ? fmtIdx : 0);
    recDirEdit_->setText(rc.outputDirectory);
    recPrefixEdit_->setText(rc.filenamePrefix);
    recSyncMainCheck_->setChecked(rc.syncWithMainRecording);
    for (int d = 0; d < 4; ++d) {
        if (recDskBtns_[static_cast<size_t>(d)]) {
            recDskBtns_[static_cast<size_t>(d)]->setChecked((rc.dskMask & (1u << d)) != 0);
        }
    }
    if (recOverlayBtn_) {
        recOverlayBtn_->setChecked(rc.includeOverlay);
    }

    const int rmIdx = recEncoderModeCombo_->findData(static_cast<int>(rc.encoderMode));
    recEncoderModeCombo_->setCurrentIndex(rmIdx >= 0 ? rmIdx : 0);

    repopulateRecEncoderCombo(rc.videoEncoderId);
    recLastEncoderId_ = recVideoEncoderCombo_->currentData().toString();
    recEncoderSettingsJson_ = (recLastEncoderId_ == QLatin1String("auto"))
        ? QString()
        : rc.videoEncoderSettingsJson.trimmed();

    recVideoBitrateSpin_->setValue(std::clamp(rc.videoBitrateKbps, 500, 50000));
    recKeyintSpin_->setValue(std::clamp(rc.keyintSec, 1, 10));
    const QSize targetSz = (rc.scaleWidth > 0 && rc.scaleHeight > 0) ? QSize(rc.scaleWidth, rc.scaleHeight) : QSize(0, 0);
    const int scIdx = recScaleCombo_->findData(targetSz);
    recScaleCombo_->setCurrentIndex(scIdx >= 0 ? scIdx : 0);
    const int busIdx = recAudioBusCombo_->findData(std::clamp(rc.audioBus, 0, 5));
    recAudioBusCombo_->setCurrentIndex(busIdx >= 0 ? busIdx : 0);
    const int abIdx = recAudioBitrateCombo_->findData(rc.audioBitrateKbps);
    recAudioBitrateCombo_->setCurrentIndex(abIdx >= 0 ? abIdx : 3);

    syncing_ = false;
    updateRecModeUi();
    updateRecPrefixPreview();
    updateRecAdvancedButton();
    updateResolutionLockUi();
    loadSelectedInputOverride();
    applyLicenseGatingUi();
}

QFrame *VerticalSettingsDialog::createProBanner(QWidget *parent, const QString &message)
{
    auto *banner = new QFrame(parent);
    banner->setObjectName(QStringLiteral("VerticalProBanner"));
    banner->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    auto *lay = new QHBoxLayout(banner);
    lay->setContentsMargins(10, 7, 10, 7);
    lay->setSpacing(8);

    auto *lbl = new QLabel(message, banner);
    lbl->setWordWrap(true);
    lay->addWidget(lbl, 1);

    auto *btn = new QPushButton(i18n::tr("License.UpgradeBtn"), banner);
    btn->setCursor(Qt::PointingHandCursor);
    connect(btn, &QPushButton::clicked, this, [this, message]() {
        LicenseDialog::showForFeature(this, message);
    });
    lay->addWidget(btn, 0);
    return banner;
}

void VerticalSettingsDialog::applyLicenseGatingUi()
{
    const bool pro = manager_ && manager_->hasProVerticalCapabilities();

    if (overridesProBanner_) {
        overridesProBanner_->setVisible(!pro);
    }
    if (overridesContent_) {
        overridesContent_->setEnabled(pro);
    }

    for (int i = 2; i < 4; ++i) {
        if (dskModeCombos_[static_cast<size_t>(i)]) {
            dskModeCombos_[static_cast<size_t>(i)]->setEnabled(pro);
            dskModeCombos_[static_cast<size_t>(i)]->setToolTip(
                pro ? QString() : i18n::tr("License.Gate.VerticalDsk34"));
        }
        if (dskLinkedCombos_[static_cast<size_t>(i)]) {
            const bool linked = manager_ &&
                manager_->dskSlotConfig(i).mode == VerticalDskMode::LinkedVerticalInput;
            dskLinkedCombos_[static_cast<size_t>(i)]->setEnabled(pro && linked);
            dskLinkedCombos_[static_cast<size_t>(i)]->setToolTip(
                pro ? QString() : i18n::tr("License.Gate.VerticalDsk34"));
        }
    }
    if (overlayGroup_) {
        overlayGroup_->setEnabled(pro);
        overlayGroup_->setToolTip(pro ? QString() : i18n::tr("License.Gate.VerticalOverlay"));
    }
    if (dskProBanner_) {
        dskProBanner_->setVisible(!pro);
    }

    if (recProBanner_) {
        recProBanner_->setVisible(!pro);
    }
    if (recFileGroup_) {
        recFileGroup_->setEnabled(pro);
    }
    if (recEncGroup_) {
        recEncGroup_->setEnabled(pro);
    }
}

void VerticalSettingsDialog::repopulateRecEncoderCombo(const QString &desiredId)
{
    if (!recVideoEncoderCombo_ || !recFormatCombo_) {
        return;
    }
    const QSignalBlocker b(recVideoEncoderCombo_);
    const auto fmt = static_cast<VerticalRecordFormat>(recFormatCombo_->currentData().toInt());
    recVideoEncoderCombo_->clear();
    recVideoEncoderCombo_->addItem(i18n::tr("Multistream.EncoderAuto"), QStringLiteral("auto"));
    for (const auto &opt : VerticalProgramManager::availableRecordVideoEncoders(fmt)) {
        recVideoEncoderCombo_->addItem(opt.displayName, opt.id);
    }
    const int idx = recVideoEncoderCombo_->findData(desiredId);
    recVideoEncoderCombo_->setCurrentIndex(idx >= 0 ? idx : 0);
}

bool VerticalSettingsDialog::isRecCustomLayerMask() const
{
    for (int d = 0; d < 4; ++d) {
        if (recDskBtns_[static_cast<size_t>(d)] && !recDskBtns_[static_cast<size_t>(d)]->isChecked()) {
            return true;
        }
    }
    if (recOverlayBtn_ && !recOverlayBtn_->isChecked()) {
        return true;
    }
    return false;
}

void VerticalSettingsDialog::updateRecModeUi()
{
    if (!recEncoderModeCombo_ || !recDedicatedBox_ || !recEncoderModeHint_) {
        return;
    }
    if (isRecCustomLayerMask()) {
        recEncoderModeCombo_->setEnabled(false);
        recDedicatedBox_->setVisible(true);
        recEncoderModeHint_->setText(i18n::tr("Vertical.Rec.ModeHintCleanFeedForced"));
        recDedicatedBox_->updateGeometry();
        if (QWidget *p = recDedicatedBox_->parentWidget()) {
            p->updateGeometry();
        }
        return;
    }
    recEncoderModeCombo_->setEnabled(true);
    const auto mode = static_cast<VerticalRecordEncoderMode>(recEncoderModeCombo_->currentData().toInt());
    const bool dedicated = (mode == VerticalRecordEncoderMode::Dedicated);
    recDedicatedBox_->setVisible(dedicated);
    recEncoderModeHint_->setText(dedicated
        ? i18n::tr("Vertical.Rec.ModeHintDedicated")
        : i18n::tr("Vertical.Rec.ModeHintSharedPool"));
    recDedicatedBox_->updateGeometry();
    if (QWidget *p = recDedicatedBox_->parentWidget()) {
        p->updateGeometry();
    }
}

void VerticalSettingsDialog::updateRecPrefixPreview()
{
    if (!recPreviewNameLabel_ || !recFormatCombo_ || !recPrefixEdit_) {
        return;
    }
    const auto fmt = static_cast<VerticalRecordFormat>(recFormatCombo_->currentData().toInt());
    const QString ext = (fmt == VerticalRecordFormat::Mkv) ? QStringLiteral("mkv") : QStringLiteral("mp4");
    QString prefix = recPrefixEdit_->text().trimmed();
    if (prefix.isEmpty()) {
        prefix = QStringLiteral("Vertical_");
    }
    const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd_HH-mm-ss"));
    recPreviewNameLabel_->setText(
        i18n::trFmt("Vertical.Rec.PreviewFmt", QStringLiteral("%1%2.%3").arg(prefix, stamp, ext)));
}

void VerticalSettingsDialog::updateRecAdvancedButton()
{
    if (!recVideoEncoderCombo_ || !recAdvancedEncBtn_) {
        return;
    }
    const QString id = recVideoEncoderCombo_->currentData().toString();
    const bool isAuto = (id.isEmpty() || id == QLatin1String("auto"));
    recAdvancedEncBtn_->setEnabled(!isAuto);
    recAdvancedEncBtn_->setText(!isAuto && !recEncoderSettingsJson_.trimmed().isEmpty()
                                    ? i18n::tr("EncoderProps.AdvancedBtnCustom")
                                    : i18n::tr("EncoderProps.AdvancedBtn"));
    recAdvancedEncBtn_->setToolTip(isAuto
                                       ? i18n::tr("EncoderProps.SelectSpecificEncoderTip")
                                       : i18n::tr("EncoderProps.AdvancedTip"));
}

void VerticalSettingsDialog::updateResolutionLockUi()
{
    if (!manager_) {
        return;
    }
    const bool locked = manager_->hasActiveOutputs();
    if (resPresetCombo_) resPresetCombo_->setEnabled(!locked);
    if (widthSpin_) widthSpin_->setEnabled(!locked);
    if (heightSpin_) heightSpin_->setEnabled(!locked);
    if (applyResBtn_) applyResBtn_->setEnabled(!locked);
    if (resLockLabel_) resLockLabel_->setVisible(locked);
    if (recActiveWarnLabel_) {
        recActiveWarnLabel_->setVisible(manager_->isRecordingActive());
    }
}

void VerticalSettingsDialog::saveRecordingConfig()
{
    if (syncing_ || !manager_) {
        return;
    }
    VerticalRecordConfig rc;
    rc.format = static_cast<VerticalRecordFormat>(recFormatCombo_->currentData().toInt());
    rc.outputDirectory = recDirEdit_->text().trimmed();
    rc.filenamePrefix = recPrefixEdit_->text().trimmed();
    rc.syncWithMainRecording = recSyncMainCheck_->isChecked();
    rc.encoderMode = static_cast<VerticalRecordEncoderMode>(recEncoderModeCombo_->currentData().toInt());
    rc.videoEncoderId = recVideoEncoderCombo_->currentData().toString();
    rc.videoBitrateKbps = recVideoBitrateSpin_->value();
    rc.keyintSec = recKeyintSpin_->value();
    const QSize sz = recScaleCombo_->currentData().toSize();
    rc.scaleWidth = sz.width();
    rc.scaleHeight = sz.height();
    rc.audioBus = recAudioBusCombo_->currentData().toInt();
    rc.audioBitrateKbps = recAudioBitrateCombo_->currentData().toInt();
    rc.videoEncoderSettingsJson = (rc.videoEncoderId == QLatin1String("auto"))
        ? QString()
        : recEncoderSettingsJson_.trimmed();
    uint8_t dskMask = 0;
    for (int d = 0; d < 4; ++d) {
        if (recDskBtns_[static_cast<size_t>(d)] && recDskBtns_[static_cast<size_t>(d)]->isChecked()) {
            dskMask |= static_cast<uint8_t>(1u << d);
        }
    }
    rc.dskMask = dskMask;
    rc.includeOverlay = recOverlayBtn_ ? recOverlayBtn_->isChecked() : true;
    manager_->setRecordConfig(rc);
}

void VerticalSettingsDialog::loadSelectedInputOverride()
{
    if (!manager_) {
        return;
    }
    const QString sceneName = overrideInputCombo_->currentData().toString();
    const VerticalInputOverride ov = manager_->inputOverride(sceneName);

    const bool prevSync = syncing_;
    syncing_ = true;

    overrideEnableCheck_->setChecked(ov.enabled);
    const int altIdx = overrideAltSceneCombo_->findData(ov.alternateSceneName);
    overrideAltSceneCombo_->setCurrentIndex(altIdx >= 0 ? altIdx : 0);

    const int mIdx = overrideModeCombo_->findData(static_cast<int>(ov.framing.mode));
    if (mIdx >= 0) {
        overrideModeCombo_->setCurrentIndex(mIdx);
    }
    overridePanXSlider_->setValue(static_cast<int>(std::lround(ov.framing.panX)));
    overridePanYSlider_->setValue(static_cast<int>(std::lround(ov.framing.panY)));
    overrideZoomSpin_->setValue(static_cast<double>(ov.framing.zoom));
    overrideBgColorHex_ = ov.framing.bgColorHex;
    updateColorButtonStyle(overrideBgColorBtn_, overrideBgColorHex_);

    const bool en = ov.enabled && !sceneName.isEmpty();
    overrideAltSceneCombo_->setEnabled(en);
    overrideModeCombo_->setEnabled(en);
    overridePanXSlider_->setEnabled(en);
    overridePanYSlider_->setEnabled(en);
    overrideZoomSpin_->setEnabled(en);
    overrideBgColorBtn_->setEnabled(en);

    syncing_ = prevSync;
}

void VerticalSettingsDialog::saveSelectedInputOverride()
{
    if (syncing_ || !manager_) {
        return;
    }
    const QString sceneName = overrideInputCombo_->currentData().toString();
    if (sceneName.isEmpty()) {
        return;
    }
    const bool en = overrideEnableCheck_->isChecked();
    overrideAltSceneCombo_->setEnabled(en);
    overrideModeCombo_->setEnabled(en);
    overridePanXSlider_->setEnabled(en);
    overridePanYSlider_->setEnabled(en);
    overrideZoomSpin_->setEnabled(en);
    overrideBgColorBtn_->setEnabled(en);

    VerticalInputOverride ov = manager_->inputOverride(sceneName);
    const float nextPanX = static_cast<float>(overridePanXSlider_->value());
    const float nextPanY = static_cast<float>(overridePanYSlider_->value());
    if (std::abs(nextPanX - ov.framing.panX) > 0.5f || std::abs(nextPanY - ov.framing.panY) > 0.5f) {
        ov.framing.freePosition = false;
    }
    ov.enabled = en;
    ov.alternateSceneName = overrideAltSceneCombo_->currentData().toString();
    ov.framing.mode = static_cast<VerticalFramingMode>(overrideModeCombo_->currentData().toInt());
    ov.framing.panX = nextPanX;
    ov.framing.panY = nextPanY;
    ov.framing.zoom = static_cast<float>(overrideZoomSpin_->value());
    ov.framing.bgColorHex = overrideBgColorHex_;
    manager_->setInputOverride(sceneName, ov);
}
