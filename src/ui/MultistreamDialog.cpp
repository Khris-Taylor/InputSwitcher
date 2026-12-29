#include "ui/MultistreamDialog.hpp"
#include "core/I18n.hpp"
#include "core/LicenseManager.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ObsEncoderPropsDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs-frontend-api.h>

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <functional>

namespace i18n = obs_inputswitcher::i18n;

namespace {

struct EncoderSettingsFields {
    QComboBox *encoderCombo = nullptr;
    QPushButton *advancedBtn = nullptr;
    QSpinBox *vBitrateSpin = nullptr;
    QSpinBox *keyintSpin = nullptr;
    QComboBox *resCombo = nullptr;
    QComboBox *busCombo = nullptr;
    QComboBox *aBitrateCombo = nullptr;
    QString encoderSettingsJson;
    QString lastEncoderId = QStringLiteral("auto");
    std::vector<QWidget *> rows;

    void refreshAdvancedButton() const
    {
        if (!encoderCombo || !advancedBtn) {
            return;
        }
        const QString id = encoderCombo->currentData().toString();
        const bool isAuto = (id == QLatin1String("auto") || id.isEmpty());
        advancedBtn->setEnabled(!isAuto);
        advancedBtn->setText(!isAuto && !encoderSettingsJson.trimmed().isEmpty()
                                 ? i18n::tr("EncoderProps.AdvancedBtnCustom")
                                 : i18n::tr("EncoderProps.AdvancedBtn"));
        advancedBtn->setToolTip(isAuto
                                    ? i18n::tr("EncoderProps.SelectSpecificEncoderTip")
                                    : i18n::tr("EncoderProps.AdvancedTip"));
    }

    void addToForm(QFormLayout *form, QWidget *parent)
    {
        auto addRow = [&](const QString &labelText, QWidget *field) {
            auto *lbl = new QLabel(labelText, parent);
            form->addRow(lbl, field);
            rows.push_back(lbl);
            rows.push_back(field);
        };

        auto *encRowWidget = new QWidget(parent);
        auto *encRow = new QHBoxLayout(encRowWidget);
        encRow->setContentsMargins(0, 0, 0, 0);
        encRow->setSpacing(6);

        encoderCombo = new QComboBox(encRowWidget);
        encoderCombo->addItem(i18n::tr("Multistream.EncoderAuto"), QStringLiteral("auto"));
        for (const auto &enc : MultistreamManager::availableRtmpVideoEncoders()) {
            encoderCombo->addItem(enc.displayName, enc.id);
        }
        encRow->addWidget(encoderCombo, 1);

        advancedBtn = new QPushButton(i18n::tr("EncoderProps.AdvancedBtn"), encRowWidget);
        advancedBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        advancedBtn->setCursor(Qt::PointingHandCursor);
        encRow->addWidget(advancedBtn);

        addRow(i18n::tr("Multistream.VideoEncoderLabel"), encRowWidget);

        vBitrateSpin = new QSpinBox(parent);
        vBitrateSpin->setRange(500, 50000);
        vBitrateSpin->setSingleStep(500);
        addRow(i18n::tr("Multistream.VideoBitrateLabel"), vBitrateSpin);

        keyintSpin = new QSpinBox(parent);
        keyintSpin->setRange(1, 10);
        addRow(i18n::tr("Multistream.KeyframeLabel"), keyintSpin);

        resCombo = new QComboBox(parent);
        addRow(i18n::tr("Multistream.ResolutionLabel"), resCombo);
        setVerticalPresets(false);

        busCombo = new QComboBox(parent);
        busCombo->addItem(i18n::tr("AudioBus.BusMFull"), 0);
        busCombo->addItem(i18n::tr("AudioBus.BusA"), 1);
        busCombo->addItem(i18n::tr("AudioBus.BusB"), 2);
        busCombo->addItem(i18n::tr("AudioBus.BusC"), 3);
        busCombo->addItem(i18n::tr("AudioBus.BusD"), 4);
        busCombo->addItem(i18n::tr("AudioBus.BusE"), 5);
        addRow(i18n::tr("Multistream.AudioBusLabel"), busCombo);

        aBitrateCombo = new QComboBox(parent);
        for (int br : {96, 128, 160, 192, 256, 320}) {
            aBitrateCombo->addItem(QStringLiteral("%1 kbps").arg(br), br);
        }
        addRow(i18n::tr("Multistream.AudioBitrateLabel"), aBitrateCombo);

        QObject::connect(encoderCombo, &QComboBox::currentIndexChanged, parent, [this](int) {
            const QString id = encoderCombo->currentData().toString();
            if (id != lastEncoderId) {
                encoderSettingsJson.clear();
                lastEncoderId = id;
            }
            refreshAdvancedButton();
        });

        QObject::connect(advancedBtn, &QPushButton::clicked, parent, [this, parent]() {
            const QString id = encoderCombo->currentData().toString();
            if (id.isEmpty() || id == QLatin1String("auto")) {
                return;
            }
            ObsEncoderPropsDialog dlg(
                id,
                encoderCombo->currentText(),
                encoderSettingsJson,
                vBitrateSpin->value(),
                keyintSpin->value(),
                parent);
            if (dlg.exec() == QDialog::Accepted) {
                encoderSettingsJson = dlg.resultJson();
                {
                    QSignalBlocker b1(vBitrateSpin);
                    QSignalBlocker b2(keyintSpin);
                    vBitrateSpin->setValue(dlg.resultBitrateKbps(vBitrateSpin->value()));
                    keyintSpin->setValue(dlg.resultKeyintSec(keyintSpin->value()));
                }
                refreshAdvancedButton();
            }
        });

        auto syncBasicToJson = [this]() {
            if (!encoderSettingsJson.trimmed().isEmpty()) {
                encoderSettingsJson = ObsEncoderPropsDialog::syncBasicFieldsIntoJson(
                    encoderSettingsJson, vBitrateSpin->value(), keyintSpin->value());
            }
        };
        QObject::connect(vBitrateSpin, &QSpinBox::valueChanged, parent, [syncBasicToJson](int) { syncBasicToJson(); });
        QObject::connect(keyintSpin, &QSpinBox::valueChanged, parent, [syncBasicToJson](int) { syncBasicToJson(); });
        refreshAdvancedButton();
    }

    void loadValues(const QString &encId,
                    int vBitrate,
                    int keyintSec,
                    int scaleW,
                    int scaleH,
                    int bus,
                    int aBitrate,
                    const QString &encSettingsJson)
    {
        const QSignalBlocker bEnc(encoderCombo);
        const QSignalBlocker bV(vBitrateSpin);
        const QSignalBlocker bK(keyintSpin);
        const int encIdx = encoderCombo->findData(encId);
        encoderCombo->setCurrentIndex(encIdx >= 0 ? encIdx : 0);
        lastEncoderId = encoderCombo->currentData().toString();
        encoderSettingsJson = (lastEncoderId == QLatin1String("auto")) ? QString() : encSettingsJson.trimmed();

        vBitrateSpin->setValue(std::clamp(vBitrate, 500, 50000));
        keyintSpin->setValue(std::clamp(keyintSec, 1, 10));

        const QSize targetSz = (scaleW > 0 && scaleH > 0) ? QSize(scaleW, scaleH) : QSize(0, 0);
        const int rIdx = resCombo->findData(targetSz);
        resCombo->setCurrentIndex(rIdx >= 0 ? rIdx : 0);

        const int bIdx = busCombo->findData(std::clamp(bus, 0, MultistreamManager::kAudioBusCount - 1));
        busCombo->setCurrentIndex(bIdx >= 0 ? bIdx : 0);

        const int aIdx = aBitrateCombo->findData(aBitrate);
        aBitrateCombo->setCurrentIndex(aIdx >= 0 ? aIdx : 3);
        refreshAdvancedButton();
    }

    void readValues(QString &encId,
                    int &vBitrate,
                    int &keyintSec,
                    int &scaleW,
                    int &scaleH,
                    int &bus,
                    int &aBitrate,
                    QString &encSettingsJson) const
    {
        encId = encoderCombo->currentData().toString();
        vBitrate = vBitrateSpin->value();
        keyintSec = keyintSpin->value();
        const QSize sz = resCombo->currentData().toSize();
        scaleW = sz.width();
        scaleH = sz.height();
        bus = busCombo->currentData().toInt();
        aBitrate = aBitrateCombo->currentData().toInt();
        encSettingsJson = (encId == QLatin1String("auto")) ? QString() : encoderSettingsJson.trimmed();
    }

