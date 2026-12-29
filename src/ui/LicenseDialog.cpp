#include "ui/LicenseDialog.hpp"

#include "core/I18n.hpp"
#include "core/LicenseManager.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs.h>

#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QEvent>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStyle>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <array>

namespace i18n = obs_inputswitcher::i18n;
namespace lg = obs_inputswitcher::license_gate;

LicenseDialog::LicenseDialog(LicenseManager *licenseManager, QWidget *parent)
    : QDialog(parent),
      licenseManager_(licenseManager ? licenseManager : LicenseManager::instance())
{
    setObjectName(QStringLiteral("LicenseDialog"));
    setWindowTitle(i18n::tr("License.DialogTitle"));
    ThemeStyle::applyAppIcon(this);
    setMinimumWidth(560);
    setModal(true);

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    if (licenseManager_) {
        connect(licenseManager_, &LicenseManager::licenseStateChanged,
                this, &LicenseDialog::onLicenseStateChanged);
    }

    syncFromManager();
}

void LicenseDialog::showForFeature(QWidget *parent, const QString &featureHint)
{
    LicenseDialog dlg(LicenseManager::instance(), parent);
    if (!featureHint.isEmpty()) {
        dlg.setFeatureHint(featureHint);
    }
    dlg.exec();
}

void LicenseDialog::setFeatureHint(const QString &hintText)
{
    featureHint_ = hintText.trimmed();
    if (hintBanner_ && hintLabel_) {
        const bool show = !featureHint_.isEmpty();
        hintBanner_->setVisible(show);
        hintLabel_->setText(featureHint_);
    }
}

void LicenseDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void LicenseDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 14);
    root->setSpacing(10);

    // Optional contextual feature hint banner (shown when triggered from a PRO control)
    hintBanner_ = new QFrame(this);
    hintBanner_->setObjectName(QStringLiteral("LicenseHintBanner"));
    auto *hintLay = new QHBoxLayout(hintBanner_);
    hintLay->setContentsMargins(10, 7, 10, 7);
    hintLabel_ = new QLabel(hintBanner_);
    hintLabel_->setWordWrap(true);
    hintLay->addWidget(hintLabel_);
    hintBanner_->setVisible(false);
    root->addWidget(hintBanner_);

    // Status Card
    statusCard_ = new QFrame(this);
    statusCard_->setObjectName(QStringLiteral("LicenseStatusCard"));
    auto *statusLay = new QVBoxLayout(statusCard_);
    statusLay->setContentsMargins(12, 10, 12, 10);
    statusLay->setSpacing(4);

    auto *statusTop = new QHBoxLayout();
    statusTop->setSpacing(8);
    const QIcon brandIcon = ThemeStyle::appIcon();
    if (!brandIcon.isNull()) {
        auto *iconLbl = new QLabel(statusCard_);
        iconLbl->setFixedSize(24, 24);
        iconLbl->setPixmap(brandIcon.pixmap(24, 24));
        statusTop->addWidget(iconLbl, 0, Qt::AlignVCenter);
    }
    statusBadge_ = new QLabel(statusCard_);
    statusBadge_->setObjectName(QStringLiteral("LicenseStatusBadge"));
    statusBadge_->setProperty("tone", QStringLiteral("neutral"));
    statusTitle_ = new QLabel(statusCard_);
    statusTitle_->setObjectName(QStringLiteral("LicenseStatusTitle"));
    statusTop->addWidget(statusBadge_, 0, Qt::AlignLeft);
    statusTop->addWidget(statusTitle_, 1);
    statusLay->addLayout(statusTop);

    statusDetails_ = new QLabel(statusCard_);
    statusDetails_->setObjectName(QStringLiteral("LicenseStatusDetails"));
    statusDetails_->setWordWrap(true);
    statusDetails_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    statusLay->addWidget(statusDetails_);
    root->addWidget(statusCard_);

    // Machine ID Section (needed for Pro Single-Machine keys)
    auto *midCard = new QFrame(this);
    midCard->setObjectName(QStringLiteral("LicenseSectionCard"));
    auto *midLay = new QVBoxLayout(midCard);
    midLay->setContentsMargins(12, 9, 12, 9);
    midLay->setSpacing(5);

    auto *midHeader = new QLabel(i18n::tr("License.MachineIdTitle"), midCard);
    midHeader->setObjectName(QStringLiteral("LicenseSectionTitle"));
    midLay->addWidget(midHeader);

    auto *midRow = new QHBoxLayout();
    midRow->setSpacing(6);
    machineIdEdit_ = new QLineEdit(midCard);
    machineIdEdit_->setObjectName(QStringLiteral("MachineIdEdit"));
    machineIdEdit_->setReadOnly(true);
    copyMidBtn_ = new QPushButton(i18n::tr("License.CopyMachineId"), midCard);
    copyMidBtn_->setCursor(Qt::PointingHandCursor);
    connect(copyMidBtn_, &QPushButton::clicked, this, &LicenseDialog::onCopyMachineIdClicked);
    midRow->addWidget(machineIdEdit_, 1);
    midRow->addWidget(copyMidBtn_, 0);
    midLay->addLayout(midRow);

    auto *midHint = new QLabel(i18n::tr("License.MachineIdHint"), midCard);
    midHint->setObjectName(QStringLiteral("LicenseMutedHint"));
    midHint->setWordWrap(true);
    midLay->addWidget(midHint);
    root->addWidget(midCard);

    // Offline Key Activation Section
    auto *keyCard = new QFrame(this);
    keyCard->setObjectName(QStringLiteral("LicenseSectionCard"));
    auto *keyLay = new QVBoxLayout(keyCard);
    keyLay->setContentsMargins(12, 9, 12, 9);
    keyLay->setSpacing(6);

    auto *keyHeader = new QLabel(i18n::tr("License.KeySectionTitle"), keyCard);
    keyHeader->setObjectName(QStringLiteral("LicenseSectionTitle"));
    keyLay->addWidget(keyHeader);

    keyEdit_ = new QPlainTextEdit(keyCard);
    keyEdit_->setObjectName(QStringLiteral("LicenseKeyEdit"));
    keyEdit_->setPlaceholderText(i18n::tr("License.KeyPlaceholder"));
    keyEdit_->setFixedHeight(66);
    keyLay->addWidget(keyEdit_);

    feedbackLabel_ = new QLabel(keyCard);
    feedbackLabel_->setObjectName(QStringLiteral("LicenseFeedbackLabel"));
    feedbackLabel_->setWordWrap(true);
    feedbackLabel_->setVisible(false);
    keyLay->addWidget(feedbackLabel_);

    auto *keyBtnRow = new QHBoxLayout();
    keyBtnRow->setSpacing(6);
    activateBtn_ = new QPushButton(i18n::tr("License.ActivateBtn"), keyCard);
    activateBtn_->setObjectName(QStringLiteral("PrimaryActionBtn"));
    activateBtn_->setCursor(Qt::PointingHandCursor);
    connect(activateBtn_, &QPushButton::clicked, this, &LicenseDialog::onActivateClicked);

    deactivateBtn_ = new QPushButton(i18n::tr("License.RemoveBtn"), keyCard);
    deactivateBtn_->setCursor(Qt::PointingHandCursor);
    connect(deactivateBtn_, &QPushButton::clicked, this, &LicenseDialog::onDeactivateClicked);

    keyBtnRow->addWidget(activateBtn_);
    keyBtnRow->addWidget(deactivateBtn_);
    keyBtnRow->addStretch(1);
    keyLay->addLayout(keyBtnRow);
    root->addWidget(keyCard);

    // Free vs Pro Comparison Card
    auto *cmpCard = new QFrame(this);
    cmpCard->setObjectName(QStringLiteral("LicenseSectionCard"));
    auto *cmpLay = new QVBoxLayout(cmpCard);
    cmpLay->setContentsMargins(12, 9, 12, 9);
    cmpLay->setSpacing(6);

    auto *cmpTitle = new QLabel(i18n::tr("License.CompareTitle"), cmpCard);
    cmpTitle->setObjectName(QStringLiteral("LicenseSectionTitle"));
    cmpLay->addWidget(cmpTitle);

    auto *grid = new QGridLayout();
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(12);
    grid->setVerticalSpacing(4);

    auto addHeader = [&](int col, const QString &text) {
        auto *lbl = new QLabel(text, cmpCard);
        lbl->setObjectName(QStringLiteral("LicenseTableHeader"));
        grid->addWidget(lbl, 0, col);
    };
    addHeader(0, i18n::tr("License.ColFeature"));
    addHeader(1, i18n::tr("License.ColFree"));
    addHeader(2, i18n::tr("License.ColPro"));

    const std::array<std::array<const char *, 3>, 8> rows = {{
        {{"License.Row.Dsk", "License.Row.DskFree", "License.Row.DskPro"}},
        {{"License.Row.Playlist", "License.Row.PlaylistFree", "License.Row.PlaylistPro"}},
        {{"License.Row.Buses", "License.Row.BusesFree", "License.Row.BusesPro"}},
        {{"License.Row.Multistream", "License.Row.MultistreamFree", "License.Row.MultistreamPro"}},
        {{"License.Row.VideoOutputs", "License.Row.VideoOutputsFree", "License.Row.VideoOutputsPro"}},
        {{"License.Row.Vertical", "License.Row.VerticalFree", "License.Row.VerticalPro"}},
        {{"License.Row.Triggers", "License.Row.TriggersFree", "License.Row.TriggersPro"}},
        {{"License.Row.Midi", "License.Row.MidiFree", "License.Row.MidiPro"}},
    }};

    for (size_t r = 0; r < rows.size(); ++r) {
        auto *feat = new QLabel(i18n::tr(rows[r][0]), cmpCard);
        auto *freeLbl = new QLabel(i18n::tr(rows[r][1]), cmpCard);
        freeLbl->setObjectName(QStringLiteral("LicenseMutedHint"));
        auto *proLbl = new QLabel(i18n::tr(rows[r][2]), cmpCard);
        proLbl->setObjectName(QStringLiteral("LicenseProCell"));
        grid->addWidget(feat, static_cast<int>(r) + 1, 0);
        grid->addWidget(freeLbl, static_cast<int>(r) + 1, 1);
        grid->addWidget(proLbl, static_cast<int>(r) + 1, 2);
    }
    grid->setColumnStretch(0, 2);
    grid->setColumnStretch(1, 2);
    grid->setColumnStretch(2, 3);
    cmpLay->addLayout(grid);

    auto *tiersNote = new QLabel(i18n::tr("License.TiersSummary"), cmpCard);
    tiersNote->setObjectName(QStringLiteral("LicenseMutedHint"));
    tiersNote->setWordWrap(true);
    cmpLay->addWidget(tiersNote);
    root->addWidget(cmpCard);

    // Bottom action row
    auto *footer = new QHBoxLayout();
    footer->setSpacing(10);
    purchaseBtn_ = new QPushButton(i18n::tr("License.PurchaseBtn"), this);
    purchaseBtn_->setObjectName(QStringLiteral("PurchaseProBtn"));
    purchaseBtn_->setToolTip(i18n::tr("License.PurchaseTooltip"));
    purchaseBtn_->setCursor(Qt::PointingHandCursor);
    connect(purchaseBtn_, &QPushButton::clicked, this, &LicenseDialog::onPurchaseClicked);
    footer->addWidget(purchaseBtn_);

    siteLinkBtn_ = new QPushButton(QStringLiteral("inputswitcher.app"), this);
    siteLinkBtn_->setObjectName(QStringLiteral("SiteLinkBtn"));
    siteLinkBtn_->setFlat(true);
    siteLinkBtn_->setCursor(Qt::PointingHandCursor);
    siteLinkBtn_->setToolTip(QStringLiteral("https://inputswitcher.app"));
    connect(siteLinkBtn_, &QPushButton::clicked, this, []() {
        QDesktopServices::openUrl(QUrl(QStringLiteral("https://inputswitcher.app/")));
    });
    footer->addWidget(siteLinkBtn_);

    footer->addStretch(1);
    auto *closeBtn = new QPushButton(i18n::tr("License.CloseBtn"), this);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    footer->addWidget(closeBtn);
    root->addLayout(footer);
}

void LicenseDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
    const ThemeStyle::BadgeColors ok = ThemeStyle::badge(t, ThemeStyle::Tone::Success);
    const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
    const ThemeStyle::BadgeColors err = ThemeStyle::badge(t, ThemeStyle::Tone::Danger);

    setStyleSheet(QStringLiteral(
        "QDialog#LicenseDialog { background-color: %1; color: %2; }"
        "QFrame#LicenseHintBanner {"
        "  background-color: %14; border: 1px solid %15; border-radius: 6px;"
        "}"
        "QFrame#LicenseHintBanner QLabel { color: %16; font-weight: 600; font-size: 12px; }"
        "QFrame#LicenseStatusCard, QFrame#LicenseSectionCard {"
        "  background-color: %3; border: 1px solid %4; border-radius: 6px;"
        "}"
        "QLabel#LicenseStatusTitle { color: %2; font-size: 13px; font-weight: 700; }"
        "QLabel#LicenseStatusDetails { color: %5; font-size: 12px; }"
        "QLabel#LicenseSectionTitle { color: %2; font-size: 12px; font-weight: 700; }"
        "QLabel#LicenseMutedHint { color: %5; font-size: 11px; }"
        "QLabel#LicenseTableHeader { color: %5; font-size: 11px; font-weight: 700; }"
        "QLabel#LicenseProCell { color: %17; font-size: 11px; font-weight: 600; }"
        "QLabel#LicenseStatusBadge {"
        "  border-radius: 4px; padding: 2px 8px; font-size: 11px; font-weight: 700;"
        "  background-color: %6; color: %2; border: 1px solid %4;"
        "}"
        "QLabel#LicenseStatusBadge[tone=\"pro\"] {"
        "  background-color: %18; color: %17; border: 1px solid %19;"
        "}"
        "QLabel#LicenseStatusBadge[tone=\"trial\"] {"
        "  background-color: %20; color: %21; border: 1px solid %22;"
        "}"
        "QLabel#LicenseStatusBadge[tone=\"warn\"] {"
        "  background-color: %14; color: %16; border: 1px solid %15;"
        "}"
        "QLabel#LicenseStatusBadge[tone=\"err\"] {"
        "  background-color: %23; color: %24; border: 1px solid %25;"
        "}"
        "QLineEdit#MachineIdEdit, QPlainTextEdit#LicenseKeyEdit {"
        "  background-color: %7; color: %2; border: 1px solid %4; border-radius: 4px;"
        "  padding: 5px 8px; font-family: monospace; font-size: 12px;"
        "}"
        "QPushButton {"
        "  background-color: %8; color: %2; border: 1px solid %4; border-radius: 4px;"
        "  padding: 5px 12px; font-size: 12px; font-weight: 600;"
        "}"
        "QPushButton:hover:enabled { background-color: %9; }"
        "QPushButton:disabled { color: %10; background-color: %11; }"
        "QPushButton#PrimaryActionBtn {"
        "  background-color: %12; color: %13; border: 1px solid %12;"
        "}"
        "QPushButton#PrimaryActionBtn:hover:enabled { background-color: %26; }"
        "QPushButton#PurchaseProBtn {"
        "  background-color: #16a34a; color: #ffffff; border: 1px solid #15803d;"
        "  font-weight: 700;"
        "}"
        "QPushButton#PurchaseProBtn:hover:enabled { background-color: #15803d; }"
        "QPushButton#SiteLinkBtn {"
        "  background: transparent; border: none; color: %21;"
        "  font-size: 11px; font-weight: 600; padding: 4px 6px;"
        "  text-decoration: underline;"
        "}"
        "QPushButton#SiteLinkBtn:hover { color: %12; background: transparent; }"
        "QLabel#LicenseFeedbackLabel { font-size: 12px; font-weight: 600; }"
        "QLabel#LicenseFeedbackLabel[err=\"true\"] { color: %24; }"
        "QLabel#LicenseFeedbackLabel[err=\"false\"] { color: %17; }"
    ).arg(t.bgWindow,           // 1
          t.textPrimary,        // 2
          t.bgSurface,          // 3
          t.borderDefault,      // 4
          t.textSecondary,      // 5
          t.bgSurfaceRaised,    // 6
          t.bgInput,            // 7
          t.bgButton,           // 8
          t.bgButtonHover,      // 9
          t.textDisabled,       // 10
          t.bgButtonDisabled,   // 11
          t.accent,             // 12
          t.accentText,         // 13
          warn.bg,              // 14
          warn.border,          // 15
          warn.fg,              // 16
          ok.fg,                // 17
          ok.bg,                // 18
          ok.border,            // 19
          info.bg,              // 20
          info.fg,              // 21
          info.border,          // 22
          err.bg,               // 23
          err.fg,               // 24
          err.border,           // 25
          t.accentHover));      // 26
}

