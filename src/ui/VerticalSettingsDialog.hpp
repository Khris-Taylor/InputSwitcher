#pragma once

#include <QDialog>
#include <QPointer>
#include <QString>

#include <array>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFrame;
class QGroupBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSlider;
class QSpinBox;
class QTabWidget;
class VerticalProgramManager;

class VerticalSettingsDialog : public QDialog {
    Q_OBJECT

public:
    explicit VerticalSettingsDialog(VerticalProgramManager *manager, QWidget *parent = nullptr);
    void syncFromManager();
    void openTab(int index);

private:
    void setupUi();
    void loadSelectedInputOverride();
    void saveSelectedInputOverride();
    void saveRecordingConfig();
    void repopulateRecEncoderCombo(const QString &desiredId);
    void updateRecModeUi();
    void updateRecPrefixPreview();
    void updateRecAdvancedButton();
    void updateResolutionLockUi();
    bool isRecCustomLayerMask() const;
    void pickColorForButton(QPushButton *btn, QString &targetHex);
    void updateColorButtonStyle(QPushButton *btn, const QString &hex);
    QFrame *createProBanner(QWidget *parent, const QString &message);
    void applyLicenseGatingUi();

    QPointer<VerticalProgramManager> manager_;
    QTabWidget *tabs_ = nullptr;
    bool syncing_ = false;

    // Tab 1: Video & Global Framing
    QComboBox *resPresetCombo_ = nullptr;
    QSpinBox *widthSpin_ = nullptr;
    QSpinBox *heightSpin_ = nullptr;
    QPushButton *applyResBtn_ = nullptr;
    QLabel *resLockLabel_ = nullptr;
    QComboBox *globalModeCombo_ = nullptr;
    QSlider *globalPanXSlider_ = nullptr;
    QLabel *globalPanXLbl_ = nullptr;
    QSlider *globalPanYSlider_ = nullptr;
    QLabel *globalPanYLbl_ = nullptr;
    QDoubleSpinBox *globalZoomSpin_ = nullptr;
    QPushButton *globalBgColorBtn_ = nullptr;
    QString globalBgColorHex_ = QStringLiteral("#000000");

    // Tab 2: Per-Input Overrides
    QFrame *overridesProBanner_ = nullptr;
    QWidget *overridesContent_ = nullptr;
    QComboBox *overrideInputCombo_ = nullptr;
    QCheckBox *overrideEnableCheck_ = nullptr;
    QComboBox *overrideAltSceneCombo_ = nullptr;
    QComboBox *overrideModeCombo_ = nullptr;
    QSlider *overridePanXSlider_ = nullptr;
    QLabel *overridePanXLbl_ = nullptr;
    QSlider *overridePanYSlider_ = nullptr;
    QLabel *overridePanYLbl_ = nullptr;
    QDoubleSpinBox *overrideZoomSpin_ = nullptr;
    QPushButton *overrideBgColorBtn_ = nullptr;
    QString overrideBgColorHex_ = QStringLiteral("#000000");

    // Tab 3: DSKs & Independent Overlay
    std::array<QComboBox *, 4> dskModeCombos_{};
    std::array<QComboBox *, 4> dskLinkedCombos_{};
    QGroupBox *overlayGroup_ = nullptr;
    QComboBox *overlaySceneCombo_ = nullptr;
    QCheckBox *overlayActiveCheck_ = nullptr;
    QFrame *dskProBanner_ = nullptr;

    // Tab 4: Recording
    QFrame *recProBanner_ = nullptr;
    QGroupBox *recFileGroup_ = nullptr;
    QGroupBox *recEncGroup_ = nullptr;
    QLabel *recActiveWarnLabel_ = nullptr;
    QComboBox *recFormatCombo_ = nullptr;
    QLineEdit *recDirEdit_ = nullptr;
    QLineEdit *recPrefixEdit_ = nullptr;
    QLabel *recPreviewNameLabel_ = nullptr;
    QCheckBox *recSyncMainCheck_ = nullptr;
    std::array<QPushButton *, 4> recDskBtns_{};
    QPushButton *recOverlayBtn_ = nullptr;
    QComboBox *recEncoderModeCombo_ = nullptr;
    QLabel *recEncoderModeHint_ = nullptr;
    QWidget *recDedicatedBox_ = nullptr;
    QComboBox *recVideoEncoderCombo_ = nullptr;
    QPushButton *recAdvancedEncBtn_ = nullptr;
    QSpinBox *recVideoBitrateSpin_ = nullptr;
    QSpinBox *recKeyintSpin_ = nullptr;
    QComboBox *recScaleCombo_ = nullptr;
    QComboBox *recAudioBusCombo_ = nullptr;
    QComboBox *recAudioBitrateCombo_ = nullptr;
    QString recEncoderSettingsJson_;
    QString recLastEncoderId_ = QStringLiteral("auto");
};