    void setVerticalPresets(bool vertical)
    {
        if (!resCombo) {
            return;
        }
        const QSize prev = resCombo->currentData().toSize();
        const QSignalBlocker b(resCombo);
        resCombo->clear();
        if (vertical) {
            resCombo->addItem(i18n::tr("Multistream.ResolutionOriginalVertical"), QSize(0, 0));
            resCombo->addItem(QStringLiteral("1080x1920"), QSize(1080, 1920));
            resCombo->addItem(QStringLiteral("720x1280"), QSize(720, 1280));
            resCombo->addItem(QStringLiteral("540x960"), QSize(540, 960));
        } else {
            resCombo->addItem(i18n::tr("Multistream.ResolutionOriginal"), QSize(0, 0));
            resCombo->addItem(QStringLiteral("1920x1080"), QSize(1920, 1080));
            resCombo->addItem(QStringLiteral("1280x720"), QSize(1280, 720));
            resCombo->addItem(QStringLiteral("854x480"), QSize(854, 480));
        }
        const int idx = resCombo->findData(prev);
        resCombo->setCurrentIndex(idx >= 0 ? idx : 0);
    }

    void setVisible(bool visible) const
    {
        for (QWidget *w : rows) {
            if (w) {
                w->setVisible(visible);
            }
        }
    }
};

class SharedPoolConfigDialog final : public QDialog {
public:
    SharedPoolConfigDialog(const MultistreamPoolConfig &initialH,
                           bool poolHActive,
                           const MultistreamPoolConfig &initialV,
                           bool poolVActive,
                           QWidget *parent = nullptr)
        : QDialog(parent),
          cfgH_(initialH),
          cfgV_(initialV)
    {
        setWindowTitle(i18n::tr("Multistream.PoolDialogTitle"));
        ThemeStyle::applyAppIcon(this);
        resize(500, 390);

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        auto *tabs = new QTabWidget(this);

        // Tab 0: Horizontal (16:9)
        auto *tabH = new QWidget(tabs);
        auto *layH = new QVBoxLayout(tabH);
        layH->setSpacing(8);
        if (poolHActive) {
            auto *warnH = new QLabel(i18n::tr("Multistream.PoolActiveWarn"), tabH);
            warnH->setObjectName(QStringLiteral("ErrorLabel"));
            warnH->setWordWrap(true);
            layH->addWidget(warnH);
        }
        auto *formH = new QFormLayout();
        formH->setSpacing(8);
        fieldsH_.addToForm(formH, tabH);
        fieldsH_.setVerticalPresets(false);
        fieldsH_.loadValues(initialH.videoEncoderId,
                            initialH.videoBitrateKbps,
                            initialH.keyintSec,
                            initialH.scaleWidth,
                            initialH.scaleHeight,
                            initialH.audioBus,
                            initialH.audioBitrateKbps,
                            initialH.videoEncoderSettingsJson);
        layH->addLayout(formH);
        layH->addStretch(1);
        tabs->addTab(tabH, i18n::tr("Multistream.PoolTabHorizontal"));

        // Tab 1: Vertical (9:16)
        auto *tabV = new QWidget(tabs);
        auto *layV = new QVBoxLayout(tabV);
        layV->setSpacing(8);
        auto *descV = new QLabel(i18n::tr("Multistream.PoolVerticalDesc"), tabV);
        descV->setObjectName(QStringLiteral("DialogSubtitle"));
        descV->setWordWrap(true);
        layV->addWidget(descV);
        if (poolVActive) {
            auto *warnV = new QLabel(i18n::tr("Multistream.PoolVerticalActiveWarn"), tabV);
            warnV->setObjectName(QStringLiteral("ErrorLabel"));
            warnV->setWordWrap(true);
            layV->addWidget(warnV);
        }
        auto *formV = new QFormLayout();
        formV->setSpacing(8);
        fieldsV_.addToForm(formV, tabV);
        fieldsV_.setVerticalPresets(true);
        fieldsV_.loadValues(initialV.videoEncoderId,
                            initialV.videoBitrateKbps,
                            initialV.keyintSec,
                            initialV.scaleWidth,
                            initialV.scaleHeight,
                            initialV.audioBus,
                            initialV.audioBitrateKbps,
                            initialV.videoEncoderSettingsJson);
        layV->addLayout(formV);
        layV->addStretch(1);
        tabs->addTab(tabV, i18n::tr("Multistream.PoolTabVertical"));

        root->addWidget(tabs, 1);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(btns, &QDialogButtonBox::accepted, this, [this]() {
            fieldsH_.readValues(cfgH_.videoEncoderId,
                                cfgH_.videoBitrateKbps,
                                cfgH_.keyintSec,
                                cfgH_.scaleWidth,
                                cfgH_.scaleHeight,
                                cfgH_.audioBus,
                                cfgH_.audioBitrateKbps,
                                cfgH_.videoEncoderSettingsJson);
            fieldsV_.readValues(cfgV_.videoEncoderId,
                                cfgV_.videoBitrateKbps,
                                cfgV_.keyintSec,
                                cfgV_.scaleWidth,
                                cfgV_.scaleHeight,
                                cfgV_.audioBus,
                                cfgV_.audioBitrateKbps,
                                cfgV_.videoEncoderSettingsJson);
            accept();
        });
        connect(btns, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(btns);

        applyTheme();
        ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    }

    MultistreamPoolConfig resultHorizontalConfig() const { return cfgH_; }
    MultistreamPoolConfig resultVerticalConfig() const { return cfgV_; }

protected:
    void changeEvent(QEvent *event) override
    {
        QDialog::changeEvent(event);
        if (!applyingTheme_ && event &&
            (event->type() == QEvent::PaletteChange ||
             event->type() == QEvent::ApplicationPaletteChange ||
             event->type() == QEvent::StyleChange)) {
            applyTheme();
        }
    }

private:
    void applyTheme()
    {
        if (applyingTheme_) {
            return;
        }
        const ThemeStyle::ScopedGuard guard(applyingTheme_);
        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        QString qss = ThemeStyle::dialogBaseQss(t);
        qss += QStringLiteral("QLabel#ErrorLabel { color: %1; font-size: 11px; }")
                   .arg(t.logDangerColor.name());
        setStyleSheet(qss);
    }

    MultistreamPoolConfig cfgH_;
    MultistreamPoolConfig cfgV_;
    EncoderSettingsFields fieldsH_;
    EncoderSettingsFields fieldsV_;
    bool applyingTheme_ = false;
};

class MultistreamTargetEditorDialog final : public QDialog {
public:
    MultistreamTargetEditorDialog(bool isNew,
                                  const MultistreamTargetConfig &initial,
                                  QWidget *parent = nullptr)
        : QDialog(parent),
          cfg_(initial)
    {
        setWindowTitle(isNew
                           ? i18n::tr("Multistream.EditorTitleAdd")
                           : i18n::trFmt("Multistream.EditorTitleEdit", initial.name));
        ThemeStyle::applyAppIcon(this);
        resize(560, 520);

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        auto *form = new QFormLayout();
        form->setSpacing(8);

        nameEdit_ = new QLineEdit(initial.name, this);
        nameEdit_->setPlaceholderText(i18n::tr("Multistream.NamePlaceholder"));
        form->addRow(i18n::tr("Multistream.NameLabel"), nameEdit_);

        orientationCombo_ = new QComboBox(this);
        orientationCombo_->addItem(i18n::tr("Multistream.OrientHorizontal"),
                                   static_cast<int>(MultistreamVideoOrientation::Horizontal));
        orientationCombo_->addItem(i18n::tr("Multistream.OrientVertical"),
                                   static_cast<int>(MultistreamVideoOrientation::Vertical));
        const int oIdx = orientationCombo_->findData(static_cast<int>(initial.orientation));
        orientationCombo_->setCurrentIndex(oIdx >= 0 ? oIdx : 0);
        form->addRow(i18n::tr("Multistream.OrientationLabel"), orientationCombo_);

        presetCombo_ = new QComboBox(this);
        for (const auto &p : MultistreamManager::availablePresets()) {
            presetCombo_->addItem(p.displayName, p.id);
        }
        const int pIdx = presetCombo_->findData(initial.presetId);
        presetCombo_->setCurrentIndex(pIdx >= 0 ? pIdx : (presetCombo_->count() - 1));
        form->addRow(i18n::tr("Multistream.PresetLabel"), presetCombo_);

        serverEdit_ = new QLineEdit(initial.serverUrl, this);
        serverEdit_->setPlaceholderText(i18n::tr("Multistream.ServerUrlPlaceholder"));
        form->addRow(i18n::tr("Multistream.ServerUrlLabel"), serverEdit_);

        auto *keyRow = new QHBoxLayout();
        keyRow->setSpacing(6);
        keyEdit_ = new QLineEdit(initial.streamKey, this);
        keyEdit_->setEchoMode(QLineEdit::Password);
        keyEdit_->setPlaceholderText(i18n::tr("Multistream.StreamKeyPlaceholder"));
        keyRow->addWidget(keyEdit_, 1);

        auto *showKeyBtn = new QPushButton(QStringLiteral("***"), this);
        showKeyBtn->setCheckable(true);
        showKeyBtn->setFixedWidth(44);
        showKeyBtn->setCursor(Qt::PointingHandCursor);
        connect(showKeyBtn, &QPushButton::toggled, this, [this, showKeyBtn](bool vis) {
            keyEdit_->setEchoMode(vis ? QLineEdit::Normal : QLineEdit::Password);
            showKeyBtn->setText(vis ? QStringLiteral("Abc") : QStringLiteral("***"));
        });
        keyRow->addWidget(showKeyBtn);
        form->addRow(i18n::tr("Multistream.StreamKeyLabel"), keyRow);

        modeCombo_ = new QComboBox(this);
        form->addRow(i18n::tr("Multistream.EncoderModeLabel"), modeCombo_);
        repopulateModeCombo(initial.orientation, initial.encoderMode);

        modeHintLabel_ = new QLabel(this);
        modeHintLabel_->setObjectName(QStringLiteral("ModeHintLabel"));
        modeHintLabel_->setProperty("warn", false);
        modeHintLabel_->setWordWrap(true);
        form->addRow(QString(), modeHintLabel_);

        encFields_.addToForm(form, this);
        encFields_.setVerticalPresets(initial.orientation == MultistreamVideoOrientation::Vertical);
        encFields_.loadValues(initial.videoEncoderId,
                              initial.videoBitrateKbps,
                              initial.keyintSec,
                              initial.scaleWidth,
                              initial.scaleHeight,
                              initial.audioBus,
                              initial.audioBitrateKbps,
                              initial.videoEncoderSettingsJson);

        syncCheck_ = new QCheckBox(i18n::tr("Multistream.SyncWithMainCheck"), this);
        syncCheck_->setChecked(initial.syncWithMainStream);
        syncCheck_->setToolTip(i18n::tr("Multistream.SyncWithMainTip"));
        form->addRow(QString(), syncCheck_);

        auto *reconnRow = new QHBoxLayout();
        reconnRow->setSpacing(8);
        reconnectCheck_ = new QCheckBox(i18n::tr("Multistream.AutoReconnectCheck"), this);
        reconnectCheck_->setChecked(initial.autoReconnect);
        reconnRow->addWidget(reconnectCheck_);
        retrySpin_ = new QSpinBox(this);
        retrySpin_->setRange(2, 60);
        retrySpin_->setValue(std::clamp(initial.retrySec, 2, 60));
        reconnRow->addWidget(new QLabel(i18n::tr("Multistream.RetrySecLabel"), this));
        reconnRow->addWidget(retrySpin_);
        reconnRow->addStretch(1);
        form->addRow(QString(), reconnRow);

        root->addLayout(form);

        auto *secNote = new QLabel(i18n::tr("Multistream.SecurityNote"), this);
        secNote->setObjectName(QStringLiteral("DialogSubtitle"));
        secNote->setWordWrap(true);
        root->addWidget(secNote);

        errorLabel_ = new QLabel(this);
        errorLabel_->setObjectName(QStringLiteral("ErrorLabel"));
        errorLabel_->setWordWrap(true);
        errorLabel_->hide();
        root->addWidget(errorLabel_);

        root->addStretch(1);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(btns, &QDialogButtonBox::accepted, this, &MultistreamTargetEditorDialog::onAccept);
        connect(btns, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(btns);

        connect(presetCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
            const QString id = presetCombo_->currentData().toString();
            for (const auto &p : MultistreamManager::availablePresets()) {
                if (p.id == id) {
                    if (!p.defaultServerUrl.isEmpty()) {
                        serverEdit_->setText(p.defaultServerUrl);
                    }
                    if (nameEdit_->text().trimmed().isEmpty() && id != QLatin1String("custom_rtmp")) {
                        nameEdit_->setText(p.displayName);
                    }
                    break;
                }
            }
        });

        connect(orientationCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
            const auto orient = static_cast<MultistreamVideoOrientation>(orientationCombo_->currentData().toInt());
            const auto prevMode = static_cast<MultistreamEncoderMode>(modeCombo_->currentData().toInt());
            repopulateModeCombo(orient, prevMode);
            encFields_.setVerticalPresets(orient == MultistreamVideoOrientation::Vertical);
            updateModeVisibility();
        });

