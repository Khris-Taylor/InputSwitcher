#pragma once

#include "core/TriggerManager.hpp"

#include <QDialog>
#include <QPointer>
#include <QString>

#include <vector>

class InputManager;
class QEvent;
class QFrame;
class QLabel;
class QListWidget;
class QPoint;
class QPushButton;
class QScrollArea;
class QTimer;
class QVBoxLayout;
class QWidget;

class TriggerRuleCardWidget;

class TriggerManagerDialog : public QDialog {
    Q_OBJECT

public:
    explicit TriggerManagerDialog(TriggerManager *triggerManager,
                                  InputManager *inputManager,
                                  QWidget *parent = nullptr);
    ~TriggerManagerDialog() override = default;

    void openGlobalOverview();
    void openForInput(const QString &sceneName);

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void onTriggersChanged();
    void onLogsChanged();
    void onInputFilterSelected();
    void onAddTriggerClicked();
    void onGlobalToggleClicked(bool checked);
    void onInputToggleClicked(bool checked);

private:
    void setupUi();
    void applyStyle();
    void refreshAll();
    void refreshSidebar();
    void refreshRulesArea();
    void refreshLogsArea();
    void selectFilterScene(const QString &sceneName);
    void openRuleEditor(const QString &existingRuleId);
    void locateAndRevealRule(const QString &ruleId, const QString &sourceSceneName, const QString &bannerText);
    void showLocatedRule(const QString &ruleId, const QString &bannerText);
    void clearLocatedHighlight();
    void updateRuleDropTarget(TriggerRuleCardWidget *dragged, const QPoint &globalPos, bool commitDrop);

    QPointer<TriggerManager> triggerManager_;
    QPointer<InputManager> inputManager_;

    QString filterSceneName_; // Vazio = Todos os Inputs
    bool buildingSidebar_ = false;
    bool localEditInProgress_ = false;
    bool editorOpen_ = false;
    bool applyingTheme_ = false;

    QPushButton *globalToggleBtn_ = nullptr;
    QLabel *summaryLabel_ = nullptr;
    QPushButton *resetAllBtn_ = nullptr;
    QPushButton *addRuleBtn_ = nullptr;

    QListWidget *sidebarList_ = nullptr;
    QWidget *inputControlBar_ = nullptr;
    QPushButton *inputToggleBtn_ = nullptr;
    QPushButton *inputResetBtn_ = nullptr;

    QLabel *locateBanner_ = nullptr;
    QTimer *locateTimer_ = nullptr;

    QScrollArea *rulesScrollArea_ = nullptr;
    QWidget *rulesContainer_ = nullptr;
    QVBoxLayout *rulesLayout_ = nullptr;
    QFrame *dropIndicator_ = nullptr;
    QLabel *emptyRulesLabel_ = nullptr;
    std::vector<TriggerRuleCardWidget *> ruleCards_;
    QString highlightedRuleId_;

    QListWidget *logList_ = nullptr;
    QPushButton *clearLogBtn_ = nullptr;
};
