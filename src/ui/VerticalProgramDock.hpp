#pragma once

#include <QPointer>
#include <QWidget>

#include <array>

class FloatingDockController;
class MultistreamManager;
class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QEvent;
class QFrame;
class QLabel;
class QPoint;
class QPushButton;
class QSlider;
class QVBoxLayout;
class VerticalPreviewWidget;
class VerticalProgramManager;
class VerticalSettingsDialog;

class VerticalProgramDock : public QWidget {
    Q_OBJECT

public:
    explicit VerticalProgramDock(VerticalProgramManager *manager, QWidget *parent = nullptr);
    ~VerticalProgramDock() override;

    void ensureDockFeatures();
    void setMultistreamManager(MultistreamManager *manager);
    FloatingDockController *dockController() const { return dockController_; }
    void setEditMode(bool enabled);
    bool isEditMode() const { return editMode_; }

signals:
    void hideRequested();
    void multistreamRequested();

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void syncUiFromManager();
    void syncDskIndicators();
    void syncOutputBar();
    void onPreviewFrameAvailable();
    void openSettingsDialog();
    void openSettingsDialogOnTab(int tabIndex);
    void onRecButtonClicked();
    void showRecContextMenu(const QPoint &globalPos);
    void showLiveContextMenu(const QPoint &globalPos);

private:
    void setupUi();
    void applyStyle();
    void loadUiState();
    void saveUiState() const;
    void updateLayoutVisibility();
    void showPanelContextMenu(const QPoint &globalPos);
    void refreshInputCombo();
    void applyQuickFramingFromUi();
    static QString formatElapsed(qint64 seconds);

    QPointer<VerticalProgramManager> manager_;
    QPointer<MultistreamManager> multistreamManager_;
    QPointer<FloatingDockController> dockController_;
    QPointer<VerticalSettingsDialog> settingsDialog_;

    QVBoxLayout *rootLayout_ = nullptr;
    QFrame *cardShell_ = nullptr;
    QVBoxLayout *shellLayout_ = nullptr;
    QFrame *headerWidget_ = nullptr;
    QLabel *aspectBadge_ = nullptr;
    QLabel *titleLabel_ = nullptr;
    QLabel *resBadge_ = nullptr;
    QPushButton *editModeBtn_ = nullptr;
    QPushButton *toggleControlsBtn_ = nullptr;
    QPushButton *menuBtn_ = nullptr;

    VerticalPreviewWidget *previewWidget_ = nullptr;
    QWidget *outputBarWidget_ = nullptr;
    QPushButton *recBtn_ = nullptr;
    QPushButton *liveBtn_ = nullptr;
    QFrame *ctrlFrame_ = nullptr;

    QComboBox *sourceModeCombo_ = nullptr;
    QComboBox *fixedInputCombo_ = nullptr;
    QCheckBox *perInputOverrideCheck_ = nullptr;

    QComboBox *framingModeCombo_ = nullptr;
    QSlider *panXSlider_ = nullptr;
    QLabel *panXValueLabel_ = nullptr;
    QPushButton *panXResetBtn_ = nullptr;
    QDoubleSpinBox *zoomSpin_ = nullptr;

    QPushButton *overlayToggleBtn_ = nullptr;
    QComboBox *safeZoneCombo_ = nullptr;

    std::array<QLabel *, 4> dskBadges_{};

    bool controlsVisible_ = false;
    bool compactMode_ = false;
    bool editMode_ = false;
    bool syncing_ = false;
    bool applyingTheme_ = false;
};