        connect(modeCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
            updateModeVisibility();
        });
        connect(reconnectCheck_, &QCheckBox::toggled, retrySpin_, &QSpinBox::setEnabled);
        retrySpin_->setEnabled(reconnectCheck_->isChecked());

        if (isNew && serverEdit_->text().trimmed().isEmpty()) {
            const QString initPreset = presetCombo_->currentData().toString();
            for (const auto &p : MultistreamManager::availablePresets()) {
                if (p.id == initPreset && !p.defaultServerUrl.isEmpty()) {
                    serverEdit_->setText(p.defaultServerUrl);
                    break;
                }
            }
        }

        updateModeVisibility();
        applyTheme();
        ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    }

    MultistreamTargetConfig resultConfig() const { return cfg_; }

protected:
    void changeEvent(QEvent *event) override
    {
        QDialog::changeEvent(event);
        if (!applyingTheme_ && event &&
            (event->type() == QEvent::PaletteChange ||
             event->type() == QEvent::ApplicationPaletteChange ||
             event->type() == QEvent::StyleChange)) {
            applyTheme();
        }
    }

private:
    void repopulateModeCombo(MultistreamVideoOrientation orient, MultistreamEncoderMode desired)
    {
        if (!modeCombo_) {
            return;
        }
        const QSignalBlocker b(modeCombo_);
        modeCombo_->clear();
        if (orient == MultistreamVideoOrientation::Vertical) {
            modeCombo_->addItem(i18n::tr("Multistream.ModeSharedPoolVertical"),
                                static_cast<int>(MultistreamEncoderMode::SharedMultistreamPool));
            modeCombo_->addItem(i18n::tr("Multistream.ModeIndependent"),
                                static_cast<int>(MultistreamEncoderMode::Independent));
            if (desired == MultistreamEncoderMode::SharedMainStream) {
                desired = MultistreamEncoderMode::SharedMultistreamPool;
            }
        } else {
            modeCombo_->addItem(i18n::tr("Multistream.ModeSharedPool"),
                                static_cast<int>(MultistreamEncoderMode::SharedMultistreamPool));
            modeCombo_->addItem(i18n::tr("Multistream.ModeSharedMain"),
                                static_cast<int>(MultistreamEncoderMode::SharedMainStream));
            modeCombo_->addItem(i18n::tr("Multistream.ModeIndependent"),
                                static_cast<int>(MultistreamEncoderMode::Independent));
        }
        const int idx = modeCombo_->findData(static_cast<int>(desired));
        modeCombo_->setCurrentIndex(idx >= 0 ? idx : 0);
    }