void LicenseDialog::syncFromManager()
{
    if (!licenseManager_) {
        return;
    }
    const LicenseStatusInfo info = licenseManager_->statusInfo();
    machineIdEdit_->setText(info.machineIdDisplay);

    QString tone = QStringLiteral("neutral");
    QString badgeText;
    QString titleText;
    QString detailsText;
    bool hasActivePro = false;

    switch (info.status) {
    case LicenseStatusKind::ProSingle:
        tone = QStringLiteral("pro");
        badgeText = i18n::tr("License.Badge.ProSingle");
        titleText = i18n::tr("License.Status.ProSingleTitle");
        detailsText = i18n::tr("License.Status.HolderLine")
                          .arg(info.holderName, info.holderEmail, info.orderId);
        hasActivePro = true;
        break;
    case LicenseStatusKind::ProPortable:
        tone = QStringLiteral("pro");
        badgeText = i18n::tr("License.Badge.ProPortable");
        titleText = i18n::tr("License.Status.ProPortableTitle");
        if (!info.holderDoc.isEmpty()) {
            detailsText = i18n::tr("License.Status.HolderLineWithDoc")
                              .arg(info.holderName, info.holderEmail, info.orderId, info.holderDoc);
        } else {
            detailsText = i18n::tr("License.Status.HolderLine")
                              .arg(info.holderName, info.holderEmail, info.orderId);
        }
        hasActivePro = true;
        break;
    case LicenseStatusKind::Trial:
        tone = QStringLiteral("trial");
        if (info.liveGraceActive) {
            badgeText = i18n::tr("License.Badge.TrialGrace");
            titleText = i18n::tr("License.Status.TrialGraceTitle");
            detailsText = i18n::tr("License.Status.TrialGraceDesc");
        } else {
            badgeText = i18n::tr("License.Badge.TrialDays").arg(info.trialDaysRemaining);
            titleText = i18n::tr("License.Status.TrialTitle").arg(info.trialDaysRemaining);
            detailsText = i18n::tr("License.Status.TrialDesc");
        }
        break;
    case LicenseStatusKind::TrialClockTampered:
        tone = QStringLiteral("err");
        badgeText = i18n::tr("License.Badge.Free");
        titleText = i18n::tr("License.Status.ClockTamperedTitle");
        detailsText = i18n::tr("License.Status.ClockTamperedDesc");
        break;
    case LicenseStatusKind::Free:
    default:
        tone = QStringLiteral("warn");
        badgeText = i18n::tr("License.Badge.Free");
        titleText = i18n::tr("License.Status.FreeTitle");
        detailsText = i18n::tr("License.Status.FreeDesc");
        break;
    }

    statusBadge_->setText(badgeText);
    statusBadge_->setProperty("tone", tone);
    statusBadge_->style()->unpolish(statusBadge_);
    statusBadge_->style()->polish(statusBadge_);

    statusTitle_->setText(titleText);
    statusDetails_->setText(detailsText);
    deactivateBtn_->setVisible(hasActivePro);
    if (purchaseBtn_) {
        purchaseBtn_->setVisible(!hasActivePro);
    }
    if (hasActivePro && hintBanner_) {
        hintBanner_->setVisible(false);
    }
}

