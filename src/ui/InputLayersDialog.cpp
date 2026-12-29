#include "ui/InputLayersDialog.hpp"
#include "core/I18n.hpp"
#include "ui/SourcePreviewWidget.hpp"
#include "ui/ThemeStyle.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace i18n = obs_inputswitcher::i18n;

InputLayersDialog::InputLayersDialog(const OBSWeakSource &inputSceneWeak, QWidget *parent)
    : QDialog(parent)
{
    setWindowModality(Qt::NonModal);
    setAttribute(Qt::WA_DeleteOnClose, true);

    layerManager_ = new InputLayerManager(inputSceneWeak, this);
    sourceOptions_ = layerManager_->availableSources();

    setWindowTitle(i18n::trFmt("Layers.WindowTitle", layerManager_->inputName()));
    ThemeStyle::applyAppIcon(this);
    setMinimumSize(760, 440);
    resize(940, 560);

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    connect(layerManager_, &InputLayerManager::layersChanged,
            this, &InputLayersDialog::syncUiFromManager);
    syncUiFromManager();
}

void InputLayersDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void InputLayersDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors ok = ThemeStyle::badge(t, ThemeStyle::Tone::Success);

    QString qss = ThemeStyle::dialogBaseQss(t);
    qss += QStringLiteral(
        "QFrame#LayerRowFrame { background-color: %1; border: 1px solid %2; border-radius: 4px; }"
        "QPushButton#TemplateBtn { background-color: %3; border-color: %4; color: %5; }"
        "QPushButton#TemplateBtn:hover:enabled { background-color: %6; color: %7; }"
        "QPushButton#LayerSelectBtn { font-size: 10px; padding: 2px 4px; }"
        "QPushButton#LayerSelectBtn:checked { background-color: %6; border-color: %8; color: %7; }"
        "QPushButton#LayerVisBtn { font-size: 9px; font-weight: 700; padding: 1px 2px; }"
        "QPushButton#LayerVisBtn:checked { background-color: %9; border-color: %10; color: %11; }"
    ).arg(t.bgSurface, t.borderSubtle, t.accentSubtleBg, t.accentSubtleBorder, t.accentSubtleFg,
          t.accent, t.accentText, t.accentBorder, ok.bg)
     .arg(ok.border, ok.fg);

    setStyleSheet(qss);
}

OBSWeakSource InputLayersDialog::inputSceneWeak() const
{
    return layerManager_ ? layerManager_->inputSceneWeak() : OBSWeakSource();
}