    void updateModeVisibility()
    {
        const auto orient = orientationCombo_
            ? static_cast<MultistreamVideoOrientation>(orientationCombo_->currentData().toInt())
            : MultistreamVideoOrientation::Horizontal;
        const bool isVertical = (orient == MultistreamVideoOrientation::Vertical);
        const auto mode = static_cast<MultistreamEncoderMode>(modeCombo_->currentData().toInt());
        encFields_.setVisible(mode == MultistreamEncoderMode::Independent);
        if (mode == MultistreamEncoderMode::SharedMainStream && !isVertical) {
            syncCheck_->setChecked(true);
        }
        if (modeHintLabel_) {
            bool warn = false;
            if (mode == MultistreamEncoderMode::SharedMainStream && !isVertical) {
                modeHintLabel_->setText(i18n::tr("Multistream.ModeHintSharedMain"));
                warn = true;
            } else if (mode == MultistreamEncoderMode::Independent) {
                modeHintLabel_->setText(i18n::tr("Multistream.ModeHintIndependent"));
            } else if (isVertical) {
                modeHintLabel_->setText(i18n::tr("Multistream.ModeHintSharedPoolVertical"));
            } else {
                modeHintLabel_->setText(i18n::tr("Multistream.ModeHintSharedPool"));
            }
            if (modeHintLabel_->property("warn").toBool() != warn) {
                modeHintLabel_->setProperty("warn", warn);
                ThemeStyle::repolish(modeHintLabel_);
            }
        }
        errorLabel_->hide();
    }

    void onAccept()
    {
        const QString url = serverEdit_->text().trimmed();
        if (url.isEmpty()) {
            errorLabel_->setText(i18n::tr("Multistream.Err.ServerRequired"));
            errorLabel_->show();
            return;
        }
        if (!MultistreamManager::isValidRtmpUrl(url)) {
            errorLabel_->setText(i18n::tr("Multistream.Err.InvalidRtmpUrl"));
            errorLabel_->show();
            return;
        }

        cfg_.name = nameEdit_->text().trimmed();
        cfg_.orientation = static_cast<MultistreamVideoOrientation>(orientationCombo_->currentData().toInt());
        cfg_.presetId = presetCombo_->currentData().toString();
        cfg_.serverUrl = url;
        cfg_.streamKey = keyEdit_->text().trimmed();
        cfg_.encoderMode = static_cast<MultistreamEncoderMode>(modeCombo_->currentData().toInt());
        encFields_.readValues(cfg_.videoEncoderId,
                              cfg_.videoBitrateKbps,
                              cfg_.keyintSec,
                              cfg_.scaleWidth,
                              cfg_.scaleHeight,
                              cfg_.audioBus,
                              cfg_.audioBitrateKbps,
                              cfg_.videoEncoderSettingsJson);
        cfg_.syncWithMainStream = syncCheck_->isChecked();
        cfg_.autoReconnect = reconnectCheck_->isChecked();
        cfg_.retrySec = retrySpin_->value();
        accept();
    }

    void applyTheme()
    {
        if (applyingTheme_) {
            return;
        }
        const ThemeStyle::ScopedGuard guard(applyingTheme_);
        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
        const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);
        QString qss = ThemeStyle::dialogBaseQss(t);
        qss += QStringLiteral(
            "QLabel#ModeHintLabel {"
            "  color: %1; background-color: %2; border: 1px solid %3;"
            "  border-radius: 5px; padding: 5px 8px; font-size: 11px;"
            "}"
            "QLabel#ModeHintLabel[warn=\"true\"] {"
            "  color: %4; background-color: %5; border-color: %6;"
            "}"
            "QLabel#ErrorLabel { color: %7; font-size: 11px; }"
        ).arg(info.fg, info.bg, info.border, warn.fg, warn.bg, warn.border, t.logDangerColor.name());
        setStyleSheet(qss);
    }

    MultistreamTargetConfig cfg_;
    QLineEdit *nameEdit_ = nullptr;
    QComboBox *orientationCombo_ = nullptr;
    QComboBox *presetCombo_ = nullptr;
    QLineEdit *serverEdit_ = nullptr;
    QLineEdit *keyEdit_ = nullptr;
    QComboBox *modeCombo_ = nullptr;
    QLabel *modeHintLabel_ = nullptr;
    EncoderSettingsFields encFields_;
    QCheckBox *syncCheck_ = nullptr;
    QCheckBox *reconnectCheck_ = nullptr;
    QSpinBox *retrySpin_ = nullptr;
    QLabel *errorLabel_ = nullptr;
    bool applyingTheme_ = false;
};

class MainStreamEditorDialog final : public QDialog {
public:
    MainStreamEditorDialog(const MainStreamInfo &initial,
                           std::function<void()> openObsSettingsCb,
                           QWidget *parent = nullptr)
        : QDialog(parent),
          presetId_(initial.presetId),
          serverUrl_(initial.serverUrl),
          streamKey_(initial.streamKey)
    {
        setWindowTitle(i18n::tr("Multistream.MainEditorTitle"));
        ThemeStyle::applyAppIcon(this);
        resize(520, 360);

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        if (!initial.isCustomRtmp && !initial.serviceName.isEmpty()) {
            auto *notice = new QFrame(this);
            notice->setObjectName(QStringLiteral("InfoBanner"));
            auto *nLay = new QHBoxLayout(notice);
            nLay->setContentsMargins(10, 6, 10, 6);
            auto *nText = new QLabel(i18n::trFmt("Multistream.MainOAuthNotice", initial.serviceName), notice);
            nText->setObjectName(QStringLiteral("InfoBannerText"));
            nText->setWordWrap(true);
            nLay->addWidget(nText, 1);
            root->addWidget(notice);
        }

        auto *form = new QFormLayout();
        form->setSpacing(8);

        presetCombo_ = new QComboBox(this);
        for (const auto &p : MultistreamManager::availablePresets()) {
            presetCombo_->addItem(p.displayName, p.id);
        }
        const int pIdx = presetCombo_->findData(initial.presetId);
        presetCombo_->setCurrentIndex(pIdx >= 0 ? pIdx : (presetCombo_->count() - 1));
        form->addRow(i18n::tr("Multistream.PresetLabel"), presetCombo_);

        serverEdit_ = new QLineEdit(initial.serverUrl, this);
        serverEdit_->setPlaceholderText(i18n::tr("Multistream.ServerUrlPlaceholder"));
        form->addRow(i18n::tr("Multistream.ServerUrlLabel"), serverEdit_);

        auto *keyRow = new QHBoxLayout();
        keyRow->setSpacing(6);
        keyEdit_ = new QLineEdit(initial.streamKey, this);
        keyEdit_->setEchoMode(QLineEdit::Password);
        keyEdit_->setPlaceholderText(i18n::tr("Multistream.StreamKeyPlaceholder"));
        keyRow->addWidget(keyEdit_, 1);

        auto *showKeyBtn = new QPushButton(QStringLiteral("***"), this);
        showKeyBtn->setCheckable(true);
        showKeyBtn->setFixedWidth(44);
        showKeyBtn->setCursor(Qt::PointingHandCursor);
        connect(showKeyBtn, &QPushButton::toggled, this, [this, showKeyBtn](bool vis) {
            keyEdit_->setEchoMode(vis ? QLineEdit::Normal : QLineEdit::Password);
            showKeyBtn->setText(vis ? QStringLiteral("Abc") : QStringLiteral("***"));
        });
        keyRow->addWidget(showKeyBtn);
        form->addRow(i18n::tr("Multistream.StreamKeyLabel"), keyRow);

        root->addLayout(form);

        auto *encRow = new QHBoxLayout();
        encRow->setSpacing(8);
        auto *encNote = new QLabel(i18n::tr("Multistream.MainEncoderNote"), this);
        encNote->setObjectName(QStringLiteral("DialogSubtitle"));
        encNote->setWordWrap(true);
        encRow->addWidget(encNote, 1);

        auto *obsSettingsBtn = new QPushButton(i18n::tr("Multistream.OpenObsSettingsBtn"), this);
        obsSettingsBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        obsSettingsBtn->setCursor(Qt::PointingHandCursor);
        connect(obsSettingsBtn, &QPushButton::clicked, this, [cb = std::move(openObsSettingsCb)]() {
            if (cb) {
                cb();
            }
        });
        encRow->addWidget(obsSettingsBtn);
        root->addLayout(encRow);

        errorLabel_ = new QLabel(this);
        errorLabel_->setObjectName(QStringLiteral("ErrorLabel"));
        errorLabel_->setWordWrap(true);
        errorLabel_->hide();
        root->addWidget(errorLabel_);

        root->addStretch(1);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(btns, &QDialogButtonBox::accepted, this, &MainStreamEditorDialog::onAccept);
        connect(btns, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(btns);

        connect(presetCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
            const QString id = presetCombo_->currentData().toString();
            for (const auto &p : MultistreamManager::availablePresets()) {
                if (p.id == id && !p.defaultServerUrl.isEmpty()) {
                    serverEdit_->setText(p.defaultServerUrl);
                    break;
                }
            }
        });

        applyTheme();
        ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    }