void LicenseDialog::setFeedback(const QString &text, bool isError)
{
    if (!feedbackLabel_) {
        return;
    }
    feedbackLabel_->setText(text);
    feedbackLabel_->setProperty("err", isError);
    feedbackLabel_->style()->unpolish(feedbackLabel_);
    feedbackLabel_->style()->polish(feedbackLabel_);
    feedbackLabel_->setVisible(!text.isEmpty());
}

void LicenseDialog::onCopyMachineIdClicked()
{
    if (!machineIdEdit_) {
        return;
    }
    if (QClipboard *cb = QApplication::clipboard()) {
        cb->setText(machineIdEdit_->text());
    }
    const QString orig = i18n::tr("License.CopyMachineId");
    copyMidBtn_->setText(i18n::tr("License.CopiedMachineId"));
    QTimer::singleShot(1600, this, [this, orig]() {
        if (copyMidBtn_) {
            copyMidBtn_->setText(orig);
        }
    });
}

void LicenseDialog::onActivateClicked()
{
    if (!licenseManager_ || !keyEdit_) {
        return;
    }
    const QString rawKey = keyEdit_->toPlainText().trimmed();
    lg::KeyVerifyError err = lg::KeyVerifyError::Ok;
    if (licenseManager_->activateLicenseKey(rawKey, &err)) {
        keyEdit_->clear();
        setFeedback(i18n::tr("License.Msg.ActivatedOk"), false);
        syncFromManager();
        return;
    }

    QString errMsg;
    switch (err) {
    case lg::KeyVerifyError::EmptyKey:
        errMsg = i18n::tr("License.Err.EmptyKey");
        break;
    case lg::KeyVerifyError::InvalidFormat:
        errMsg = i18n::tr("License.Err.InvalidFormat");
        break;
    case lg::KeyVerifyError::InvalidSignature:
        errMsg = i18n::tr("License.Err.InvalidSignature");
        break;
    case lg::KeyVerifyError::MachineMismatch:
        errMsg = i18n::tr("License.Err.MachineMismatch");
        break;
    case lg::KeyVerifyError::Revoked:
        errMsg = i18n::tr("License.Err.Revoked");
        break;
    default:
        errMsg = i18n::tr("License.Err.InvalidPayload");
        break;
    }
    setFeedback(errMsg, true);
}

