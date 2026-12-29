#pragma once

#include "core/AudioBusManager.hpp"

#include <QDialog>
#include <QPointer>

#include <array>
#include <vector>

class QComboBox;
class QEvent;
class QFrame;
class QGridLayout;
class QLabel;
class QPushButton;
class QScrollArea;
class QTabWidget;
class QVBoxLayout;

class AudioRoutingDialog : public QDialog {
    Q_OBJECT

public:
    explicit AudioRoutingDialog(AudioBusManager *busManager, QWidget *parent = nullptr);
    ~AudioRoutingDialog() override = default;

public slots:
    void syncFromManager();
    void syncAsioFromManager();

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void onRefreshClicked();
    void onAsioDriverChanged(int index);
    void onAsioAutoMapStereo();
    void onAsioClearAll();

private:
    void setupUi();
    void setupSystemTab(QWidget *tab);
    void setupAsioTab(QWidget *tab);
    void applyTheme();
    void rebuildDeviceCombos();
    void rebuildHeadphoneCombo();
    void updateBusStatusLabels();
    void rebuildAsioMatrix(const AudioBusManager::AsioOutputState &state);
    void updateAsioStatusBadge(const AudioBusManager::AsioOutputState &state);
    void populateAsioRouteCombo(QComboBox *combo, int obsTrackChannels, int64_t currentRoute);
    QString formatAsioTrackChannelLabel(int trackIdx, int channelIdx) const;

    QPointer<AudioBusManager> busManager_;
    bool syncingUi_ = false;
    bool syncingAsio_ = false;
    bool applyingTheme_ = false;

    QTabWidget *tabs_ = nullptr;
    QVBoxLayout *systemTabLayout_ = nullptr;
    QWidget *asioTab_ = nullptr;

    std::array<QComboBox *, AudioBusManager::kBusCount> busCombos_{};
    std::array<QLabel *, AudioBusManager::kBusCount> busStatusLabels_{};

    QComboBox *headphoneCombo_ = nullptr;
    QPushButton *refreshBtn_ = nullptr;

    // Saída ASIO (OBS 33.1+ win-asio)
    QFrame *asioUnavailableCard_ = nullptr;
    QLabel *asioUnavailableLabel_ = nullptr;
    QWidget *asioAvailableContainer_ = nullptr;
    QComboBox *asioDriverCombo_ = nullptr;
    QLabel *asioStatusLabel_ = nullptr;
    QPushButton *asioControlPanelBtn_ = nullptr;
    QPushButton *asioResetBtn_ = nullptr;
    QPushButton *asioAutoMapBtn_ = nullptr;
    QPushButton *asioClearAllBtn_ = nullptr;
    QScrollArea *asioMatrixScroll_ = nullptr;
    QWidget *asioMatrixContainer_ = nullptr;
    QGridLayout *asioMatrixGrid_ = nullptr;
    QLabel *asioPromptLabel_ = nullptr;
    std::vector<QComboBox *> asioChannelCombos_;
    std::vector<int> asioChannelIndices_;
};