void InputLayersDialog::setupUi()
{
    auto *rootLayout = new QVBoxLayout(this);
    rootLayout->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                                   ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    rootLayout->setSpacing(10);

    // Cabeçalho + Templates MultiView rápidos
    auto *topBar = new QHBoxLayout();
    topBar->setSpacing(8);

    auto *titleLabel = new QLabel(
        i18n::trFmt("Layers.HeaderTitle", layerManager_->inputName()), this);
    titleLabel->setObjectName(QStringLiteral("DialogTitle"));
    titleLabel->setMinimumWidth(0);
    titleLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    titleLabel->setToolTip(titleLabel->text());
    topBar->addWidget(titleLabel, 1);

    auto *tplLabel = new QLabel(i18n::tr("Layers.TemplatesLabel"), this);
    tplLabel->setObjectName(QStringLiteral("MutedLabel"));
    topBar->addWidget(tplLabel);

    auto addTplBtn = [this, topBar](const QString &label, MultiViewTemplate tmpl, const QString &tip) {
        auto *btn = new QPushButton(label, this);
        btn->setObjectName(QStringLiteral("TemplateBtn"));
        btn->setCursor(Qt::PointingHandCursor);
        btn->setToolTip(tip);
        connect(btn, &QPushButton::clicked, this, [this, tmpl]() {
            if (layerManager_ && layerManager_->applyMultiViewTemplate(tmpl)) {
                emit layersModified();
            }
        });
        topBar->addWidget(btn);
    };

    addTplBtn(i18n::tr("Layers.Template.Full"), MultiViewTemplate::SingleFull, i18n::tr("Layers.Template.FullTip"));
    addTplBtn(i18n::tr("Layers.Template.Pip"), MultiViewTemplate::PipBottomRight, i18n::tr("Layers.Template.PipTip"));
    addTplBtn(i18n::tr("Layers.Template.Split2Up"), MultiViewTemplate::Split2Up, i18n::tr("Layers.Template.Split2UpTip"));
    addTplBtn(i18n::tr("Layers.Template.ThreeUp"), MultiViewTemplate::Layout3Up, i18n::tr("Layers.Template.ThreeUpTip"));
    addTplBtn(i18n::tr("Layers.Template.Grid4Up"), MultiViewTemplate::Grid4Up, i18n::tr("Layers.Template.Grid4UpTip"));

    rootLayout->addLayout(topBar);

    // Corpo principal: Esquerda = Camadas 1..10 | Direita = Preview + Inspetor
    auto *bodyLayout = new QHBoxLayout();
    bodyLayout->setSpacing(12);

    // Esquerda: Abas com Camadas 1..10 e Todas as Fontes da Cena (incluindo grupos aninhados)
    leftTabs_ = new QTabWidget(this);

    auto *slotsTab = new QWidget(leftTabs_);
    auto *slotsTabLayout = new QVBoxLayout(slotsTab);
    slotsTabLayout->setContentsMargins(6, 6, 6, 6);
    slotsTabLayout->setSpacing(6);

    auto *scroll = new QScrollArea(slotsTab);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);

    auto *listContainer = new QWidget(scroll);
    auto *listLayout = new QVBoxLayout(listContainer);
    listLayout->setContentsMargins(2, 2, 2, 2);
    listLayout->setSpacing(5);

    for (int i = 0; i < InputLayerManager::kLayerSlotCount; ++i) {
        auto *rowFrame = new QFrame(listContainer);
        rowFrame->setObjectName(QStringLiteral("LayerRowFrame"));
        auto *rowLayout = new QHBoxLayout(rowFrame);
        rowLayout->setContentsMargins(6, 5, 6, 5);
        rowLayout->setSpacing(5);

        LayerRowWidgets rw;

        const QString slotTitle = (i == 0)
            ? i18n::tr("Layers.SlotBaseShort")
            : i18n::trFmt("Layers.SlotNShort", i + 1);
        rw.selectBtn = new QPushButton(slotTitle, rowFrame);
        rw.selectBtn->setObjectName(QStringLiteral("LayerSelectBtn"));
        rw.selectBtn->setCheckable(true);
        rw.selectBtn->setFixedSize(56, 24);
        rw.selectBtn->setCursor(Qt::PointingHandCursor);
        connect(rw.selectBtn, &QPushButton::clicked, this, [this, i]() {
            selectSlot(i);
        });
        rowLayout->addWidget(rw.selectBtn);

        rw.visBtn = new QPushButton(i18n::tr("Common.Off"), rowFrame);
        rw.visBtn->setObjectName(QStringLiteral("LayerVisBtn"));
        rw.visBtn->setCheckable(true);
        rw.visBtn->setFixedSize(34, 24);
        rw.visBtn->setCursor(Qt::PointingHandCursor);
        rw.visBtn->setToolTip(i18n::tr("Layers.ToggleVisibilityTip"));
        connect(rw.visBtn, &QPushButton::toggled, this, [this, i](bool checked) {
            if (rows_[static_cast<size_t>(i)].visBtn) {
                rows_[static_cast<size_t>(i)].visBtn->setText(checked ? i18n::tr("Common.On") : i18n::tr("Common.Off"));
            }
            if (!syncingUi_ && layerManager_) {
                selectSlot(i);
                if (layerManager_->setSlotVisible(i, checked)) {
                    emit layersModified();
                }
            }
        });
        rowLayout->addWidget(rw.visBtn);

        rw.sourceCombo = new QComboBox(rowFrame);
        rw.sourceCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        rw.sourceCombo->setMinimumContentsLength(16);
        connect(rw.sourceCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this, i](int comboIdx) {
                    if (syncingUi_ || !layerManager_) {
                        return;
                    }
                    selectSlot(i);
                    const QString sourceName = rows_[static_cast<size_t>(i)]
                                                   .sourceCombo->itemData(comboIdx)
                                                   .toString();
                    // Adia para fechar o popup do QComboBox antes de atualizar os widgets
                    QTimer::singleShot(0, this, [this, i, sourceName]() {
                        if (layerManager_) {
                            layerManager_->setSlotSource(i, sourceName);
                            emit layersModified();
                        }
                    });
                });
        rowLayout->addWidget(rw.sourceCombo, 1);

        rw.upBtn = new QPushButton(QStringLiteral("▲"), rowFrame);
        rw.upBtn->setFixedSize(24, 24);
        rw.upBtn->setCursor(Qt::PointingHandCursor);
        rw.upBtn->setEnabled(i > 0);
        rw.upBtn->setToolTip(i18n::tr("Layers.MoveBackTip"));
        connect(rw.upBtn, &QPushButton::clicked, this, [this, i]() {
            if (layerManager_ && i > 0) {
                if (layerManager_->swapSlots(i, i - 1)) {
                    selectSlot(i - 1);
                    emit layersModified();
                }
            }
        });
        rowLayout->addWidget(rw.upBtn);

        rw.downBtn = new QPushButton(QStringLiteral("▼"), rowFrame);
        rw.downBtn->setFixedSize(24, 24);
        rw.downBtn->setCursor(Qt::PointingHandCursor);
        rw.downBtn->setEnabled(i + 1 < InputLayerManager::kLayerSlotCount);
        rw.downBtn->setToolTip(i18n::tr("Layers.MoveForwardTip"));
        connect(rw.downBtn, &QPushButton::clicked, this, [this, i]() {
            if (layerManager_ && i + 1 < InputLayerManager::kLayerSlotCount) {
                if (layerManager_->swapSlots(i, i + 1)) {
                    selectSlot(i + 1);
                    emit layersModified();
                }
            }
        });
        rowLayout->addWidget(rw.downBtn);

        rw.clearBtn = new QPushButton(QStringLiteral("✕"), rowFrame);
        rw.clearBtn->setFixedSize(24, 24);
        rw.clearBtn->setCursor(Qt::PointingHandCursor);
        rw.clearBtn->setToolTip(i18n::tr("Layers.RemoveSourceTip"));
        connect(rw.clearBtn, &QPushButton::clicked, this, [this, i]() {
            if (layerManager_) {
                selectSlot(i);
                QTimer::singleShot(0, this, [this, i]() {
                    if (layerManager_) {
                        layerManager_->setSlotSource(i, QString());
                        emit layersModified();
                    }
                });
            }
        });
        rowLayout->addWidget(rw.clearBtn);

        rows_[static_cast<size_t>(i)] = rw;
        listLayout->addWidget(rowFrame);
    }

    listLayout->addStretch(1);
    scroll->setWidget(listContainer);
    slotsTabLayout->addWidget(scroll);
    leftTabs_->addTab(slotsTab, i18n::tr("Layers.Tab.Slots"));

    auto *allTab = new QWidget(leftTabs_);
    auto *allTabLayout = new QVBoxLayout(allTab);
    allTabLayout->setContentsMargins(6, 6, 6, 6);
    allTabLayout->setSpacing(6);
    auto *allScroll = new QScrollArea(allTab);
    allScroll->setWidgetResizable(true);
    allScroll->setFrameShape(QFrame::NoFrame);
    allSourcesContainer_ = new QWidget(allScroll);
    allSourcesLayout_ = new QVBoxLayout(allSourcesContainer_);
    allSourcesLayout_->setContentsMargins(2, 2, 2, 2);
    allSourcesLayout_->setSpacing(4);
    allScroll->setWidget(allSourcesContainer_);
    allTabLayout->addWidget(allScroll);
    leftTabs_->addTab(allTab, i18n::tr("Layers.Tab.AllSources"));

    bodyLayout->addWidget(leftTabs_, 3);

    // Direita: Preview Ao Vivo + Inspetor Rolável da Camada Selecionada
    auto *rightCol = new QVBoxLayout();
    rightCol->setSpacing(8);

    auto *previewGroup = new QGroupBox(i18n::tr("Layers.PreviewHeader"), this);
    auto *previewGroupLayout = new QVBoxLayout(previewGroup);
    previewGroupLayout->setContentsMargins(6, 10, 6, 6);
    livePreview_ = new SourcePreviewWidget(layerManager_->inputSceneWeak(), previewGroup);
    livePreview_->setFixedSize(272, 153);
    previewGroupLayout->addWidget(livePreview_, 0, Qt::AlignCenter);
    rightCol->addWidget(previewGroup);

    auto *inspGroup = new QGroupBox(i18n::tr("Layers.TransformHeader"), this);
    auto *inspOuter = new QVBoxLayout(inspGroup);
    inspOuter->setContentsMargins(8, 12, 8, 8);
    inspOuter->setSpacing(6);

    inspectorTitleLabel_ = new QLabel(i18n::tr("Layers.Layer1Base"), inspGroup);
    inspectorTitleLabel_->setObjectName(QStringLiteral("SectionTitle"));
    inspOuter->addWidget(inspectorTitleLabel_);

    inspectorSourceLabel_ = new QLabel(i18n::tr("Layers.NoSourceAssigned"), inspGroup);
    inspectorSourceLabel_->setObjectName(QStringLiteral("MutedLabel"));
    inspOuter->addWidget(inspectorSourceLabel_);

    auto *inspScroll = new QScrollArea(inspGroup);
    inspScroll->setWidgetResizable(true);
    inspScroll->setFrameShape(QFrame::NoFrame);
    inspScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    inspectorControlsWidget_ = new QWidget(inspScroll);
    auto *inspLayout = new QVBoxLayout(inspectorControlsWidget_);
    inspLayout->setContentsMargins(2, 2, 6, 4);
    inspLayout->setSpacing(7);

    // Presets individuais para a camada selecionada
    auto *presetGrid = new QGridLayout();
    presetGrid->setSpacing(4);
    auto addSlotPresetBtn = [this, presetGrid](int r, int c, const QString &text, LayerSlotPreset preset) {
        auto *btn = new QPushButton(text, inspectorControlsWidget_);
        btn->setCursor(Qt::PointingHandCursor);
        connect(btn, &QPushButton::clicked, this, [this, preset]() {
            if (layerManager_) {
                layerManager_->applySlotPreset(selectedSlot_, preset);
            }
        });
        presetGrid->addWidget(btn, r, c);
    };

    addSlotPresetBtn(0, 0, i18n::tr("Layers.Preset.FullScreen"), LayerSlotPreset::FullScreen);
    addSlotPresetBtn(0, 1, i18n::tr("Layers.Preset.PipBR"), LayerSlotPreset::PipBottomRight);
    addSlotPresetBtn(0, 2, i18n::tr("Layers.Preset.PipBL"), LayerSlotPreset::PipBottomLeft);
    addSlotPresetBtn(0, 3, i18n::tr("Layers.Preset.PipTR"), LayerSlotPreset::PipTopRight);
    addSlotPresetBtn(1, 0, i18n::tr("Layers.Preset.PipTL"), LayerSlotPreset::PipTopLeft);
    addSlotPresetBtn(1, 1, i18n::tr("Layers.Preset.LeftHalf"), LayerSlotPreset::SplitLeft);
    addSlotPresetBtn(1, 2, i18n::tr("Layers.Preset.RightHalf"), LayerSlotPreset::SplitRight);
    addSlotPresetBtn(1, 3, i18n::tr("Layers.Preset.Reset1to1"), LayerSlotPreset::ResetTransform);
    inspLayout->addLayout(presetGrid);

    const QSize canvas = InputLayerManager::canvasResolution();
    const int cw = std::max(640, canvas.width());
    const int ch = std::max(360, canvas.height());

    // Posição & Tamanho com QSlider + QDoubleSpinBox sincronizados
    auto *geoGrid = new QGridLayout();
    geoGrid->setHorizontalSpacing(6);
    geoGrid->setVerticalSpacing(5);
    geoGrid->setColumnStretch(1, 1);

    auto addTransformSliderRow = [this, geoGrid](int row,
                                                 const QString &label,
                                                 int sliderMin,
                                                 int sliderMax,
                                                 double spinMin,
                                                 double spinMax,
                                                 QSlider *&outSlider,
                                                 QDoubleSpinBox *&outSpin) {
        auto *lbl = new QLabel(label, inspectorControlsWidget_);
        lbl->setMinimumWidth(68);

        outSlider = new QSlider(Qt::Horizontal, inspectorControlsWidget_);
        outSlider->setRange(sliderMin, sliderMax);
        outSlider->setCursor(Qt::PointingHandCursor);

        outSpin = new QDoubleSpinBox(inspectorControlsWidget_);
        outSpin->setRange(spinMin, spinMax);
        outSpin->setDecimals(0);
        outSpin->setSingleStep(10.0);
        outSpin->setFixedWidth(72);

        connect(outSlider, &QSlider::valueChanged, this, [this, outSpin](int val) {
            if (syncingUi_) {
                return;
            }
            {
                const QSignalBlocker b(outSpin);
                outSpin->setValue(static_cast<double>(val));
            }
            onInspectorTransformEdited();
        });
        connect(outSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
                this, [this, outSlider, sliderMin, sliderMax](double val) {
                    if (syncingUi_) {
                        return;
                    }
                    {
                        const QSignalBlocker b(outSlider);
                        outSlider->setValue(std::clamp(static_cast<int>(std::llround(val)), sliderMin, sliderMax));
                    }
                    onInspectorTransformEdited();
                });

        geoGrid->addWidget(lbl, row, 0);
        geoGrid->addWidget(outSlider, row, 1);
        geoGrid->addWidget(outSpin, row, 2);
    };

    addTransformSliderRow(0, i18n::tr("Layers.PosX"), -cw, cw, -4096.0, 8192.0, posXSlider_, posXSpin_);
    addTransformSliderRow(1, i18n::tr("Layers.PosY"), -ch, ch, -4096.0, 8192.0, posYSlider_, posYSpin_);
    addTransformSliderRow(2, i18n::tr("Layers.Width"), 16, cw * 2, 16.0, 8192.0, widthSlider_, widthSpin_);
    addTransformSliderRow(3, i18n::tr("Layers.Height"), 16, ch * 2, 16.0, 8192.0, heightSlider_, heightSpin_);
    inspLayout->addLayout(geoGrid);

    cropBoundsCheck_ = new QCheckBox(
        i18n::tr("Layers.CropToBounds"),
        inspectorControlsWidget_);
    connect(cropBoundsCheck_, &QCheckBox::toggled,
            this, &InputLayersDialog::onInspectorTransformEdited);
    inspLayout->addWidget(cropBoundsCheck_);

    // Crop (px) com QSlider + QSpinBox sincronizados
    auto *cropGrid = new QGridLayout();
    cropGrid->setHorizontalSpacing(6);
    cropGrid->setVerticalSpacing(5);
    cropGrid->setColumnStretch(1, 1);

    auto addCropSliderRow = [this, cropGrid](int row,
                                             const QString &label,
                                             int sliderMax,
                                             QSlider *&outSlider,
                                             QSpinBox *&outSpin) {
        auto *lbl = new QLabel(label, inspectorControlsWidget_);
        lbl->setMinimumWidth(68);

        outSlider = new QSlider(Qt::Horizontal, inspectorControlsWidget_);
        outSlider->setRange(0, sliderMax);
        outSlider->setCursor(Qt::PointingHandCursor);

        outSpin = new QSpinBox(inspectorControlsWidget_);
        outSpin->setRange(0, 4096);
        outSpin->setSingleStep(4);
        outSpin->setFixedWidth(72);

        connect(outSlider, &QSlider::valueChanged, this, [this, outSpin](int val) {
            if (syncingUi_) {
                return;
            }
            {
                const QSignalBlocker b(outSpin);
                outSpin->setValue(val);
            }
            onInspectorCropEdited();
        });
        connect(outSpin, QOverload<int>::of(&QSpinBox::valueChanged),
                this, [this, outSlider, sliderMax](int val) {
                    if (syncingUi_) {
                        return;
                    }
                    {
                        const QSignalBlocker b(outSlider);
                        outSlider->setValue(std::clamp(val, 0, sliderMax));
                    }
                    onInspectorCropEdited();
                });

        cropGrid->addWidget(lbl, row, 0);
        cropGrid->addWidget(outSlider, row, 1);
        cropGrid->addWidget(outSpin, row, 2);
    };

    addCropSliderRow(0, i18n::tr("Layers.CropLeft"), cw, cropLeftSlider_, cropLeftSpin_);
    addCropSliderRow(1, i18n::tr("Layers.CropTop"), ch, cropTopSlider_, cropTopSpin_);
    addCropSliderRow(2, i18n::tr("Layers.CropRight"), cw, cropRightSlider_, cropRightSpin_);
    addCropSliderRow(3, i18n::tr("Layers.CropBottom"), ch, cropBottomSlider_, cropBottomSpin_);
    inspLayout->addLayout(cropGrid);

    // Filtro de Escala / Modo de Mistura / Transições Exibir-Ocultar
    auto *fxGrid = new QGridLayout();
    fxGrid->setHorizontalSpacing(6);
    fxGrid->setVerticalSpacing(5);
    fxGrid->setColumnStretch(1, 1);

    auto *scaleLbl = new QLabel(i18n::tr("Layers.ScaleFilter"), inspectorControlsWidget_);
    scaleFilterCombo_ = new QComboBox(inspectorControlsWidget_);
    scaleFilterCombo_->addItem(i18n::tr("Scale.Disable"), static_cast<int>(OBS_SCALE_DISABLE));
    scaleFilterCombo_->addItem(i18n::tr("Scale.Point"), static_cast<int>(OBS_SCALE_POINT));
    scaleFilterCombo_->addItem(i18n::tr("Scale.Bicubic"), static_cast<int>(OBS_SCALE_BICUBIC));
    scaleFilterCombo_->addItem(i18n::tr("Scale.Bilinear"), static_cast<int>(OBS_SCALE_BILINEAR));
    scaleFilterCombo_->addItem(i18n::tr("Scale.Lanczos"), static_cast<int>(OBS_SCALE_LANCZOS));
    scaleFilterCombo_->addItem(i18n::tr("Scale.Area"), static_cast<int>(OBS_SCALE_AREA));
    connect(scaleFilterCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (syncingUi_ || !layerManager_ || idx < 0) {
            return;
        }
        layerManager_->setSlotScaleFilter(
            selectedSlot_, static_cast<obs_scale_type>(scaleFilterCombo_->itemData(idx).toInt()));
    });
    fxGrid->addWidget(scaleLbl, 0, 0);
    fxGrid->addWidget(scaleFilterCombo_, 0, 1);

    auto *blendLbl = new QLabel(i18n::tr("Layers.BlendMode"), inspectorControlsWidget_);
    blendModeCombo_ = new QComboBox(inspectorControlsWidget_);
    blendModeCombo_->addItem(i18n::tr("Blend.Normal"), static_cast<int>(OBS_BLEND_NORMAL));
    blendModeCombo_->addItem(i18n::tr("Blend.Additive"), static_cast<int>(OBS_BLEND_ADDITIVE));
    blendModeCombo_->addItem(i18n::tr("Blend.Subtract"), static_cast<int>(OBS_BLEND_SUBTRACT));
    blendModeCombo_->addItem(i18n::tr("Blend.Screen"), static_cast<int>(OBS_BLEND_SCREEN));
    blendModeCombo_->addItem(i18n::tr("Blend.Multiply"), static_cast<int>(OBS_BLEND_MULTIPLY));
    blendModeCombo_->addItem(i18n::tr("Blend.Lighten"), static_cast<int>(OBS_BLEND_LIGHTEN));
    blendModeCombo_->addItem(i18n::tr("Blend.Darken"), static_cast<int>(OBS_BLEND_DARKEN));
    connect(blendModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (syncingUi_ || !layerManager_ || idx < 0) {
            return;
        }
        layerManager_->setSlotBlendingMode(
            selectedSlot_, static_cast<obs_blending_type>(blendModeCombo_->itemData(idx).toInt()));
    });
    fxGrid->addWidget(blendLbl, 1, 0);
    fxGrid->addWidget(blendModeCombo_, 1, 1);

    auto makeVisTransCombo = [this](bool isShow) {
        auto *combo = new QComboBox(inspectorControlsWidget_);
        combo->addItem(i18n::tr("Transition.Opt.None"), QStringLiteral(":0"));
        combo->addItem(i18n::tr("Transition.Opt.Fade300"), QStringLiteral("fade_transition:300"));
        combo->addItem(i18n::tr("Transition.Opt.Fade500"), QStringLiteral("fade_transition:500"));
        combo->addItem(i18n::tr("Transition.Opt.Slide300"), QStringLiteral("slide_transition:300"));
        combo->addItem(i18n::tr("Transition.Opt.Swipe300"), QStringLiteral("swipe_transition:300"));
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, combo, isShow](int idx) {
            if (syncingUi_ || !layerManager_ || idx < 0) {
                return;
            }
            const QString spec = combo->itemData(idx).toString();
            const QStringList parts = spec.split(QLatin1Char(':'));
            const QString trId = parts.value(0);
            const uint32_t ms = parts.value(1).toUInt();
            layerManager_->setSlotVisibilityTransition(selectedSlot_, isShow, trId, ms);
        });
        return combo;
    };

    auto *showTrLbl = new QLabel(i18n::tr("Layers.ShowTransition"), inspectorControlsWidget_);
    showTransCombo_ = makeVisTransCombo(true);
    fxGrid->addWidget(showTrLbl, 2, 0);
    fxGrid->addWidget(showTransCombo_, 2, 1);

    auto *hideTrLbl = new QLabel(i18n::tr("Layers.HideTransition"), inspectorControlsWidget_);
    hideTransCombo_ = makeVisTransCombo(false);
    fxGrid->addWidget(hideTrLbl, 3, 0);
    fxGrid->addWidget(hideTransCombo_, 3, 1);

    inspLayout->addLayout(fxGrid);

    nativeTransformBtn_ = new QPushButton(i18n::tr("Layers.AdvancedTransform"), inspectorControlsWidget_);
    nativeTransformBtn_->setCursor(Qt::PointingHandCursor);
    connect(nativeTransformBtn_, &QPushButton::clicked, this, [this]() {
        if (layerManager_) {
            layerManager_->openNativeTransformDialog(selectedSlot_);
        }
    });
    inspLayout->addWidget(nativeTransformBtn_);
    inspLayout->addStretch(1);

    inspScroll->setWidget(inspectorControlsWidget_);
    inspOuter->addWidget(inspScroll, 1);
    rightCol->addWidget(inspGroup, 1);

    bodyLayout->addLayout(rightCol, 2);
    rootLayout->addLayout(bodyLayout, 1);

    // Rodapé
    auto *footerLayout = new QHBoxLayout();
    auto *hintLabel = new QLabel(
        i18n::tr("Layers.Hint"),
        this);
    hintLabel->setObjectName(QStringLiteral("MutedLabel"));
    hintLabel->setWordWrap(true);
    footerLayout->addWidget(hintLabel, 1);

    auto *closeBtn = new QPushButton(i18n::tr("Common.Done"), this);
    closeBtn->setObjectName(QStringLiteral("PrimaryButton"));
    closeBtn->setFixedSize(100, ThemeStyle::kBtnHeightDefault);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footerLayout->addWidget(closeBtn);
    rootLayout->addLayout(footerLayout);

    populateSourceCombos();
}

