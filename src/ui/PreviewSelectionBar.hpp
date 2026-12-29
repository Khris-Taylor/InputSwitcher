#pragma once

#include <QFrame>
#include <QString>

#include <obs.hpp>
#include <obs-frontend-api.h>

#include <atomic>
#include <vector>

class QComboBox;
class QEvent;
class QLabel;
class QPushButton;

class PreviewSelectionBar : public QFrame {
    Q_OBJECT

public:
    explicit PreviewSelectionBar(QWidget *parent = nullptr);
    ~PreviewSelectionBar() override;

    void initialize();
    void shutdown();

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void onItemComboActivated(int comboIndex);
    void onVisibilityToggled(bool visible);
    void onLockToggled(bool locked);
    void onAdjustMenuClicked();

private:
    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onSceneSignal(void *privateData, calldata_t *cd);

    void setupUi();
    void applyTheme();
    void rebindPreviewScene();
    void scheduleRefresh();
    void refreshFromPreviewScene();
    OBSSource acquireActivePreviewScene() const;

    // Classic OBS Transform, Order & Source helpers for selected PVW items
    void openEditTransform();
    void copySelectedTransform();
    void pasteTransformToSelected();
    void resetSelectedTransform();
    void rotateSelected(float deltaDeg);
    void flipSelected(bool horizontal);
    void fitOrStretchSelected(bool stretch);
    void centerSelected(bool centerHoriz, bool centerVert);
    void moveSelectedOrder(enum obs_order_movement movement);
    void openSelectedProperties();
    void openSelectedFilters();
    void openSelectedInteraction();

    QLabel *inputLabel_ = nullptr;
    QLabel *selLabel_ = nullptr;
    QComboBox *itemCombo_ = nullptr;
    QPushButton *visBtn_ = nullptr;
    QPushButton *lockBtn_ = nullptr;
    QPushButton *adjustMenuBtn_ = nullptr;

    std::vector<OBSSignal> sceneSignals_;
    OBSWeakSource boundSceneWeak_;

    std::atomic<bool> refreshPending_{false};
    std::atomic<bool> shutDown_{false};
    bool initialized_ = false;
    bool callbackRegistered_ = false;
    bool syncingUi_ = false;
    bool applyingTheme_ = false;
};
