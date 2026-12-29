#pragma once

#include "core/MultistreamManager.hpp"

#include <QDialog>
#include <QPointer>

#include <vector>

class QCheckBox;
class QEvent;
class QFrame;
class QLabel;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

class MultistreamDialog : public QDialog {
    Q_OBJECT

public:
    explicit MultistreamDialog(MultistreamManager *manager, QWidget *parent = nullptr);
    ~MultistreamDialog() override = default;

public slots:
    void syncUiFromManager();

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void updateLiveStats();

private:
    struct TargetCardWidgets {
        QFrame *card = nullptr;
        QLabel *nameLabel = nullptr;
        QLabel *orientationBadge = nullptr;
        QLabel *statusPill = nullptr;
        QLabel *liveStatsLabel = nullptr;
        QLabel *configSummaryLabel = nullptr;
        QCheckBox *syncCheck = nullptr;
        QPushButton *toggleBtn = nullptr;
        QPushButton *editBtn = nullptr;
        QPushButton *duplicateBtn = nullptr;
        QPushButton *removeBtn = nullptr;
        QLabel *errorLabel = nullptr;
    };

    void setupUi();
    void applyTheme();
    void rebuildCards();
    TargetCardWidgets createTargetCard(int index, QWidget *parent);
    void openAddDialog();
    void openEditDialog(int index);
    void openDuplicateDialog(int index);
    void openMainEditDialog();
    void openPoolDialog();
    void updateMainStreamCard();
    void openObsSettings();
    static QString formatElapsed(qint64 seconds);

    QPointer<MultistreamManager> manager_;
    std::vector<TargetCardWidgets> cards_;

    QLabel *summaryLabel_ = nullptr;
    QPushButton *addTargetBtn_ = nullptr;
    QPushButton *poolConfigBtn_ = nullptr;
    QPushButton *startAllBtn_ = nullptr;
    QPushButton *stopAllBtn_ = nullptr;

    QFrame *mainCard_ = nullptr;
    QLabel *mainStatusPill_ = nullptr;
    QLabel *mainLiveStatsLabel_ = nullptr;
    QLabel *mainSummaryLabel_ = nullptr;
    QPushButton *mainToggleBtn_ = nullptr;
    QPushButton *mainEditBtn_ = nullptr;
    QLabel *additionalSectionLabel_ = nullptr;

    QLabel *emptyHintLabel_ = nullptr;
    QScrollArea *scrollArea_ = nullptr;
    QWidget *cardsHost_ = nullptr;
    QVBoxLayout *cardsLayout_ = nullptr;

    bool syncingUi_ = false;
    bool applyingTheme_ = false;
};
