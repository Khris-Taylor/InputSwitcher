#pragma once

#include "core/PlaylistController.hpp"

#include <QPointer>
#include <QString>
#include <QWidget>

#include <obs.hpp>

class FloatingDockController;
class QCheckBox;
class QComboBox;
class QEvent;
class QGridLayout;
class QLabel;
class QMouseEvent;
class QPushButton;
class QResizeEvent;
class QShowEvent;
class QSlider;
class QSpinBox;
class QTableWidget;

class PlaylistEditorDialog : public QWidget {
    Q_OBJECT

public:
    explicit PlaylistEditorDialog(PlaylistController *controller,
                                  const OBSWeakSource &sceneWeak = {},
                                  QWidget *parent = nullptr);
    ~PlaylistEditorDialog() override;

    const OBSWeakSource &sceneWeak() const { return sceneWeak_; }
    void setSceneWeak(const OBSWeakSource &sceneWeak);
    void openForScene(const OBSWeakSource &sceneWeak);
    void refreshPlaylistSelector();

    FloatingDockController *dockController() const { return dockController_; }
    bool isDetached() const;
    void setDetached(bool detached);
    void ensureDockFeatures();

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;

private slots:
    void onAddFilesClicked();
    void onMoveUpClicked();
    void onMoveDownClicked();
    void onEnableAllClicked();
    void onDisableAllClicked();
    void onRemoveSelectedClicked();
    void onClearAllClicked();
    void onTableCellChanged(int row, int col);
    void onTableCellClicked(int row, int col);
    void onTableCellDoubleClicked(int row, int col);
    void syncFromController();
    void onProgressUpdated(const QString &sceneName, qint64 currentMs, qint64 durationMs, bool playing);

private:
    void setupUi();
    void applyTheme();
    void updateButtonStates();
    void updateFloatButtonState();
    void updateResponsiveLayout();
    void setStatusText(const QString &text);
    void updateStatusLabelElision();
    void hideEditorPanel();
    QString currentSceneName() const;
    static QString formatCountdown(qint64 currentMs, qint64 durationMs);
    static QString formatDurationHhMmSs(qint64 durationMs);
    static QString mediaTypeLabel(PlaylistMediaType type);

    QPointer<PlaylistController> controller_;
    OBSWeakSource sceneWeak_;
    FloatingDockController *dockController_ = nullptr;

    QWidget *headerWidget_ = nullptr;
    QComboBox *playlistCombo_ = nullptr;
    QLabel *titleLabel_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QLabel *timeLabel_ = nullptr;
    QPushButton *moveDockBtn_ = nullptr;
    QPushButton *floatToggleBtn_ = nullptr;
    QSlider *progressSlider_ = nullptr;

    QGridLayout *optsGrid_ = nullptr;
    QCheckBox *autoplayCheck_ = nullptr;
    QCheckBox *autoAdvanceCheck_ = nullptr;
    QCheckBox *loopCheck_ = nullptr;
    QCheckBox *stopOnLeaveCheck_ = nullptr;
    QCheckBox *restartOnLeaveCheck_ = nullptr;
    QWidget *transitionWidget_ = nullptr;
    QLabel *transitionLabel_ = nullptr;
    QComboBox *transitionModeCombo_ = nullptr;
    QSpinBox *transitionDurationSpin_ = nullptr;

    QTableWidget *itemsTable_ = nullptr;

    QPushButton *addFilesBtn_ = nullptr;
    QPushButton *moveUpBtn_ = nullptr;
    QPushButton *moveDownBtn_ = nullptr;
    QPushButton *enableAllBtn_ = nullptr;
    QPushButton *disableAllBtn_ = nullptr;
    QPushButton *removeBtn_ = nullptr;
    QPushButton *clearBtn_ = nullptr;

    QPushButton *prevBtn_ = nullptr;
    QPushButton *playPauseBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;
    QPushButton *nextBtn_ = nullptr;
    QLabel *hintLabel_ = nullptr;
    QPushButton *hideBtn_ = nullptr;

    bool syncingUi_ = false;
    bool isSeeking_ = false;
    qint64 cachedDurationMs_ = 0;
    QString rawStatusText_;
    int lastCompactTier_ = -1;
    bool applyingTheme_ = false;
    bool isPlayingUi_ = false;
};