void InputLayersDialog::populateSourceCombos()
{
    syncingUi_ = true;
    for (auto &rw : rows_) {
        if (!rw.sourceCombo) {
            continue;
        }
        rw.sourceCombo->clear();
        rw.sourceCombo->addItem(i18n::tr("Layers.EmptySlotOption"), QString());
        for (const InputSourceOption &opt : sourceOptions_) {
            rw.sourceCombo->addItem(opt.name, opt.name);
        }
    }
    syncingUi_ = false;
}

void InputLayersDialog::selectSlot(int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= InputLayerManager::kLayerSlotCount) {
        return;
    }
    selectedSlot_ = slotIndex;
    for (int i = 0; i < InputLayerManager::kLayerSlotCount; ++i) {
        if (rows_[static_cast<size_t>(i)].selectBtn) {
            const QSignalBlocker blocker(rows_[static_cast<size_t>(i)].selectBtn);
            rows_[static_cast<size_t>(i)].selectBtn->setChecked(i == selectedSlot_);
        }
    }
    updateInspectorUi();
}

void InputLayersDialog::syncUiFromManager()
{
    if (!layerManager_) {
        return;
    }
    syncingUi_ = true;

    const auto &slotsInfo = layerManager_->slotsInfo();
    for (int i = 0; i < InputLayerManager::kLayerSlotCount; ++i) {
        const auto &info = slotsInfo[static_cast<size_t>(i)];
        auto &rw = rows_[static_cast<size_t>(i)];

        if (rw.selectBtn) {
            const QSignalBlocker blocker(rw.selectBtn);
            rw.selectBtn->setChecked(i == selectedSlot_);
        }
        if (rw.visBtn) {
            const QSignalBlocker blocker(rw.visBtn);
            const bool visOn = info.isOccupied() && info.visible;
            rw.visBtn->setEnabled(info.isOccupied());
            rw.visBtn->setChecked(visOn);
            rw.visBtn->setText(visOn ? i18n::tr("Common.On") : i18n::tr("Common.Off"));
        }
        if (rw.sourceCombo) {
            const QSignalBlocker blocker(rw.sourceCombo);
            int targetIdx = 0;
            if (!info.sourceName.isEmpty()) {
                targetIdx = rw.sourceCombo->findData(info.sourceName);
                if (targetIdx < 0) {
                    rw.sourceCombo->addItem(info.sourceName, info.sourceName);
                    targetIdx = rw.sourceCombo->count() - 1;
                }
            }
            rw.sourceCombo->setCurrentIndex(targetIdx);
        }
        if (rw.clearBtn) {
            rw.clearBtn->setEnabled(info.isOccupied());
        }
    }

    syncingUi_ = false;
    rebuildAllSourcesList();
    updateInspectorUi();
}

