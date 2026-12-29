#pragma once

#include "core/InputLayerManager.hpp"

#include <QDialog>

#include <array>
#include <vector>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QEvent;
class QLabel;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class QVBoxLayout;
class SourcePreviewWidget;

class InputLayersDialog : public QDialog {
    Q_OBJECT

public:
    explicit InputLayersDialog(const OBSWeakSource &inputSceneWeak, QWidget *parent = nullptr);
    ~InputLayersDialog() override = default;

    OBSWeakSource inputSceneWeak() const;

protected:
    void changeEvent(QEvent *event) override;

signals:
    void layersModified();

private slots:
    void syncUiFromManager();
    void onInspectorTransformEdited();
    void onInspectorCropEdited();

private:
    struct LayerRowWidgets {
        QPushButton *selectBtn = nullptr;
        QPushButton *visBtn = nullptr;
        QComboBox *sourceCombo = nullptr;
        QPushButton *upBtn = nullptr;
        QPushButton *downBtn = nullptr;
        QPushButton *clearBtn = nullptr;
    };

    void setupUi();
    void applyTheme();
    void selectSlot(int slotIndex);
    void populateSourceCombos();
    void rebuildAllSourcesList();
    void updateInspectorUi();

    InputLayerManager *layerManager_ = nullptr;
    std::vector<InputSourceOption> sourceOptions_;
    int selectedSlot_ = 0;
    bool syncingUi_ = false;
    bool applyingTheme_ = false;

    std::array<LayerRowWidgets, InputLayerManager::kLayerSlotCount> rows_{};

    SourcePreviewWidget *livePreview_ = nullptr;
    QLabel *inspectorTitleLabel_ = nullptr;
    QLabel *inspectorSourceLabel_ = nullptr;
    QWidget *inspectorControlsWidget_ = nullptr;

    QSlider *posXSlider_ = nullptr;
    QDoubleSpinBox *posXSpin_ = nullptr;
    QSlider *posYSlider_ = nullptr;
    QDoubleSpinBox *posYSpin_ = nullptr;
    QSlider *widthSlider_ = nullptr;
    QDoubleSpinBox *widthSpin_ = nullptr;
    QSlider *heightSlider_ = nullptr;
    QDoubleSpinBox *heightSpin_ = nullptr;
    QCheckBox *cropBoundsCheck_ = nullptr;

    QSlider *cropLeftSlider_ = nullptr;
    QSpinBox *cropLeftSpin_ = nullptr;
    QSlider *cropTopSlider_ = nullptr;
    QSpinBox *cropTopSpin_ = nullptr;
    QSlider *cropRightSlider_ = nullptr;
    QSpinBox *cropRightSpin_ = nullptr;
    QSlider *cropBottomSlider_ = nullptr;
    QSpinBox *cropBottomSpin_ = nullptr;
    QTabWidget *leftTabs_ = nullptr;
    QWidget *allSourcesContainer_ = nullptr;
    QVBoxLayout *allSourcesLayout_ = nullptr;
    QComboBox *scaleFilterCombo_ = nullptr;
    QComboBox *blendModeCombo_ = nullptr;
    QComboBox *showTransCombo_ = nullptr;
    QComboBox *hideTransCombo_ = nullptr;
    QPushButton *nativeTransformBtn_ = nullptr;
};
