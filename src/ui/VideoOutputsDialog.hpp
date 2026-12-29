#pragma once

#include "core/VideoOutputManager.hpp"

#include <QDialog>
#include <QHash>
#include <QPointer>

#include <array>

class QCheckBox;
class QComboBox;
class QEvent;
class QFrame;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

class VideoOutputsDialog : public QDialog {
    Q_OBJECT

public:
    explicit VideoOutputsDialog(VideoOutputManager *manager, QWidget *parent = nullptr);
    ~VideoOutputsDialog() override = default;

public slots:
    void syncUiFromManager();

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void onRefreshDevices();

private:
    struct SlotCardWidgets {
        QWidget *cardWidget = nullptr;
        QLineEdit *labelEdit = nullptr;
        QLabel *statusPill = nullptr;
        QPushButton *toggleBtn = nullptr;
        QPushButton *removeBtn = nullptr;
        QCheckBox *autoStartCheck = nullptr;

        QComboBox *sourceKindCombo = nullptr;
        QComboBox *sourceItemCombo = nullptr;
        std::array<QPushButton *, VideoOutputManager::kDskCount> dskBtns{};
        QPushButton *overlayBtn = nullptr;

        QComboBox *audioBusCombo = nullptr;
        QComboBox *targetKindCombo = nullptr;
        QComboBox *targetDeviceCombo = nullptr;
        QPushButton *deviceConfigBtn = nullptr;
        QLabel *hardwareInfoLabel = nullptr;

        QLabel *errorLabel = nullptr;
    };

    void setupUi();
    void rebuildCards();
    QWidget *createSlotCard(int slotIndex, QWidget *parent);
    void applyTheme();
    void populateSlotCombos(int slotIndex);
    void updateSlotEnabledStates(int slotIndex);
    void commitSlotFromUi(int slotIndex);
    void openDevicePropertiesDialog(int slotIndex);

    QPointer<VideoOutputManager> manager_;
    QHash<int, SlotCardWidgets> cards_;
    QLabel *summaryLabel_ = nullptr;
    QPushButton *addOutputBtn_ = nullptr;
    QFrame *capacityBanner_ = nullptr;
    QLabel *capacityBannerLabel_ = nullptr;
    QScrollArea *scrollArea_ = nullptr;
    QWidget *cardsHost_ = nullptr;
    QVBoxLayout *cardsLayout_ = nullptr;
    int lastBuiltConfigurableCount_ = -1;
    bool syncingUi_ = false;
    bool applyingTheme_ = false;
};