void InputLayersDialog::rebuildAllSourcesList()
{
    if (!allSourcesLayout_ || !allSourcesContainer_ || !layerManager_) {
        return;
    }

    while (QLayoutItem *item = allSourcesLayout_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }

    const auto sources = layerManager_->allSceneSources();
    if (sources.empty()) {
        auto *empty = new QLabel(i18n::tr("Layers.AllSourcesEmpty"), allSourcesContainer_);
        empty->setObjectName(QStringLiteral("MutedLabel"));
        empty->setAlignment(Qt::AlignCenter);
        allSourcesLayout_->addWidget(empty);
        allSourcesLayout_->addStretch(1);
        return;
    }

    for (const SceneSourceItemInfo &entry : sources) {
        auto *rowFrame = new QFrame(allSourcesContainer_);
        rowFrame->setObjectName(QStringLiteral("LayerRowFrame"));
        auto *rowLay = new QHBoxLayout(rowFrame);
        rowLay->setContentsMargins(6 + entry.depth * 14, 4, 6, 4);
        rowLay->setSpacing(4);

        QString label = entry.isGroup
            ? QStringLiteral("📁 %1").arg(entry.name)
            : entry.name;
        if (entry.layerSlot > 0) {
            label = QStringLiteral("[L%1] %2").arg(entry.layerSlot).arg(label);
        }
        auto *nameLbl = new QLabel(label, rowFrame);
        nameLbl->setToolTip(QStringLiteral("%1 (%2)").arg(entry.name, entry.typeId));
        rowLay->addWidget(nameLbl, 1);

        auto *visBtn = new QPushButton(entry.visible ? QStringLiteral("👁") : QStringLiteral("—"), rowFrame);
        visBtn->setObjectName(QStringLiteral("LayerVisBtn"));
        visBtn->setCheckable(true);
        visBtn->setChecked(entry.visible);
        visBtn->setFixedSize(26, 22);
        visBtn->setCursor(Qt::PointingHandCursor);
        visBtn->setToolTip(i18n::tr("Layers.ToggleVisibilityTip"));
        connect(visBtn, &QPushButton::toggled, this,
                [this, pg = entry.parentGroupItemId, id = entry.itemId](bool checked) {
                    if (layerManager_) {
                        layerManager_->setSceneItemVisibleById(pg, id, checked);
                        emit layersModified();
                    }
                });
        rowLay->addWidget(visBtn);

        auto *lockBtn = new QPushButton(QStringLiteral("🔒"), rowFrame);
        lockBtn->setObjectName(QStringLiteral("LayerSelectBtn"));
        lockBtn->setCheckable(true);
        lockBtn->setChecked(entry.locked);
        lockBtn->setFixedSize(26, 22);
        lockBtn->setCursor(Qt::PointingHandCursor);
        lockBtn->setToolTip(i18n::tr("PreviewBar.LockTip"));
        connect(lockBtn, &QPushButton::toggled, this,
                [this, pg = entry.parentGroupItemId, id = entry.itemId](bool checked) {
                    if (layerManager_) {
                        layerManager_->setSceneItemLockedById(pg, id, checked);
                    }
                });
        rowLay->addWidget(lockBtn);

        auto *propsBtn = new QPushButton(QStringLiteral("⚙"), rowFrame);
        propsBtn->setFixedSize(24, 22);
        propsBtn->setCursor(Qt::PointingHandCursor);
        propsBtn->setToolTip(i18n::tr("PreviewBar.Menu.Properties"));
        propsBtn->setEnabled(!entry.isGroup);
        connect(propsBtn, &QPushButton::clicked, this,
                [this, pg = entry.parentGroupItemId, id = entry.itemId]() {
                    if (layerManager_) {
                        layerManager_->openSceneItemPropertiesById(pg, id);
                    }
                });
        rowLay->addWidget(propsBtn);

        auto *filtBtn = new QPushButton(QStringLiteral("✦"), rowFrame);
        filtBtn->setFixedSize(24, 22);
        filtBtn->setCursor(Qt::PointingHandCursor);
        filtBtn->setToolTip(i18n::tr("PreviewBar.Menu.Filters"));
        connect(filtBtn, &QPushButton::clicked, this,
                [this, pg = entry.parentGroupItemId, id = entry.itemId]() {
                    if (layerManager_) {
                        layerManager_->openSceneItemFiltersById(pg, id);
                    }
                });
        rowLay->addWidget(filtBtn);

        allSourcesLayout_->addWidget(rowFrame);
    }
    allSourcesLayout_->addStretch(1);
}

