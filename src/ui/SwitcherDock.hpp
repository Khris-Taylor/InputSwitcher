#pragma once

#include "core/InputManager.hpp"

#include <QPointer>
#include <QString>
#include <QWidget>
#include <vector>

class AudioBusManager;
class QButtonGroup;
class QEvent;
class QFrame;
class QHBoxLayout;
class QHideEvent;
class QLabel;
class QPushButton;
class QResizeEvent;
class QScrollArea;
class QSlider;
class DskEngine;
class FloatingDockController;
class InputCardWidget;
class InputLayersDialog;
class PlaylistEditorDialog;
class TriggerManager;
class WorkspaceLayoutManager;

class SwitcherDock : public QWidget {
    Q_OBJECT

public:
    explicit SwitcherDock(DskEngine *dskEngine = nullptr,
                          WorkspaceLayoutManager *layoutManager = nullptr,
                          QWidget *parent = nullptr);
    ~SwitcherDock() override;

    void updateStudioModeState(bool enabled);
    void updateSwitcherModeState(bool enabled);
    void setAudioBusManager(AudioBusManager *audioBusManager);
    void setTriggerManager(TriggerManager *triggerManager);
    InputManager *inputManager() const { return inputManager_; }
    PlaylistEditorDialog *playlistEditorWidget() const;
    void ensureDockFeatures();
    bool isDetached() const;
    void setDetached(bool detached);
    FloatingDockController *dockController() const { return dockController_; }

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

public slots:
    void openAddInputDialog();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onStudioModeToggled(bool checked);
    void onInputsChanged(const std::vector<InputEntry> &entries);
    void onTallyChanged(const OBSWeakSource &programWeak, const OBSWeakSource &previewWeak);
    void onDskSlotsChanged();
    void syncAfvButtons();
    void syncTriggerBadges();
    void onCategoriesChanged();
    void onAddCategoryClicked();
    void onLayersInputRequested(const OBSWeakSource &weakSource);
    void onRenameInputRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void onRemoveInputRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void onDuplicateInputRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void onVirtualInputRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void onCardAfvToggled(const OBSWeakSource &weakSource, bool enabled);
    void onCardCollapsedToggled(const OBSWeakSource &weakSource, bool collapsed);

private:
    void setupUi();
    void applyTheme();
    void updateFloatButtonState();
    void rebuildCategoryBar();
    void relayoutGrid(bool force = false);
    void updateVisibleCardPreviews();
    void syncDskButtons();
    void updateCountLabel(size_t visibleCount);
    void setCardZoomPercent(int zoomPct, bool persist = true);
    void updateDropTarget(InputCardWidget *draggedCard, const QPoint &globalPos, bool commitMove);

    QPushButton *studioModeBtn_ = nullptr;
    QPushButton *switcherModeBtn_ = nullptr;
    QScrollArea *categoryScroll_ = nullptr;
    QWidget *categoryContainer_ = nullptr;
    QHBoxLayout *categoryBarLayout_ = nullptr;
    QButtonGroup *categoryGroup_ = nullptr;
    QPushButton *addCategoryBtn_ = nullptr;
    QPushButton *zoomSmallBtn_ = nullptr;
    QPushButton *zoomMedBtn_ = nullptr;
    QPushButton *zoomLargeBtn_ = nullptr;
    QSlider *zoomSlider_ = nullptr;
    QLabel *zoomPctLabel_ = nullptr;
    QLabel *countLabel_ = nullptr;
    QPushButton *moveDockBtn_ = nullptr;
    QPushButton *floatToggleBtn_ = nullptr;
    QLabel *emptyLabel_ = nullptr;
    QScrollArea *scrollArea_ = nullptr;
    QWidget *gridContainer_ = nullptr;
    QFrame *dropIndicator_ = nullptr;

    InputManager *inputManager_ = nullptr;
    DskEngine *dskEngine_ = nullptr;
    QPointer<AudioBusManager> audioBusManager_;
    QPointer<TriggerManager> triggerManager_;
    WorkspaceLayoutManager *layoutManager_ = nullptr;
    FloatingDockController *dockController_ = nullptr;
    void onPlaylistEditorRequested(const OBSWeakSource &weakSource);

    std::vector<InputCardWidget *> cards_;
    std::vector<QPushButton *> categoryButtons_;
    QPointer<InputLayersDialog> layersDialog_;
    QPointer<PlaylistEditorDialog> playlistDialog_;
    QString activeCategoryId_ = QString::fromLatin1(InputManager::kCatAll);
    int cardZoomPct_ = 100;
    int lastLayoutWidth_ = -1;
    bool applyingTheme_ = false;
    OBSWeakSource lastProgramWeak_;
    OBSWeakSource lastPreviewWeak_;
};
