#pragma once

#include <QObject>
#include <QPointer>
#include <QRect>
#include <QSize>
#include <QString>
#include <Qt>

#include <vector>

class QDockWidget;
class QLayout;
class QMainWindow;
class QMenu;
class QWidget;

class FloatingDockController : public QObject {
    Q_OBJECT

public:
    enum class DockPlacement {
        TabbedMain,
        TopLeft,
        TopRight,
        BottomLeft,
        BottomRight,
    };

    enum class DockConflictMode {
        Tabify,
        Split,
    };

    explicit FloatingDockController(QWidget *content,
                                    const QString &windowTitle,
                                    Qt::DockWidgetArea defaultArea,
                                    QObject *parent = nullptr,
                                    const QString &explicitSettingsKey = QString());
    ~FloatingDockController() override;

    void setSettingsKey(const QString &key);
    void setPeerController(FloatingDockController *peer);
    void attachToCurrentHostDock();
    bool isDetached() const;
    bool isGroupedInFloatingWindow() const;
    void setDetached(bool detached);
    void setPanelVisible(bool visible);
    bool isPanelVisible() const { return panelVisible_; }
    void detachIntoFloatingGroup(FloatingDockController *targetFloatingPeer);
    void separateFromFloatingGroup();
    void focusFloatingPanel();
    void moveToPlacement(DockPlacement placement,
                         DockConflictMode conflictMode = DockConflictMode::Tabify,
                         FloatingDockController *targetPeer = nullptr);
    void populatePlacementMenu(QMenu *menu);
    void beginSystemDrag();
    void suspendForClassicMode();
    void prepareForShutdown();

    static void applySavedLayout(QMainWindow *mw);
    static void saveAllPlacements();

    QDockWidget *hostDock() const;
    bool isShuttingDown() const { return shuttingDown_; }

    [[nodiscard]] DockPlacement currentPlacement() const { return currentPlacement_; }
    void setCurrentPlacement(DockPlacement placement);
    [[nodiscard]] QString windowTitle() const { return windowTitle_; }
    [[nodiscard]] QString panelShortName() const;

signals:
    void detachedChanged(bool detached);

private:
    [[nodiscard]] QString settingsKey() const;
    void loadPlacementState();
    void reattachWidgetToDock();
    void detachFromFloatingWindowOnly(bool immediateDelete = false);
    void removeHostDockFromMainWindow();

    QPointer<QWidget> content_;
    QString windowTitle_;
    QString explicitSettingsKey_;
    Qt::DockWidgetArea defaultArea_ = Qt::BottomDockWidgetArea;
    QPointer<FloatingDockController> peerController_;
    DockPlacement currentPlacement_ = DockPlacement::TabbedMain;
    int tabGroupId_ = 1;
    int floatingGroupId_ = 0;
    int layoutOrder_ = 0;

    QPointer<QDockWidget> hostDock_;
    QPointer<QWidget> originalParent_;
    QPointer<QLayout> originalLayout_;
    QPointer<QWidget> floatingWindow_;

    bool shuttingDown_ = false;
    bool panelVisible_ = true;
    bool savedDetached_ = false;
    QRect savedFloatingGeometry_;
    QSize savedDockSize_;

    static std::vector<FloatingDockController *> s_controllers;
    static int s_nextGroupId;
    static int s_nextFloatingGroupId;
    static int s_nextOrder;
    static bool s_applyingLayout;
};