    QString presetId() const { return presetId_; }
    QString serverUrl() const { return serverUrl_; }
    QString streamKey() const { return streamKey_; }

protected:
    void changeEvent(QEvent *event) override
    {
        QDialog::changeEvent(event);
        if (!applyingTheme_ && event &&
            (event->type() == QEvent::PaletteChange ||
             event->type() == QEvent::ApplicationPaletteChange ||
             event->type() == QEvent::StyleChange)) {
            applyTheme();
        }
    }

private:
    void onAccept()
    {
        const QString url = serverEdit_->text().trimmed();
        if (url.isEmpty()) {
            errorLabel_->setText(i18n::tr("Multistream.Err.ServerRequired"));
            errorLabel_->show();
            return;
        }
        if (!MultistreamManager::isValidRtmpUrl(url)) {
            errorLabel_->setText(i18n::tr("Multistream.Err.InvalidRtmpUrl"));
            errorLabel_->show();
            return;
        }
        presetId_ = presetCombo_->currentData().toString();
        serverUrl_ = url;
        streamKey_ = keyEdit_->text().trimmed();
        accept();
    }

    void applyTheme()
    {
        if (applyingTheme_) {
            return;
        }
        const ThemeStyle::ScopedGuard guard(applyingTheme_);
        const ThemeStyle::Tokens t = ThemeStyle::tokens();
        const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
        QString qss = ThemeStyle::dialogBaseQss(t);
        qss += QStringLiteral(
            "QFrame#InfoBanner { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
            "QLabel#InfoBannerText { color: %3; font-size: 11px; }"
            "QLabel#ErrorLabel { color: %4; font-size: 11px; }"
        ).arg(info.bg, info.border, t.textPrimary, t.logDangerColor.name());
        setStyleSheet(qss);
    }

    QString presetId_;
    QString serverUrl_;
    QString streamKey_;
    QComboBox *presetCombo_ = nullptr;
    QLineEdit *serverEdit_ = nullptr;
    QLineEdit *keyEdit_ = nullptr;
    QLabel *errorLabel_ = nullptr;
    bool applyingTheme_ = false;
};

} // namespace

MultistreamDialog::MultistreamDialog(MultistreamManager *manager, QWidget *parent)
    : QDialog(parent),
      manager_(manager)
{
    setWindowTitle(i18n::tr("Multistream.WindowTitle"));
    ThemeStyle::applyAppIcon(this);
    resize(840, 650);
    setMinimumSize(680, 500);

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    if (manager_) {
        connect(manager_, &MultistreamManager::targetsChanged, this, &MultistreamDialog::syncUiFromManager);
        connect(manager_, &MultistreamManager::mainStreamChanged, this, &MultistreamDialog::syncUiFromManager);
        connect(manager_, &MultistreamManager::statsUpdated, this, &MultistreamDialog::updateLiveStats);
    }

    syncUiFromManager();
}

void MultistreamDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void MultistreamDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                             ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    root->setSpacing(10);

    auto *headerRow = new QHBoxLayout();
    headerRow->setSpacing(8);

    auto *titleBox = new QVBoxLayout();
    titleBox->setSpacing(2);
    auto *titleLbl = new QLabel(i18n::tr("Multistream.Title"), this);
    titleLbl->setObjectName(QStringLiteral("DialogTitle"));
    summaryLabel_ = new QLabel(i18n::tr("Multistream.Subtitle"), this);
    summaryLabel_->setObjectName(QStringLiteral("DialogSubtitle"));
    summaryLabel_->setWordWrap(true);
    titleBox->addWidget(titleLbl);
    titleBox->addWidget(summaryLabel_);
    headerRow->addLayout(titleBox, 1);

    poolConfigBtn_ = new QPushButton(i18n::tr("Multistream.PoolConfigBtn"), this);
    poolConfigBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    poolConfigBtn_->setCursor(Qt::PointingHandCursor);
    poolConfigBtn_->setToolTip(i18n::tr("Multistream.PoolConfigTip"));
    connect(poolConfigBtn_, &QPushButton::clicked, this, &MultistreamDialog::openPoolDialog);
    headerRow->addWidget(poolConfigBtn_);

    addTargetBtn_ = new QPushButton(i18n::tr("Multistream.AddTargetBtn"), this);
    addTargetBtn_->setObjectName(QStringLiteral("PrimaryButton"));
    addTargetBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    addTargetBtn_->setCursor(Qt::PointingHandCursor);
    addTargetBtn_->setToolTip(i18n::tr("Multistream.AddTargetTip"));
    connect(addTargetBtn_, &QPushButton::clicked, this, &MultistreamDialog::openAddDialog);
    headerRow->addWidget(addTargetBtn_);

    startAllBtn_ = new QPushButton(i18n::tr("Multistream.StartAll"), this);
    startAllBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    startAllBtn_->setCursor(Qt::PointingHandCursor);
    connect(startAllBtn_, &QPushButton::clicked, this, [this]() {
        if (manager_) {
            manager_->startAllIncludingMain();
        }
    });
    headerRow->addWidget(startAllBtn_);

    stopAllBtn_ = new QPushButton(i18n::tr("Multistream.StopAll"), this);
    stopAllBtn_->setObjectName(QStringLiteral("DangerButton"));
    stopAllBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    stopAllBtn_->setCursor(Qt::PointingHandCursor);
    connect(stopAllBtn_, &QPushButton::clicked, this, [this]() {
        if (manager_) {
            manager_->stopAllIncludingMain();
        }
    });
    headerRow->addWidget(stopAllBtn_);

    root->addLayout(headerRow);

    auto *noticeBanner = new QFrame(this);
    noticeBanner->setObjectName(QStringLiteral("InfoBanner"));
    auto *noticeLay = new QHBoxLayout(noticeBanner);
    noticeLay->setContentsMargins(10, 6, 10, 6);
    auto *noticeText = new QLabel(i18n::tr("Multistream.CapacityNotice"), noticeBanner);
    noticeText->setObjectName(QStringLiteral("InfoBannerText"));
    noticeText->setWordWrap(true);
    noticeLay->addWidget(noticeText, 1);
    root->addWidget(noticeBanner);

    // Fixed Main Stream (OBS) card at the top
    mainCard_ = new QFrame(this);
    mainCard_->setObjectName(QStringLiteral("MainStreamCard"));
    auto *mainLay = new QVBoxLayout(mainCard_);
    mainLay->setContentsMargins(12, 10, 12, 10);
    mainLay->setSpacing(6);

    auto *mainTop = new QHBoxLayout();
    mainTop->setSpacing(8);
    auto *mainTitle = new QLabel(i18n::tr("Multistream.MainCardTitle"), mainCard_);
    mainTitle->setObjectName(QStringLiteral("TargetNameLabel"));
    mainTop->addWidget(mainTitle);

    mainStatusPill_ = new QLabel(i18n::tr("Multistream.StatusIdle"), mainCard_);
    mainStatusPill_->setObjectName(QStringLiteral("StatusIdle"));
    mainTop->addWidget(mainStatusPill_);

    mainLiveStatsLabel_ = new QLabel(mainCard_);
    mainLiveStatsLabel_->setObjectName(QStringLiteral("LiveStatsLabel"));
    mainLiveStatsLabel_->hide();
    mainTop->addWidget(mainLiveStatsLabel_);

    mainTop->addStretch(1);

    mainToggleBtn_ = new QPushButton(i18n::tr("Common.Start"), mainCard_);
    mainToggleBtn_->setObjectName(QStringLiteral("StartButton"));
    mainToggleBtn_->setCheckable(true);
    mainToggleBtn_->setFixedSize(92, ThemeStyle::kBtnHeightDefault);
    mainToggleBtn_->setCursor(Qt::PointingHandCursor);
    connect(mainToggleBtn_, &QPushButton::clicked, this, [this](bool checked) {
        if (!syncingUi_ && manager_) {
            manager_->setMainStreamActive(checked);
        }
    });
    mainTop->addWidget(mainToggleBtn_);

    mainEditBtn_ = new QPushButton(i18n::tr("Multistream.EditBtn"), mainCard_);
    mainEditBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    mainEditBtn_->setCursor(Qt::PointingHandCursor);
    connect(mainEditBtn_, &QPushButton::clicked, this, &MultistreamDialog::openMainEditDialog);
    mainTop->addWidget(mainEditBtn_);
    mainLay->addLayout(mainTop);

    mainSummaryLabel_ = new QLabel(mainCard_);
    mainSummaryLabel_->setObjectName(QStringLiteral("DialogSubtitle"));
    mainSummaryLabel_->setWordWrap(true);
    mainLay->addWidget(mainSummaryLabel_);
    root->addWidget(mainCard_);

    additionalSectionLabel_ = new QLabel(this);
    additionalSectionLabel_->setObjectName(QStringLiteral("DialogSubtitle"));
    root->addWidget(additionalSectionLabel_);

    scrollArea_ = new QScrollArea(this);
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setFrameShape(QFrame::NoFrame);

    cardsHost_ = new QWidget(scrollArea_);
    cardsLayout_ = new QVBoxLayout(cardsHost_);
    cardsLayout_->setContentsMargins(0, 0, 4, 0);
    cardsLayout_->setSpacing(8);

    emptyHintLabel_ = new QLabel(i18n::tr("Multistream.EmptyStateHint"), cardsHost_);
    emptyHintLabel_->setObjectName(QStringLiteral("DialogSubtitle"));
    emptyHintLabel_->setAlignment(Qt::AlignCenter);
    emptyHintLabel_->setWordWrap(true);
    emptyHintLabel_->setContentsMargins(16, 36, 16, 36);
    cardsLayout_->addWidget(emptyHintLabel_);

    scrollArea_->setWidget(cardsHost_);
    root->addWidget(scrollArea_, 1);

    auto *closeRow = new QHBoxLayout();
    auto *secLbl = new QLabel(i18n::tr("Multistream.SecurityNote"), this);
    secLbl->setObjectName(QStringLiteral("DialogSubtitle"));
    closeRow->addWidget(secLbl, 1);

    auto *closeBtn = new QPushButton(i18n::tr("Common.Close"), this);
    closeBtn->setFixedSize(96, ThemeStyle::kBtnHeightDefault);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    closeRow->addWidget(closeBtn);
    root->addLayout(closeRow);
}

void MultistreamDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    const ThemeStyle::BadgeColors idle = ThemeStyle::badge(t, ThemeStyle::Tone::Neutral);
    const ThemeStyle::BadgeColors info = ThemeStyle::badge(t, ThemeStyle::Tone::Info);
    const ThemeStyle::BadgeColors warn = ThemeStyle::badge(t, ThemeStyle::Tone::Warning);

    QString qss = ThemeStyle::dialogBaseQss(t);
    qss += QStringLiteral(
        "QFrame#InfoBanner { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
        "QLabel#InfoBannerText { color: %3; font-size: 11px; }"
        "QFrame#MainStreamCard { background-color: %4; border: 1px solid %15; border-radius: 6px; }"
        "QFrame#TargetCard { background-color: %4; border: 1px solid %5; border-radius: 6px; }"
        "QLabel#TargetNameLabel { color: %3; font-size: 13px; font-weight: 700; }"
        "QLabel#StatusIdle {"
        "  color: %6; background-color: %7; border: 1px solid %8;"
        "  border-radius: 10px; padding: 2px 8px; font-size: 11px; font-weight: 600;"
        "}"
        "QLabel#StatusLive {"
        "  color: %9; background-color: %10; border: 1px solid %11;"
        "  border-radius: 10px; padding: 2px 8px; font-size: 11px; font-weight: 700;"
        "}"
        "QLabel#StatusReconn {"
        "  color: %12; background-color: %13; border: 1px solid %14;"
        "  border-radius: 10px; padding: 2px 8px; font-size: 11px; font-weight: 700;"
        "}"
    ).arg(info.bg, info.border, t.textPrimary, t.bgSurface, t.borderSubtle,
          idle.fg, idle.bg, idle.border, t.onAirFg)
     .arg(t.liveBg, t.liveBorder, warn.fg, warn.bg, warn.border, t.accentBorder);

    qss += QStringLiteral(
        "QLabel#LiveStatsLabel { color: %1; font-family: monospace; font-size: 11px; }"
        "QLabel#ErrorLabel { color: %2; font-size: 11px; padding-top: 2px; }"
        "QPushButton#StartButton:checked { background-color: %3; border-color: %4; color: %5; }"
        "QPushButton#RemoveBtn { font-weight: 700; font-size: 14px; padding: 0px; }"
        "QLabel#OrientBadgeH {"
        "  color: %6; background-color: %7; border: 1px solid %8;"
        "  border-radius: 4px; padding: 1px 6px; font-size: 10px; font-weight: 700;"
        "}"
        "QLabel#OrientBadgeV {"
        "  color: %9; background-color: %10; border: 1px solid %11;"
        "  border-radius: 4px; padding: 1px 6px; font-size: 10px; font-weight: 700;"
        "}"
    ).arg(t.textSecondary, t.logDangerColor.name(), t.recBg, t.recBorder, t.onAirFg,
          idle.fg, idle.bg, idle.border, info.fg, info.bg, info.border);

    setStyleSheet(qss);
}

void MultistreamDialog::rebuildCards()
{
    cards_.clear();
    while (QLayoutItem *item = cardsLayout_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            if (w == emptyHintLabel_) {
                w->hide();
            } else {
                w->hide();
                w->deleteLater();
            }
        }
        delete item;
    }

    const int count = manager_ ? manager_->targetCount() : 0;
    if (count == 0) {
        cardsLayout_->addWidget(emptyHintLabel_);
        emptyHintLabel_->show();
        cardsLayout_->addStretch(1);
        return;
    }

    emptyHintLabel_->hide();
    cards_.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        TargetCardWidgets cw = createTargetCard(i, cardsHost_);
        cardsLayout_->addWidget(cw.card);
        cards_.push_back(std::move(cw));
    }
    cardsLayout_->addStretch(1);
}

