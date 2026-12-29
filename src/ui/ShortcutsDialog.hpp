#pragma once

#include <QDialog>
#include <QPointer>
#include <QString>

#include <vector>

class HotkeyManager;
class InputManager;
class QButtonGroup;
class QCheckBox;
class QCloseEvent;
class QComboBox;
class QEvent;
class QFrame;
class QHideEvent;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QScrollArea;
class QShowEvent;
class QTimer;
class QVBoxLayout;
class QWidget;

struct MidiMessage;
class ShortcutRuleCardWidget;

class ShortcutsDialog : public QDialog {
    Q_OBJECT

public:
    explicit ShortcutsDialog(HotkeyManager *hotkeyManager,
                             InputManager *inputManager,
                             QWidget *parent = nullptr);
    ~ShortcutsDialog() override;

    void openDialog();

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void onShortcutsChanged();
    void onLogsChanged();
    void onGlobalToggleClicked(bool checked);
    void onOnlySwitcherToggled(bool checked);
    void onAddShortcutClicked();
    void onClearScopeClicked(bool clearGlobal, bool clearProject, const QString &confirmTitle);
    void onMidiDevicesChanged();
    void onMidiInputReceived(const MidiMessage &message);
    void onMidiActivity(const QString &summary);

private:
    void setupUi();
    void applyStyle();
    void refreshAll();
    void refreshHeader();
    void refreshMidiBar();
    void refreshCardsArea();
    void refreshCardStatusesAndVisibility();
    void refreshLogsArea();
    void showForbiddenKeyWarning(const QString &keyText, const QString &reason);
    void locateAndRevealRule(const QString &ruleId, const QString &bannerText);
    void showLocatedRule(const QString &ruleId, const QString &bannerText);
    void clearLocatedHighlight();
    void openRuleEditor(const QString &existingRuleId);
    void updateRuleDropTarget(ShortcutRuleCardWidget *dragged, const QPoint &globalPos, bool commitDrop);
    void installAppEventFilter();
    void removeAppEventFilter();
    void endAnyCapture();

    QPointer<HotkeyManager> hotkeyManager_;
    QPointer<InputManager> inputManager_;

    QPushButton *globalToggleBtn_ = nullptr;
    QCheckBox *onlySwitcherCheck_ = nullptr;
    QLabel *summaryLabel_ = nullptr;
    QPushButton *presetsBtn_ = nullptr;
    QPushButton *addShortcutBtn_ = nullptr;

    QLabel *midiStatusBadge_ = nullptr;
    QComboBox *midiDefaultOutCombo_ = nullptr;
    QPushButton *midiRefreshBtn_ = nullptr;
    QLabel *midiActivityLabel_ = nullptr;

    QButtonGroup *scopeGroup_ = nullptr;
    QPushButton *scopeAllBtn_ = nullptr;
    QPushButton *scopeGlobalBtn_ = nullptr;
    QPushButton *scopeProjectBtn_ = nullptr;
    int activeScopeFilter_ = -1; // -1 = Todos, 0 = Global, 1 = Project

    QButtonGroup *categoryGroup_ = nullptr;
    QLineEdit *searchEdit_ = nullptr;
    QString activeCategoryFilter_; // vazio = Todos
    QString searchQuery_;

    QLabel *warningBanner_ = nullptr;
    QTimer *warningTimer_ = nullptr;
    QLabel *locateBanner_ = nullptr;
    QTimer *locateTimer_ = nullptr;

    QScrollArea *cardsScrollArea_ = nullptr;
    QWidget *cardsContainer_ = nullptr;
    QVBoxLayout *cardsLayout_ = nullptr;
    QFrame *dropIndicator_ = nullptr;
    QLabel *emptyLabel_ = nullptr;
    std::vector<ShortcutRuleCardWidget *> ruleCards_;
    QString highlightedRuleId_;
    quint64 lastLocateCombo_ = 0;
    int lastLocateCycleIdx_ = -1;
    quint64 lastLocateMidiKey_ = 0;
    int lastLocateMidiCycleIdx_ = -1;
    qint64 lastLocateContinuousMs_ = 0;
    bool appFilterInstalled_ = false;
    bool editorOpen_ = false;

    QListWidget *logList_ = nullptr;
    QPushButton *clearLogBtn_ = nullptr;

    bool localEditInProgress_ = false;
    bool refreshingMidiCombo_ = false;
    bool applyingTheme_ = false;
};