void InputLayersDialog::updateInspectorUi()
{
    if (!layerManager_) {
        return;
    }
    const auto &info = layerManager_->slotsInfo()[static_cast<size_t>(selectedSlot_)];

    if (inspectorTitleLabel_) {
        inspectorTitleLabel_->setText(
            selectedSlot_ == 0
                ? i18n::tr("Layers.Layer1BaseFull")
                : i18n::trFmt("Common.LayerN", selectedSlot_ + 1));
    }
    if (inspectorSourceLabel_) {
        inspectorSourceLabel_->setText(
            info.isOccupied()
                ? i18n::trFmt("Layers.SourceFormat", info.sourceName)
                : i18n::tr("Layers.EmptyLayerHint"));
    }
    if (inspectorControlsWidget_) {
        inspectorControlsWidget_->setEnabled(info.isOccupied());
    }

    syncingUi_ = true;
    auto syncDoublePair = [](QSlider *slider, QDoubleSpinBox *spin, float rawVal) {
        const double rounded = std::round(rawVal);
        if (spin) {
            const QSignalBlocker b(spin);
            spin->setValue(rounded);
        }
        if (slider) {
            const QSignalBlocker b(slider);
            slider->setValue(std::clamp(static_cast<int>(rounded), slider->minimum(), slider->maximum()));
        }
    };
    auto syncIntPair = [](QSlider *slider, QSpinBox *spin, int rawVal) {
        if (spin) {
            const QSignalBlocker b(spin);
            spin->setValue(rawVal);
        }
        if (slider) {
            const QSignalBlocker b(slider);
            slider->setValue(std::clamp(rawVal, slider->minimum(), slider->maximum()));
        }
    };

    syncDoublePair(posXSlider_, posXSpin_, info.posX);
    syncDoublePair(posYSlider_, posYSpin_, info.posY);
    syncDoublePair(widthSlider_, widthSpin_, info.boundsW);
    syncDoublePair(heightSlider_, heightSpin_, info.boundsH);

    if (cropBoundsCheck_) {
        const QSignalBlocker blocker(cropBoundsCheck_);
        cropBoundsCheck_->setChecked(info.boundsCrop);
    }

    syncIntPair(cropLeftSlider_, cropLeftSpin_, info.cropLeft);
    syncIntPair(cropTopSlider_, cropTopSpin_, info.cropTop);
    syncIntPair(cropRightSlider_, cropRightSpin_, info.cropRight);
    syncIntPair(cropBottomSlider_, cropBottomSpin_, info.cropBottom);

    if (scaleFilterCombo_) {
        const QSignalBlocker b(scaleFilterCombo_);
        const int idx = scaleFilterCombo_->findData(static_cast<int>(info.scaleFilter));
        scaleFilterCombo_->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    if (blendModeCombo_) {
        const QSignalBlocker b(blendModeCombo_);
        const int idx = blendModeCombo_->findData(static_cast<int>(info.blendingMode));
        blendModeCombo_->setCurrentIndex(idx >= 0 ? idx : 0);
    }
    auto syncVisTransCombo = [](QComboBox *combo, const QString &trId, uint32_t ms) {
        if (!combo) {
            return;
        }
        const QSignalBlocker b(combo);
        const QString spec = trId.isEmpty()
            ? QStringLiteral(":0")
            : QStringLiteral("%1:%2").arg(trId).arg(ms);
        const int idx = combo->findData(spec);
        combo->setCurrentIndex(idx >= 0 ? idx : 0);
    };
    syncVisTransCombo(showTransCombo_, info.showTransitionId, info.showTransitionMs);
    syncVisTransCombo(hideTransCombo_, info.hideTransitionId, info.hideTransitionMs);

    syncingUi_ = false;
}

void InputLayersDialog::onInspectorTransformEdited()
{
    if (syncingUi_ || !layerManager_) {
        return;
    }
    layerManager_->setSlotTransform(
        selectedSlot_,
        static_cast<float>(posXSpin_->value()),
        static_cast<float>(posYSpin_->value()),
        static_cast<float>(widthSpin_->value()),
        static_cast<float>(heightSpin_->value()),
        cropBoundsCheck_->isChecked());
}

void InputLayersDialog::onInspectorCropEdited()
{
    if (syncingUi_ || !layerManager_) {
        return;
    }
    layerManager_->setSlotCrop(
        selectedSlot_,
        cropLeftSpin_->value(),
        cropTopSpin_->value(),
        cropRightSpin_->value(),
        cropBottomSpin_->value());
}