MultistreamDialog::TargetCardWidgets MultistreamDialog::createTargetCard(int index, QWidget *parent)
{
    TargetCardWidgets w;
    w.card = new QFrame(parent);
    w.card->setObjectName(QStringLiteral("TargetCard"));
    auto *lay = new QVBoxLayout(w.card);
    lay->setContentsMargins(12, 10, 12, 10);
    lay->setSpacing(6);

    auto *topRow = new QHBoxLayout();
    topRow->setSpacing(8);

    w.nameLabel = new QLabel(w.card);
    w.nameLabel->setObjectName(QStringLiteral("TargetNameLabel"));
    topRow->addWidget(w.nameLabel);

    w.orientationBadge = new QLabel(QStringLiteral("16:9"), w.card);
    w.orientationBadge->setObjectName(QStringLiteral("OrientBadgeH"));
    topRow->addWidget(w.orientationBadge);

    w.statusPill = new QLabel(i18n::tr("Multistream.StatusIdle"), w.card);
    w.statusPill->setObjectName(QStringLiteral("StatusIdle"));
    topRow->addWidget(w.statusPill);

    w.liveStatsLabel = new QLabel(w.card);
    w.liveStatsLabel->setObjectName(QStringLiteral("LiveStatsLabel"));
    w.liveStatsLabel->hide();
    topRow->addWidget(w.liveStatsLabel);

    topRow->addStretch(1);

    w.toggleBtn = new QPushButton(i18n::tr("Common.Start"), w.card);
    w.toggleBtn->setObjectName(QStringLiteral("StartButton"));
    w.toggleBtn->setCheckable(true);
    w.toggleBtn->setFixedSize(92, ThemeStyle::kBtnHeightDefault);
    w.toggleBtn->setCursor(Qt::PointingHandCursor);
    connect(w.toggleBtn, &QPushButton::clicked, this, [this, index](bool checked) {
        if (syncingUi_ || !manager_) {
            return;
        }
        if (checked && !manager_->isTargetAllowedByLicense(index)) {
            LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Multistream"));
            syncUiFromManager();
            return;
        }
        manager_->setTargetActive(index, checked);
    });
    topRow->addWidget(w.toggleBtn);

    w.editBtn = new QPushButton(i18n::tr("Multistream.EditBtn"), w.card);
    w.editBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    w.editBtn->setCursor(Qt::PointingHandCursor);
    connect(w.editBtn, &QPushButton::clicked, this, [this, index]() {
        openEditDialog(index);
    });
    topRow->addWidget(w.editBtn);

    w.duplicateBtn = new QPushButton(i18n::tr("Multistream.DuplicateBtn"), w.card);
    w.duplicateBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    w.duplicateBtn->setCursor(Qt::PointingHandCursor);
    w.duplicateBtn->setToolTip(i18n::tr("Multistream.DuplicateBtnTip"));
    connect(w.duplicateBtn, &QPushButton::clicked, this, [this, index]() {
        openDuplicateDialog(index);
    });
    topRow->addWidget(w.duplicateBtn);

    w.removeBtn = new QPushButton(QStringLiteral("×"), w.card);
    w.removeBtn->setObjectName(QStringLiteral("RemoveBtn"));
    w.removeBtn->setFixedSize(28, ThemeStyle::kBtnHeightDefault);
    w.removeBtn->setCursor(Qt::PointingHandCursor);
    w.removeBtn->setToolTip(i18n::tr("Multistream.RemoveBtn"));
    connect(w.removeBtn, &QPushButton::clicked, this, [this, index]() {
        if (!manager_) {
            return;
        }
        if (manager_->isTargetActive(index)) {
            const auto ans = QMessageBox::question(
                this,
                i18n::tr("Multistream.RemoveConfirmTitle"),
                i18n::trFmt("Multistream.RemoveActiveConfirm", manager_->targetDisplayLabel(index)),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            if (ans != QMessageBox::Yes) {
                return;
            }
        }
        manager_->removeTarget(index);
    });
    topRow->addWidget(w.removeBtn);
    lay->addLayout(topRow);

    auto *midRow = new QHBoxLayout();
    midRow->setSpacing(10);
    w.configSummaryLabel = new QLabel(w.card);
    w.configSummaryLabel->setObjectName(QStringLiteral("DialogSubtitle"));
    midRow->addWidget(w.configSummaryLabel, 1);

    w.syncCheck = new QCheckBox(i18n::tr("Multistream.SyncWithMainCheck"), w.card);
    w.syncCheck->setToolTip(i18n::tr("Multistream.SyncWithMainTip"));
    connect(w.syncCheck, &QCheckBox::toggled, this, [this, index](bool checked) {
        if (syncingUi_ || !manager_) {
            return;
        }
        MultistreamTargetConfig cfg = manager_->targetConfig(index);
        cfg.syncWithMainStream = checked;
        manager_->updateTarget(index, cfg);
    });
    midRow->addWidget(w.syncCheck);
    lay->addLayout(midRow);

    w.errorLabel = new QLabel(w.card);
    w.errorLabel->setObjectName(QStringLiteral("ErrorLabel"));
    w.errorLabel->setWordWrap(true);
    w.errorLabel->hide();
    lay->addWidget(w.errorLabel);

    return w;
}

void MultistreamDialog::syncUiFromManager()
{
    if (!manager_) {
        return;
    }

    syncingUi_ = true;

    const int count = manager_->targetCount();
    if (static_cast<int>(cards_.size()) != count) {
        rebuildCards();
    }

    if (addTargetBtn_) {
        const bool canAdd = manager_->canAddTarget();
        const bool atHardCap = manager_->targetCount() >= MultistreamManager::kMaxTargets;
        addTargetBtn_->setEnabled(!atHardCap);
        addTargetBtn_->setText((!canAdd && !atHardCap)
                                   ? QStringLiteral("%1 ★").arg(i18n::tr("Multistream.AddTargetBtn"))
                                   : i18n::tr("Multistream.AddTargetBtn"));
        addTargetBtn_->setToolTip((!canAdd && !atHardCap)
                                      ? i18n::tr("License.ProLock.Multistream")
                                      : i18n::tr("Multistream.AddTargetTip"));
    }
    if (additionalSectionLabel_) {
        additionalSectionLabel_->setText(
            i18n::trFmt("Multistream.AdditionalSectionFmt", count, manager_->maxAllowedTargets()));
    }

    for (int i = 0; i < count; ++i) {
        const MultistreamTargetConfig cfg = manager_->targetConfig(i);
        const bool allowed = manager_->isTargetAllowedByLicense(i);
        TargetCardWidgets &w = cards_[static_cast<size_t>(i)];
        w.nameLabel->setText(allowed ? cfg.name : QStringLiteral("%1 [PRO]").arg(cfg.name));
        if (w.orientationBadge) {
            const bool isV = (cfg.orientation == MultistreamVideoOrientation::Vertical);
            w.orientationBadge->setText(isV ? QStringLiteral("9:16") : QStringLiteral("16:9"));
            const QString nextObj = isV ? QStringLiteral("OrientBadgeV") : QStringLiteral("OrientBadgeH");
            if (w.orientationBadge->objectName() != nextObj) {
                w.orientationBadge->setObjectName(nextObj);
                ThemeStyle::repolish(w.orientationBadge);
            }
        }
        w.configSummaryLabel->setText(manager_->targetConfigSummary(i));
        if (w.duplicateBtn) {
            w.duplicateBtn->setEnabled(manager_->targetCount() < MultistreamManager::kMaxTargets);
        }
        {
            QSignalBlocker b(w.syncCheck);
            w.syncCheck->setChecked(cfg.syncWithMainStream);
        }
    }

    syncingUi_ = false;
    updateMainStreamCard();
    updateLiveStats();
}

void MultistreamDialog::updateMainStreamCard()
{
    if (!manager_ || !mainCard_) {
        return;
    }

    const MainStreamInfo mainInfo = manager_->mainStreamInfo();
    const int extraCount = manager_->targetCount();
    const int extraActive = manager_->activeTargetCount();
    const int totalActive = (mainInfo.active ? 1 : 0) + extraActive;
    const int totalConfigured = (mainInfo.configured ? 1 : 0) + extraCount;

    if (summaryLabel_) {
        if (totalActive > 0) {
            const int totalKbps = manager_->totalLiveBitrateKbps();
            const QString uploadStr = (totalKbps >= 1000)
                ? QStringLiteral("%1 Mbps").arg(QString::number(totalKbps / 1000.0, 'f', 2))
                : QStringLiteral("%1 kbps").arg(totalKbps);
            summaryLabel_->setText(
                i18n::trFmt("Multistream.SummaryUnifiedLive", totalActive, totalConfigured, uploadStr));
        } else {
            summaryLabel_->setText(i18n::trFmt("Multistream.SummaryUnified", totalActive, totalConfigured));
        }
    }
    if (startAllBtn_) {
        startAllBtn_->setEnabled((!mainInfo.active && mainInfo.configured) || (extraActive < extraCount));
    }
    if (stopAllBtn_) {
        stopAllBtn_->setEnabled(totalActive > 0);
    }

    if (mainToggleBtn_) {
        QSignalBlocker b(mainToggleBtn_);
        mainToggleBtn_->setChecked(mainInfo.active);
        mainToggleBtn_->setText(mainInfo.active ? i18n::tr("Common.Stop") : i18n::tr("Common.Start"));
        mainToggleBtn_->setEnabled(mainInfo.active || mainInfo.configured);
    }

    if (mainEditBtn_) {
        mainEditBtn_->setEnabled(!mainInfo.active);
        mainEditBtn_->setToolTip(mainInfo.active ? i18n::tr("Multistream.MainEditDisabledWhileLive") : QString());
    }

    if (mainStatusPill_ && mainLiveStatsLabel_) {
        if (!mainInfo.active) {
            mainStatusPill_->setObjectName(QStringLiteral("StatusIdle"));
            mainStatusPill_->setText(i18n::tr("Multistream.StatusIdle"));
            mainLiveStatsLabel_->hide();
        } else if (mainInfo.reconnecting) {
            mainStatusPill_->setObjectName(QStringLiteral("StatusReconn"));
            mainStatusPill_->setText(i18n::tr("Multistream.StatusReconnecting"));
            mainLiveStatsLabel_->setText(i18n::trFmt(
                "Multistream.StatsLiveFmt",
                formatElapsed(mainInfo.elapsedSec),
                mainInfo.bitrateKbps,
                QString::number(mainInfo.dropPercent, 'f', 1)));
            mainLiveStatsLabel_->show();
        } else {
            mainStatusPill_->setObjectName(QStringLiteral("StatusLive"));
            mainStatusPill_->setText(i18n::tr("Multistream.StatusLive"));
            mainLiveStatsLabel_->setText(i18n::trFmt(
                "Multistream.StatsLiveFmt",
                formatElapsed(mainInfo.elapsedSec),
                mainInfo.bitrateKbps,
                QString::number(mainInfo.dropPercent, 'f', 1)));
            mainLiveStatsLabel_->show();
        }
        ThemeStyle::repolish(mainStatusPill_);
    }

    if (mainSummaryLabel_) {
        if (!mainInfo.configured) {
            mainSummaryLabel_->setText(i18n::tr("Multistream.MainUnconfigured"));
        } else if (!mainInfo.isCustomRtmp) {
            const QString svcTitle = !mainInfo.serviceName.isEmpty()
                ? mainInfo.serviceName
                : mainInfo.serviceType;
            const QString keyPart = !mainInfo.streamKey.isEmpty()
                ? i18n::tr("Multistream.MainKeyConfigured")
                : i18n::tr("Multistream.MainKeyMissing");
            mainSummaryLabel_->setText(i18n::trFmt("Multistream.MainObsServiceFmt", svcTitle, keyPart));
        } else {
            QString presetTitle = i18n::tr("Multistream.PresetCustomRtmp");
            for (const auto &p : MultistreamManager::availablePresets()) {
                if (p.id == mainInfo.presetId) {
                    presetTitle = p.displayName;
                    break;
                }
            }
            const QString keyPart = !mainInfo.streamKey.isEmpty()
                ? i18n::tr("Multistream.MainKeyConfigured")
                : i18n::tr("Multistream.MainKeyMissing");
            mainSummaryLabel_->setText(
                QStringLiteral("%1 • %2 • %3").arg(presetTitle, mainInfo.serverUrl, keyPart));
        }
    }
}

void MultistreamDialog::updateLiveStats()
{
    if (!manager_) {
        return;
    }

    updateMainStreamCard();
    const int count = manager_->targetCount();

    for (int i = 0; i < count && i < static_cast<int>(cards_.size()); ++i) {
        const MultistreamTargetStats st = manager_->targetStats(i);
        const bool allowed = manager_->isTargetAllowedByLicense(i);
        TargetCardWidgets &w = cards_[static_cast<size_t>(i)];

        {
            QSignalBlocker b(w.toggleBtn);
            w.toggleBtn->setChecked(st.active);
            w.toggleBtn->setText(st.active ? i18n::tr("Common.Stop")
                                           : (allowed ? i18n::tr("Common.Start") : QStringLiteral("PRO")));
        }

        if (!st.active) {
            w.statusPill->setObjectName(QStringLiteral("StatusIdle"));
            w.statusPill->setText(i18n::tr("Multistream.StatusIdle"));
            w.liveStatsLabel->hide();
        } else if (st.reconnecting) {
            w.statusPill->setObjectName(QStringLiteral("StatusReconn"));
            w.statusPill->setText(i18n::tr("Multistream.StatusReconnecting"));
            w.liveStatsLabel->setText(i18n::trFmt(
                "Multistream.StatsLiveFmt",
                formatElapsed(st.elapsedSec),
                st.bitrateKbps,
                QString::number(st.dropPercent, 'f', 1)));
            w.liveStatsLabel->show();
        } else {
            w.statusPill->setObjectName(QStringLiteral("StatusLive"));
            w.statusPill->setText(i18n::tr("Multistream.StatusLive"));
            w.liveStatsLabel->setText(i18n::trFmt(
                "Multistream.StatsLiveFmt",
                formatElapsed(st.elapsedSec),
                st.bitrateKbps,
                QString::number(st.dropPercent, 'f', 1)));
            w.liveStatsLabel->show();
        }
        ThemeStyle::repolish(w.statusPill);

        if (!st.lastError.trimmed().isEmpty()) {
            w.errorLabel->setText(st.lastError);
            w.errorLabel->show();
        } else {
            w.errorLabel->hide();
        }
    }
}

void MultistreamDialog::openAddDialog()
{
    if (!manager_) {
        return;
    }
    if (!manager_->canAddTarget()) {
        if (manager_->targetCount() < MultistreamManager::kMaxTargets) {
            LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Multistream"));
            syncUiFromManager();
        }
        return;
    }
    MultistreamTargetConfig def;
    def.presetId = QStringLiteral("youtube");
    MultistreamTargetEditorDialog dlg(true, def, this);
    if (dlg.exec() == QDialog::Accepted) {
        manager_->addTarget(dlg.resultConfig());
    }
}

void MultistreamDialog::openEditDialog(int index)
{
    if (!manager_ || !manager_->isValidTargetIndex(index)) {
        return;
    }
    const MultistreamTargetConfig cur = manager_->targetConfig(index);
    MultistreamTargetEditorDialog dlg(false, cur, this);
    if (dlg.exec() == QDialog::Accepted) {
        manager_->updateTarget(index, dlg.resultConfig());
    }
}

void MultistreamDialog::openDuplicateDialog(int index)
{
    if (!manager_ || !manager_->isValidTargetIndex(index)) {
        return;
    }
    if (!manager_->canAddTarget()) {
        if (manager_->targetCount() < MultistreamManager::kMaxTargets) {
            LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.Multistream"));
            syncUiFromManager();
        }
        return;
    }
    MultistreamTargetConfig copy = manager_->targetConfig(index);
    copy.id.clear();
    copy.streamKey.clear();
    copy.name = i18n::trFmt("Multistream.CopyNameFmt", copy.name);

    MultistreamTargetEditorDialog dlg(true, copy, this);
    if (dlg.exec() == QDialog::Accepted) {
        manager_->addTarget(dlg.resultConfig());
    }
}

void MultistreamDialog::openMainEditDialog()
{
    if (!manager_) {
        return;
    }
    const MainStreamInfo cur = manager_->mainStreamInfo();
    if (cur.active) {
        QMessageBox::information(
            this,
            i18n::tr("Multistream.WindowTitle"),
            i18n::tr("Multistream.Err.MainActiveEditBlocked"));
        return;
    }
    MainStreamEditorDialog dlg(cur, [this]() { openObsSettings(); }, this);
    if (dlg.exec() == QDialog::Accepted) {
        QString err;
        if (!manager_->updateMainStreamConfig(dlg.presetId(), dlg.serverUrl(), dlg.streamKey(), &err) &&
            !err.isEmpty()) {
            QMessageBox::warning(this, i18n::tr("Multistream.WindowTitle"), err);
        }
    }
}

void MultistreamDialog::openObsSettings()
{
    auto *mw = static_cast<QMainWindow *>(obs_frontend_get_main_window());
    if (!mw) {
        return;
    }
    if (auto *settingsAction = mw->findChild<QAction *>(QStringLiteral("action_Settings"))) {
        settingsAction->trigger();
        return;
    }
    if (auto *settingsActionAlt = mw->findChild<QAction *>(QStringLiteral("actionSettings"))) {
        settingsActionAlt->trigger();
        return;
    }
    if (auto *settingsBtn = mw->findChild<QPushButton *>(QStringLiteral("settingsButton"))) {
        settingsBtn->click();
    }
}

void MultistreamDialog::openPoolDialog()
{
    if (!manager_) {
        return;
    }
    SharedPoolConfigDialog dlg(manager_->poolConfig(),
                               manager_->isPoolActive(),
                               manager_->verticalPoolConfig(),
                               manager_->isVerticalPoolActive(),
                               this);
    if (dlg.exec() == QDialog::Accepted) {
        manager_->setPoolConfig(dlg.resultHorizontalConfig());
        manager_->setVerticalPoolConfig(dlg.resultVerticalConfig());
    }
}

QString MultistreamDialog::formatElapsed(qint64 seconds)
{
    const qint64 s = std::max<qint64>(0, seconds);
    const qint64 h = s / 3600;
    const qint64 m = (s % 3600) / 60;
    const qint64 rem = s % 60;
    return QStringLiteral("%1:%2:%3")
        .arg(h, 2, 10, QLatin1Char('0'))
        .arg(m, 2, 10, QLatin1Char('0'))
        .arg(rem, 2, 10, QLatin1Char('0'));
}
