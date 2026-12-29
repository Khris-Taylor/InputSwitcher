#pragma once

#include <QDialog>
#include <QPointer>
#include <QString>

class LicenseManager;
class QEvent;
class QFrame;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;

class LicenseDialog : public QDialog {
    Q_OBJECT

public:
    explicit LicenseDialog(LicenseManager *licenseManager, QWidget *parent = nullptr);
    ~LicenseDialog() override = default;

    void setFeatureHint(const QString &hintText);

    static void showForFeature(QWidget *parent, const QString &featureHint = QString());

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void onCopyMachineIdClicked();
    void onActivateClicked();
    void onDeactivateClicked();
    void onPurchaseClicked();
    void onLicenseStateChanged();

private:
    void setupUi();
    void applyTheme();
    void syncFromManager();
    void setFeedback(const QString &text, bool isError);

    QPointer<LicenseManager> licenseManager_;
    QString featureHint_;

    QFrame *hintBanner_ = nullptr;
    QLabel *hintLabel_ = nullptr;

    QFrame *statusCard_ = nullptr;
    QLabel *statusBadge_ = nullptr;
    QLabel *statusTitle_ = nullptr;
    QLabel *statusDetails_ = nullptr;

    QLineEdit *machineIdEdit_ = nullptr;
    QPushButton *copyMidBtn_ = nullptr;

    QPlainTextEdit *keyEdit_ = nullptr;
    QPushButton *activateBtn_ = nullptr;
    QPushButton *deactivateBtn_ = nullptr;
    QPushButton *purchaseBtn_ = nullptr;
    QPushButton *siteLinkBtn_ = nullptr;
    QLabel *feedbackLabel_ = nullptr;

    bool applyingTheme_ = false;
};