void LicenseDialog::onDeactivateClicked()
{
    if (!licenseManager_) {
        return;
    }
    const auto ans = QMessageBox::question(
        this,
        i18n::tr("License.RemoveConfirmTitle"),
        i18n::tr("License.RemoveConfirmText"),
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No);
    if (ans != QMessageBox::Yes) {
        return;
    }
    licenseManager_->deactivateLicense();
    setFeedback(i18n::tr("License.Msg.RemovedOk"), false);
    syncFromManager();
}

void LicenseDialog::onPurchaseClicked()
{
    QUrl url(QStringLiteral("https://inputswitcher.app/"));
    QUrlQuery query;
    if (machineIdEdit_) {
        const QString mid = machineIdEdit_->text().trimmed();
        if (!mid.isEmpty()) {
            query.addQueryItem(QStringLiteral("mid"), mid);
        }
    }
    const char *obsLoc = obs_get_locale();
    const QString lang = (obsLoc && QString::fromUtf8(obsLoc).startsWith(QStringLiteral("pt"), Qt::CaseInsensitive))
                             ? QStringLiteral("pt-BR")
                             : QStringLiteral("en-US");
    query.addQueryItem(QStringLiteral("lang"), lang);
    url.setQuery(query);
    url.setFragment(QStringLiteral("pricing"));
    QDesktopServices::openUrl(url);
}

void LicenseDialog::onLicenseStateChanged()
{
    syncFromManager();
}
