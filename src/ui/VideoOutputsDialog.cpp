#include "ui/VideoOutputsDialog.hpp"
#include "core/I18n.hpp"
#include "core/LicenseManager.hpp"
#include "ui/LicenseDialog.hpp"
#include "ui/ObsEncoderPropsDialog.hpp"
#include "ui/ThemeStyle.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItem>
#include <QStandardItemModel>
#include <QStyle>
#include <QVBoxLayout>

#include <algorithm>

namespace {

namespace i18n = obs_inputswitcher::i18n;

class ObsOutputPropsDialog final : public QDialog {
public:
    ObsOutputPropsDialog(const QString &outputId,
                         const QString &outputName,
                         const QString &initialJson,
                         const QString &defaultNdiName = QString(),
                         QWidget *parent = nullptr)
        : QDialog(parent),
          outputId_(outputId)
    {
        setWindowTitle(i18n::trFmt("VideoOutputs.DeviceConfigTitle", outputName));
        ThemeStyle::applyAppIcon(this);
        resize(520, 400);

        const QByteArray idUtf8 = outputId.toUtf8();
        settings_ = obs_output_defaults(idUtf8.constData());
        if (!settings_) {
            settings_ = obs_data_create();
        }
        if (!initialJson.trimmed().isEmpty()) {
            const QByteArray jsonUtf8 = initialJson.toUtf8();
            OBSDataAutoRelease overlay = obs_data_create_from_json(jsonUtf8.constData());
            if (overlay) {
                obs_data_apply(settings_, overlay);
            }
        }

        if (outputId.compare(QLatin1String("ndi_output"), Qt::CaseInsensitive) == 0) {
            static constexpr const char kDistroAvPlaceholder[] = "DistroAV output (changeme)";
            const QString curGroup = QString::fromUtf8(obs_data_get_string(settings_, "ndi_groups")).trimmed();
            if (!obs_data_has_user_value(settings_, "ndi_groups") ||
                curGroup == QLatin1String(kDistroAvPlaceholder)) {
                obs_data_set_string(settings_, "ndi_groups", "");
            }
            const QString curName = QString::fromUtf8(obs_data_get_string(settings_, "ndi_name")).trimmed();
            if ((!obs_data_has_user_value(settings_, "ndi_name") ||
                 curName.isEmpty() ||
                 curName == QLatin1String(kDistroAvPlaceholder)) &&
                !defaultNdiName.trimmed().isEmpty()) {
                obs_data_set_string(settings_, "ndi_name", defaultNdiName.trimmed().toUtf8().constData());
            }
        }

        props_ = obs_get_output_properties(idUtf8.constData());

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        auto *scroll = new QScrollArea(this);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);

        formHost_ = new QWidget(scroll);
        formLayout_ = new QFormLayout(formHost_);
        formLayout_->setContentsMargins(6, 6, 6, 6);
        formLayout_->setSpacing(8);
        scroll->setWidget(formHost_);
        root->addWidget(scroll, 1);

        rebuildForm();

        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(buttons);

        applyTheme();
        ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    }

    ~ObsOutputPropsDialog() override
    {
        if (props_) {
            obs_properties_destroy(props_);
            props_ = nullptr;
        }
        if (settings_) {
            obs_data_release(settings_);
            settings_ = nullptr;
        }
    }

    QString resultJson() const
    {
        if (!settings_) {
            return {};
        }
        const char *json = obs_data_get_json(settings_);
        return json ? QString::fromUtf8(json) : QString();
    }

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
        setStyleSheet(ThemeStyle::dialogBaseQss(ThemeStyle::tokens()));
    }

    void scheduleRebuildForm()
    {
        if (rebuildPending_) {
            return;
        }
        rebuildPending_ = true;
        QPointer<ObsOutputPropsDialog> guard(this);
        QMetaObject::invokeMethod(
            this,
            [guard]() {
                if (!guard) {
                    return;
                }
                guard->rebuildPending_ = false;
                guard->rebuildForm();
            },
            Qt::QueuedConnection);
    }

    void rebuildForm()
    {
        while (formLayout_->rowCount() > 0) {
            formLayout_->removeRow(0);
        }

        if (!props_) {
            formLayout_->addRow(new QLabel(i18n::tr("VideoOutputs.NoConfigurableProps"), formHost_));
            return;
        }

        obs_property_t *prop = obs_properties_first(props_);
        while (prop) {
            addPropertyRow(prop);
            obs_property_next(&prop);
        }

        if (formLayout_->rowCount() == 0) {
            formLayout_->addRow(new QLabel(i18n::tr("VideoOutputs.NoExposedProps"), formHost_));
        }
    }

    void addPropertyRow(obs_property_t *prop)
    {
        if (!prop || !obs_property_visible(prop)) {
            return;
        }
        const char *rawName = obs_property_name(prop);
        const char *rawDesc = obs_property_description(prop);
        if (!rawName || !*rawName) {
            return;
        }

        const QString key = QString::fromUtf8(rawName);
        const QString desc = (rawDesc && *rawDesc) ? QString::fromUtf8(rawDesc) : key;
        const bool enabled = obs_property_enabled(prop);

        switch (obs_property_get_type(prop)) {
        case OBS_PROPERTY_BOOL: {
            auto *chk = new QCheckBox(desc, formHost_);
            chk->setEnabled(enabled);
            chk->setChecked(obs_data_get_bool(settings_, rawName));
            connect(chk, &QCheckBox::toggled, this, [this, prop, key](bool checked) {
                const QByteArray k = key.toUtf8();
                obs_data_set_bool(settings_, k.constData(), checked);
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
            formLayout_->addRow(QString(), chk);
            break;
        }

        case OBS_PROPERTY_INT: {
            auto *spin = new QSpinBox(formHost_);
            spin->setEnabled(enabled);
            spin->setRange(obs_property_int_min(prop), obs_property_int_max(prop));
            spin->setSingleStep(std::max(1, obs_property_int_step(prop)));
            spin->setValue(static_cast<int>(obs_data_get_int(settings_, rawName)));
            connect(spin, &QSpinBox::valueChanged, this, [this, prop, key](int val) {
                const QByteArray k = key.toUtf8();
                obs_data_set_int(settings_, k.constData(), val);
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
            formLayout_->addRow(desc, spin);
            break;
        }

        case OBS_PROPERTY_FLOAT: {
            auto *dspin = new QDoubleSpinBox(formHost_);
            dspin->setEnabled(enabled);
            dspin->setRange(obs_property_float_min(prop), obs_property_float_max(prop));
            dspin->setSingleStep(obs_property_float_step(prop));
            dspin->setValue(obs_data_get_double(settings_, rawName));
            connect(dspin, &QDoubleSpinBox::valueChanged, this, [this, prop, key](double val) {
                const QByteArray k = key.toUtf8();
                obs_data_set_double(settings_, k.constData(), val);
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
            formLayout_->addRow(desc, dspin);
            break;
        }

        case OBS_PROPERTY_TEXT: {
            if (obs_property_text_type(prop) == OBS_TEXT_INFO) {
                auto *lbl = new QLabel(desc, formHost_);
                lbl->setWordWrap(true);
                formLayout_->addRow(lbl);
            } else {
                auto *edit = new QLineEdit(QString::fromUtf8(obs_data_get_string(settings_, rawName)), formHost_);
                edit->setEnabled(enabled);
                if (obs_property_text_type(prop) == OBS_TEXT_PASSWORD) {
                    edit->setEchoMode(QLineEdit::Password);
                }
                connect(edit, &QLineEdit::textChanged, this, [this, prop, key](const QString &txt) {
                    const QByteArray k = key.toUtf8();
                    obs_data_set_string(settings_, k.constData(), txt.toUtf8().constData());
                    if (obs_property_modified(prop, settings_)) {
                        scheduleRebuildForm();
                    }
                });
                formLayout_->addRow(desc, edit);
            }
            break;
        }

        case OBS_PROPERTY_LIST: {
            auto *combo = new QComboBox(formHost_);
            combo->setEnabled(enabled);
            const enum obs_combo_format fmt = obs_property_list_format(prop);
            const size_t count = obs_property_list_item_count(prop);
            int curIdx = -1;

            const QString curStr = QString::fromUtf8(obs_data_get_string(settings_, rawName));
            const long long curInt = obs_data_get_int(settings_, rawName);
            const double curFloat = obs_data_get_double(settings_, rawName);
            const bool curBool = obs_data_get_bool(settings_, rawName);

            for (size_t i = 0; i < count; ++i) {
                const char *itemName = obs_property_list_item_name(prop, i);
                const QString label = itemName ? QString::fromUtf8(itemName) : QString::number(i);
                if (fmt == OBS_COMBO_FORMAT_STRING) {
                    const char *v = obs_property_list_item_string(prop, i);
                    const QString sv = v ? QString::fromUtf8(v) : QString();
                    combo->addItem(label, sv);
                    if (sv == curStr) {
                        curIdx = static_cast<int>(i);
                    }
                } else if (fmt == OBS_COMBO_FORMAT_INT) {
                    const long long v = obs_property_list_item_int(prop, i);
                    combo->addItem(label, QVariant::fromValue(v));
                    if (v == curInt) {
                        curIdx = static_cast<int>(i);
                    }
                } else if (fmt == OBS_COMBO_FORMAT_FLOAT) {
                    const double v = obs_property_list_item_float(prop, i);
                    combo->addItem(label, v);
                    if (qFuzzyCompare(v, curFloat)) {
                        curIdx = static_cast<int>(i);
                    }
                } else if (fmt == OBS_COMBO_FORMAT_BOOL) {
                    const bool v = obs_property_list_item_bool(prop, i);
                    combo->addItem(label, v);
                    if (v == curBool) {
                        curIdx = static_cast<int>(i);
                    }
                }
            }
            if (curIdx >= 0) {
                combo->setCurrentIndex(curIdx);
            }

            connect(combo, &QComboBox::currentIndexChanged, this, [this, prop, key, combo, fmt](int idx) {
                if (idx < 0) {
                    return;
                }
                const QByteArray k = key.toUtf8();
                const QVariant data = combo->itemData(idx);
                if (fmt == OBS_COMBO_FORMAT_STRING) {
                    obs_data_set_string(settings_, k.constData(), data.toString().toUtf8().constData());
                } else if (fmt == OBS_COMBO_FORMAT_INT) {
                    obs_data_set_int(settings_, k.constData(), data.toLongLong());
                } else if (fmt == OBS_COMBO_FORMAT_FLOAT) {
                    obs_data_set_double(settings_, k.constData(), data.toDouble());
                } else if (fmt == OBS_COMBO_FORMAT_BOOL) {
                    obs_data_set_bool(settings_, k.constData(), data.toBool());
                }
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
            formLayout_->addRow(desc, combo);
            break;
        }

        default:
            break;
        }
    }

    QString outputId_;
    obs_data_t *settings_ = nullptr;
    obs_properties_t *props_ = nullptr;
    QWidget *formHost_ = nullptr;
    QFormLayout *formLayout_ = nullptr;
    bool rebuildPending_ = false;
    bool applyingTheme_ = false;
};

class SrtConfigDialog final : public QDialog {
public:
    SrtConfigDialog(const QString &slotTitle,
                    const SrtOutputSettings &initial,
                    const std::vector<VideoEncoderOption> &encoders,
                    QWidget *parent = nullptr)
        : QDialog(parent),
          settings_(initial)
    {
        setWindowTitle(i18n::trFmt("VideoOutputs.SrtDialogTitle", slotTitle));
        ThemeStyle::applyAppIcon(this);
        resize(540, 480);

        auto *root = new QVBoxLayout(this);
        root->setContentsMargins(14, 14, 14, 14);
        root->setSpacing(10);

        auto *form = new QFormLayout();
        form->setSpacing(8);

        modeCombo_ = new QComboBox(this);
        modeCombo_->addItem(i18n::tr("VideoOutputs.SrtModeListener"), QStringLiteral("listener"));
        modeCombo_->addItem(i18n::tr("VideoOutputs.SrtModeCaller"), QStringLiteral("caller"));
        modeCombo_->addItem(i18n::tr("VideoOutputs.SrtModeRendezvous"), QStringLiteral("rendezvous"));
        const int modeIdx = modeCombo_->findData(initial.mode);
        modeCombo_->setCurrentIndex(modeIdx >= 0 ? modeIdx : 0);
        form->addRow(i18n::tr("VideoOutputs.SrtModeLabel"), modeCombo_);

        hostLabel_ = new QLabel(this);
        hostEdit_ = new QLineEdit(initial.host, this);
        form->addRow(hostLabel_, hostEdit_);

        portSpin_ = new QSpinBox(this);
        portSpin_->setRange(1, 65535);
        portSpin_->setValue(std::clamp(initial.port, 1, 65535));
        form->addRow(i18n::tr("VideoOutputs.SrtPortLabel"), portSpin_);

        latencySpin_ = new QSpinBox(this);
        latencySpin_->setRange(20, 8000);
        latencySpin_->setSingleStep(10);
        latencySpin_->setValue(std::clamp(initial.latencyMs, 20, 8000));
        form->addRow(i18n::tr("VideoOutputs.SrtLatencyLabel"), latencySpin_);

        auto *passRow = new QHBoxLayout();
        passRow->setSpacing(6);
        passEdit_ = new QLineEdit(initial.passphrase, this);
        passEdit_->setEchoMode(QLineEdit::Password);
        passEdit_->setPlaceholderText(i18n::tr("VideoOutputs.SrtPassphrasePlaceholder"));
        passEdit_->setMaxLength(79);
        passRow->addWidget(passEdit_, 1);

        auto *showPassBtn = new QPushButton(QStringLiteral("***"), this);
        showPassBtn->setCheckable(true);
        showPassBtn->setFixedWidth(44);
        showPassBtn->setCursor(Qt::PointingHandCursor);
        connect(showPassBtn, &QPushButton::toggled, this, [this, showPassBtn](bool vis) {
            passEdit_->setEchoMode(vis ? QLineEdit::Normal : QLineEdit::Password);
            showPassBtn->setText(vis ? QStringLiteral("Abc") : QStringLiteral("***"));
        });
        passRow->addWidget(showPassBtn);
        form->addRow(i18n::tr("VideoOutputs.SrtPassphraseLabel"), passRow);

        keyLenCombo_ = new QComboBox(this);
        keyLenCombo_->addItem(QStringLiteral("AES-128"), 16);
        keyLenCombo_->addItem(QStringLiteral("AES-192"), 24);
        keyLenCombo_->addItem(QStringLiteral("AES-256"), 32);
        const int klIdx = keyLenCombo_->findData(initial.pbkeylen);
        keyLenCombo_->setCurrentIndex(klIdx >= 0 ? klIdx : 0);
        form->addRow(i18n::tr("VideoOutputs.SrtEncryptionLabel"), keyLenCombo_);

        streamIdEdit_ = new QLineEdit(initial.streamId, this);
        streamIdEdit_->setPlaceholderText(i18n::tr("VideoOutputs.SrtStreamIdPlaceholder"));
        streamIdEdit_->setToolTip(i18n::tr("VideoOutputs.SrtStreamIdCallerOnlyTip"));
        form->addRow(i18n::tr("VideoOutputs.SrtStreamIdLabel"), streamIdEdit_);

        auto *encRowWidget = new QWidget(this);
        auto *encRow = new QHBoxLayout(encRowWidget);
        encRow->setContentsMargins(0, 0, 0, 0);
        encRow->setSpacing(6);

        encoderCombo_ = new QComboBox(encRowWidget);
        encoderCombo_->addItem(i18n::tr("VideoOutputs.SrtEncoderAuto"), QStringLiteral("auto"));
        for (const auto &enc : encoders) {
            encoderCombo_->addItem(enc.displayName, enc.id);
        }
        const int encIdx = encoderCombo_->findData(initial.videoEncoderId);
        encoderCombo_->setCurrentIndex(encIdx >= 0 ? encIdx : 0);
        lastEncoderId_ = encoderCombo_->currentData().toString();
        encoderSettingsJson_ = (lastEncoderId_ == QLatin1String("auto"))
            ? QString()
            : initial.videoEncoderSettingsJson.trimmed();
        encRow->addWidget(encoderCombo_, 1);

        advancedEncBtn_ = new QPushButton(i18n::tr("EncoderProps.AdvancedBtn"), encRowWidget);
        advancedEncBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
        advancedEncBtn_->setCursor(Qt::PointingHandCursor);
        encRow->addWidget(advancedEncBtn_);

        form->addRow(i18n::tr("VideoOutputs.SrtVideoEncoderLabel"), encRowWidget);

        vBitrateSpin_ = new QSpinBox(this);
        vBitrateSpin_->setRange(500, 50000);
        vBitrateSpin_->setSingleStep(500);
        vBitrateSpin_->setValue(std::clamp(initial.videoBitrateKbps, 500, 50000));
        form->addRow(i18n::tr("VideoOutputs.SrtVideoBitrateLabel"), vBitrateSpin_);

        keyintSpin_ = new QSpinBox(this);
        keyintSpin_->setRange(1, 10);
        keyintSpin_->setValue(std::clamp(initial.keyintSec, 1, 10));
        form->addRow(i18n::tr("VideoOutputs.SrtKeyframeLabel"), keyintSpin_);

        aBitrateCombo_ = new QComboBox(this);
        for (int br : {96, 128, 160, 192, 256, 320}) {
            aBitrateCombo_->addItem(QStringLiteral("%1 kbps").arg(br), br);
        }
        const int abIdx = aBitrateCombo_->findData(initial.audioBitrateKbps);
        aBitrateCombo_->setCurrentIndex(abIdx >= 0 ? abIdx : 3);
        form->addRow(i18n::tr("VideoOutputs.SrtAudioBitrateLabel"), aBitrateCombo_);

        urlPreviewEdit_ = new QLineEdit(this);
        urlPreviewEdit_->setReadOnly(true);
        form->addRow(i18n::tr("VideoOutputs.SrtUrlPreviewLabel"), urlPreviewEdit_);

        root->addLayout(form);

        playerHintLabel_ = new QLabel(this);
        playerHintLabel_->setWordWrap(true);
        playerHintLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
        root->addWidget(playerHintLabel_);

        auto *encHint = new QLabel(i18n::tr("VideoOutputs.SrtEncoderHint"), this);
        encHint->setObjectName(QStringLiteral("DialogSubtitle"));
        encHint->setWordWrap(true);
        root->addWidget(encHint);

        errorLabel_ = new QLabel(this);
        errorLabel_->setObjectName(QStringLiteral("ErrorLabel"));
        errorLabel_->setWordWrap(true);
        errorLabel_->hide();
        root->addWidget(errorLabel_);

        root->addStretch(1);

        auto *btns = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        connect(btns, &QDialogButtonBox::accepted, this, &SrtConfigDialog::onAcceptClicked);
        connect(btns, &QDialogButtonBox::rejected, this, &QDialog::reject);
        root->addWidget(btns);

        connect(modeCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
            const QString mode = modeCombo_->currentData().toString();
            if (mode == QLatin1String("listener") && hostEdit_->text().trimmed().isEmpty()) {
                hostEdit_->setText(QStringLiteral("0.0.0.0"));
            } else if (mode != QLatin1String("listener") && hostEdit_->text().trimmed() == QLatin1String("0.0.0.0")) {
                hostEdit_->clear();
            }
            updateModeAndPreview();
        });
        connect(hostEdit_, &QLineEdit::textChanged, this, [this](const QString &) { updateModeAndPreview(); });
        connect(portSpin_, &QSpinBox::valueChanged, this, [this](int) { updateModeAndPreview(); });
        connect(latencySpin_, &QSpinBox::valueChanged, this, [this](int) { updateModeAndPreview(); });
        connect(passEdit_, &QLineEdit::textChanged, this, [this](const QString &) { updateModeAndPreview(); });
        connect(keyLenCombo_, &QComboBox::currentIndexChanged, this, [this](int) { updateModeAndPreview(); });
        connect(streamIdEdit_, &QLineEdit::textChanged, this, [this](const QString &) { updateModeAndPreview(); });
        connect(encoderCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
            const QString id = encoderCombo_->currentData().toString();
            if (id != lastEncoderId_) {
                encoderSettingsJson_.clear();
                lastEncoderId_ = id;
            }
            refreshAdvancedEncoderButton();
        });
        connect(advancedEncBtn_, &QPushButton::clicked, this, [this]() {
            const QString id = encoderCombo_->currentData().toString();
            if (id.isEmpty() || id == QLatin1String("auto")) {
                return;
            }
            ObsEncoderPropsDialog dlg(
                id,
                encoderCombo_->currentText(),
                encoderSettingsJson_,
                vBitrateSpin_->value(),
                keyintSpin_->value(),
                this);
            if (dlg.exec() == QDialog::Accepted) {
                encoderSettingsJson_ = dlg.resultJson();
                {
                    QSignalBlocker b1(vBitrateSpin_);
                    QSignalBlocker b2(keyintSpin_);
                    vBitrateSpin_->setValue(dlg.resultBitrateKbps(vBitrateSpin_->value()));
                    keyintSpin_->setValue(dlg.resultKeyintSec(keyintSpin_->value()));
                }
                refreshAdvancedEncoderButton();
            }
        });
        auto syncSrtBasicToJson = [this]() {
            if (!encoderSettingsJson_.trimmed().isEmpty()) {
                encoderSettingsJson_ = ObsEncoderPropsDialog::syncBasicFieldsIntoJson(
                    encoderSettingsJson_, vBitrateSpin_->value(), keyintSpin_->value());
            }
        };
        connect(vBitrateSpin_, &QSpinBox::valueChanged, this, [syncSrtBasicToJson](int) { syncSrtBasicToJson(); });
        connect(keyintSpin_, &QSpinBox::valueChanged, this, [syncSrtBasicToJson](int) { syncSrtBasicToJson(); });

        refreshAdvancedEncoderButton();
        updateModeAndPreview();
        applyTheme();
        ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    }

    SrtOutputSettings resultSettings() const { return settings_; }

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
    SrtOutputSettings collectSettings() const
    {
        SrtOutputSettings s;
        s.mode = modeCombo_->currentData().toString();
        s.host = hostEdit_->text().trimmed();
        s.port = portSpin_->value();
        s.latencyMs = latencySpin_->value();
        s.passphrase = passEdit_->text();
        s.pbkeylen = keyLenCombo_->currentData().toInt();
        s.streamId = (s.mode == QLatin1String("caller")) ? streamIdEdit_->text().trimmed() : QString();
        s.videoEncoderId = encoderCombo_->currentData().toString();
        s.videoBitrateKbps = vBitrateSpin_->value();
        s.keyintSec = keyintSpin_->value();
        s.audioBitrateKbps = aBitrateCombo_->currentData().toInt();
        s.videoEncoderSettingsJson = (s.videoEncoderId == QLatin1String("auto"))
            ? QString()
            : encoderSettingsJson_.trimmed();
        return s;
    }

    void refreshAdvancedEncoderButton() const
    {
        if (!encoderCombo_ || !advancedEncBtn_) {
            return;
        }
        const QString id = encoderCombo_->currentData().toString();
        const bool isAuto = (id == QLatin1String("auto") || id.isEmpty());
        advancedEncBtn_->setEnabled(!isAuto);
        advancedEncBtn_->setText(!isAuto && !encoderSettingsJson_.trimmed().isEmpty()
                                     ? i18n::tr("EncoderProps.AdvancedBtnCustom")
                                     : i18n::tr("EncoderProps.AdvancedBtn"));
        advancedEncBtn_->setToolTip(isAuto
                                        ? i18n::tr("EncoderProps.SelectSpecificEncoderTip")
                                        : i18n::tr("EncoderProps.AdvancedTip"));
    }

    void updateModeAndPreview()
    {
        const QString mode = modeCombo_->currentData().toString();
        const bool isListener = (mode == QLatin1String("listener"));
        const bool isCaller = (mode == QLatin1String("caller"));

        hostLabel_->setText(i18n::tr(isListener ? "VideoOutputs.SrtBindHostLabel" : "VideoOutputs.SrtHostLabel"));
        hostEdit_->setPlaceholderText(i18n::tr(isListener ? "VideoOutputs.SrtBindPlaceholder" : "VideoOutputs.SrtHostPlaceholder"));

        keyLenCombo_->setEnabled(!passEdit_->text().isEmpty());
        streamIdEdit_->setEnabled(isCaller);

        const SrtOutputSettings cur = collectSettings();
        urlPreviewEdit_->setText(VideoOutputManager::buildSrtUrl(cur, true));

        if (isListener) {
            SrtOutputSettings playerS = cur;
            playerS.mode = QStringLiteral("caller");
            playerS.host = QStringLiteral("127.0.0.1");
            playerS.streamId.clear();
            playerHintLabel_->setText(i18n::trFmt(
                "VideoOutputs.SrtListenerTestHint",
                VideoOutputManager::buildSrtUrl(playerS, true)));
            playerHintLabel_->show();
        } else {
            playerHintLabel_->hide();
        }
        errorLabel_->hide();
    }

    void onAcceptClicked()
    {
        const SrtOutputSettings s = collectSettings();
        if (s.mode != QLatin1String("listener") && s.host.isEmpty()) {
            errorLabel_->setText(i18n::tr("VideoOutputs.Err.SrtHostRequired"));
            errorLabel_->show();
            return;
        }
        if (!s.passphrase.isEmpty()) {
            const qsizetype bytes = s.passphrase.toUtf8().size();
            if (bytes < 10 || bytes > 79) {
                errorLabel_->setText(i18n::tr("VideoOutputs.Err.SrtPassphraseLength"));
                errorLabel_->show();
                return;
            }
        }
        settings_ = s;
        accept();
    }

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

    SrtOutputSettings settings_;
    QComboBox *modeCombo_ = nullptr;
    QLabel *hostLabel_ = nullptr;
    QLineEdit *hostEdit_ = nullptr;
    QSpinBox *portSpin_ = nullptr;
    QSpinBox *latencySpin_ = nullptr;
    QLineEdit *passEdit_ = nullptr;
    QComboBox *keyLenCombo_ = nullptr;
    QLineEdit *streamIdEdit_ = nullptr;
    QComboBox *encoderCombo_ = nullptr;
    QPushButton *advancedEncBtn_ = nullptr;
    QString encoderSettingsJson_;
    QString lastEncoderId_ = QStringLiteral("auto");
    QSpinBox *vBitrateSpin_ = nullptr;
    QSpinBox *keyintSpin_ = nullptr;
    QComboBox *aBitrateCombo_ = nullptr;
    QLineEdit *urlPreviewEdit_ = nullptr;
    QLabel *playerHintLabel_ = nullptr;
    QLabel *errorLabel_ = nullptr;
    bool applyingTheme_ = false;
};

void setComboItemEnabled(QComboBox *combo, int row, bool enabled)
{
    if (!combo || row < 0 || row >= combo->count()) {
        return;
    }
    if (auto *model = qobject_cast<QStandardItemModel *>(combo->model())) {
        if (QStandardItem *item = model->item(row)) {
            item->setEnabled(enabled);
        }
    }
}

} // namespace

VideoOutputsDialog::VideoOutputsDialog(VideoOutputManager *manager, QWidget *parent)
    : QDialog(parent),
      manager_(manager)
{
    setWindowTitle(i18n::tr("VideoOutputs.WindowTitle"));
    ThemeStyle::applyAppIcon(this);
    resize(860, 640);
    setMinimumSize(700, 500);

    setupUi();
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });

    if (manager_) {
        connect(manager_, &VideoOutputManager::slotsUpdated, this, &VideoOutputsDialog::syncUiFromManager);
    }

    syncUiFromManager();
}

void VideoOutputsDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void VideoOutputsDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                             ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    root->setSpacing(10);

    auto *headerRow = new QHBoxLayout();
    headerRow->setSpacing(8);

    auto *titleBox = new QVBoxLayout();
    titleBox->setSpacing(2);
    auto *titleLbl = new QLabel(i18n::tr("VideoOutputs.Title"), this);
    titleLbl->setObjectName(QStringLiteral("DialogTitle"));
    summaryLabel_ = new QLabel(
        i18n::tr("VideoOutputs.Subtitle"),
        this);
    summaryLabel_->setObjectName(QStringLiteral("DialogSubtitle"));
    summaryLabel_->setWordWrap(true);
    titleBox->addWidget(titleLbl);
    titleBox->addWidget(summaryLabel_);
    headerRow->addLayout(titleBox, 1);

    auto *refreshBtn = new QPushButton(i18n::tr("VideoOutputs.RefreshDevices"), this);
    refreshBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    refreshBtn->setCursor(Qt::PointingHandCursor);
    connect(refreshBtn, &QPushButton::clicked, this, &VideoOutputsDialog::onRefreshDevices);
    headerRow->addWidget(refreshBtn);

    addOutputBtn_ = new QPushButton(i18n::tr("VideoOutputs.AddOutputBtn"), this);
    addOutputBtn_->setObjectName(QStringLiteral("PrimaryButton"));
    addOutputBtn_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    addOutputBtn_->setCursor(Qt::PointingHandCursor);
    addOutputBtn_->setToolTip(i18n::tr("VideoOutputs.AddOutputTip"));
    connect(addOutputBtn_, &QPushButton::clicked, this, [this]() {
        if (!manager_) {
            return;
        }
        if (!manager_->canAddConfigurableSlot()) {
            if (manager_->configurableSlotCount() < VideoOutputManager::kMaxConfigurableSlots) {
                LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.VideoOutputs"));
                syncUiFromManager();
            }
            return;
        }
        const int newIdx = manager_->addConfigurableSlot();
        if (newIdx >= 0 && scrollArea_ && cards_.contains(newIdx)) {
            if (QWidget *w = cards_[newIdx].cardWidget) {
                scrollArea_->ensureWidgetVisible(w, 0, 24);
            }
        }
    });
    headerRow->addWidget(addOutputBtn_);

    auto *stopAllBtn = new QPushButton(i18n::tr("VideoOutputs.StopAll"), this);
    stopAllBtn->setObjectName(QStringLiteral("DangerButton"));
    stopAllBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    stopAllBtn->setCursor(Qt::PointingHandCursor);
    connect(stopAllBtn, &QPushButton::clicked, this, [this]() {
        if (manager_) {
            manager_->stopAllOutputs();
        }
    });
    headerRow->addWidget(stopAllBtn);

    root->addLayout(headerRow);

    capacityBanner_ = new QFrame(this);
    capacityBanner_->setObjectName(QStringLiteral("HardwareCapacityBanner"));
    capacityBanner_->setProperty("warning", false);
    auto *bannerLay = new QHBoxLayout(capacityBanner_);
    bannerLay->setContentsMargins(10, 6, 10, 6);
    bannerLay->setSpacing(8);
    capacityBannerLabel_ = new QLabel(i18n::tr("VideoOutputs.HardwareCapacityNotice"), capacityBanner_);
    capacityBannerLabel_->setObjectName(QStringLiteral("HardwareCapacityText"));
    capacityBannerLabel_->setWordWrap(true);
    bannerLay->addWidget(capacityBannerLabel_, 1);
    root->addWidget(capacityBanner_);

    scrollArea_ = new QScrollArea(this);
    scrollArea_->setWidgetResizable(true);
    scrollArea_->setFrameShape(QFrame::NoFrame);

    cardsHost_ = new QWidget(scrollArea_);
    cardsLayout_ = new QVBoxLayout(cardsHost_);
    cardsLayout_->setContentsMargins(0, 0, 4, 0);
    cardsLayout_->setSpacing(10);

    rebuildCards();

    scrollArea_->setWidget(cardsHost_);
    root->addWidget(scrollArea_, 1);

    auto *closeRow = new QHBoxLayout();
    closeRow->addStretch(1);
    auto *closeBtn = new QPushButton(i18n::tr("Common.Close"), this);
    closeBtn->setFixedSize(96, ThemeStyle::kBtnHeightDefault);
    closeBtn->setCursor(Qt::PointingHandCursor);
    connect(closeBtn, &QPushButton::clicked, this, &QDialog::accept);
    closeRow->addWidget(closeBtn);
    root->addLayout(closeRow);
}

void VideoOutputsDialog::rebuildCards()
{
    if (!cardsHost_ || !cardsLayout_) {
        return;
    }

    cards_.clear();
    while (QLayoutItem *item = cardsLayout_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->hide();
            w->deleteLater();
        }
        delete item;
    }

    const int count = manager_
        ? manager_->configurableSlotCount()
        : VideoOutputManager::kDefaultConfigurableSlotCount;
    lastBuiltConfigurableCount_ = count;

    for (int i = 0; i < count; ++i) {
        if (QWidget *card = createSlotCard(i, cardsHost_)) {
            cardsLayout_->addWidget(card);
        }
    }

    auto *vcHeader = new QLabel(i18n::tr("VideoOutputs.VirtualCamSection"), cardsHost_);
    vcHeader->setObjectName(QStringLiteral("SectionBannerLabel"));
    cardsLayout_->addWidget(vcHeader);

    if (QWidget *vcCard = createSlotCard(VideoOutputManager::kVirtualCamSlotIndex, cardsHost_)) {
        cardsLayout_->addWidget(vcCard);
    }

    cardsLayout_->addStretch(1);
}

QWidget *VideoOutputsDialog::createSlotCard(int slotIndex, QWidget *parent)
{
    auto *card = new QFrame(parent);
    card->setObjectName(QStringLiteral("SlotCard"));
    auto *cardLay = new QVBoxLayout(card);
    cardLay->setContentsMargins(12, 10, 12, 10);
    cardLay->setSpacing(8);

    SlotCardWidgets w;
    w.cardWidget = card;
    const bool isVc = VideoOutputManager::isVirtualCamSlot(slotIndex);

    // Header row
    auto *topRow = new QHBoxLayout();
    topRow->setSpacing(8);

    w.labelEdit = new QLineEdit(
        isVc ? i18n::tr("VideoOutputs.VirtualCamera") : i18n::trFmt("Common.OutputN", slotIndex + 1),
        card);
    w.labelEdit->setMaximumWidth(200);
    w.labelEdit->setPlaceholderText(i18n::tr("VideoOutputs.NamePlaceholder"));
    connect(w.labelEdit, &QLineEdit::editingFinished, this, [this, slotIndex]() { commitSlotFromUi(slotIndex); });
    topRow->addWidget(w.labelEdit);

    w.statusPill = new QLabel(i18n::tr("VideoOutputs.StatusIdle"), card);
    w.statusPill->setObjectName(QStringLiteral("StatusIdle"));
    topRow->addWidget(w.statusPill);

    topRow->addStretch(1);

    w.autoStartCheck = new QCheckBox(i18n::tr("VideoOutputs.AutoStart"), card);
    w.autoStartCheck->setToolTip(i18n::tr("VideoOutputs.AutoStartTip"));
    connect(w.autoStartCheck, &QCheckBox::toggled, this, [this, slotIndex](bool) { commitSlotFromUi(slotIndex); });
    topRow->addWidget(w.autoStartCheck);

    w.toggleBtn = new QPushButton(i18n::tr("Common.Start"), card);
    w.toggleBtn->setObjectName(QStringLiteral("StartButton"));
    w.toggleBtn->setCheckable(true);
    w.toggleBtn->setFixedSize(96, ThemeStyle::kBtnHeightDefault);
    w.toggleBtn->setCursor(Qt::PointingHandCursor);
    connect(w.toggleBtn, &QPushButton::clicked, this, [this, slotIndex](bool checked) {
        if (syncingUi_ || !manager_) {
            return;
        }
        commitSlotFromUi(slotIndex);
        if (checked) {
            if (!manager_->isSlotAllowedByLicense(slotIndex)) {
                LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.VideoOutputs"));
                syncUiFromManager();
                return;
            }
            const VideoOutputSlotConfig cur = manager_->slotConfig(slotIndex);
            if (!manager_->isTargetKindAllowedByLicense(cur.targetKind)) {
                LicenseDialog::showForFeature(this, i18n::tr("License.ProLock.VideoOutputsProTarget"));
                syncUiFromManager();
                return;
            }
        }
        manager_->setSlotActive(slotIndex, checked);
    });
    topRow->addWidget(w.toggleBtn);

    w.removeBtn = new QPushButton(QStringLiteral("×"), card);
    w.removeBtn->setObjectName(QStringLiteral("RemoveSlotBtn"));
    w.removeBtn->setFixedSize(28, ThemeStyle::kBtnHeightDefault);
    w.removeBtn->setCursor(Qt::PointingHandCursor);
    w.removeBtn->setToolTip(i18n::tr("VideoOutputs.RemoveOutputTip"));
    w.removeBtn->setVisible(!isVc);
    connect(w.removeBtn, &QPushButton::clicked, this, [this, slotIndex]() {
        if (syncingUi_ || !manager_ || !manager_->canRemoveConfigurableSlot(slotIndex)) {
            return;
        }
        const VideoOutputSlotConfig cfg = manager_->slotConfig(slotIndex);
        if (cfg.active) {
            const auto ans = QMessageBox::question(
                this,
                i18n::tr("VideoOutputs.RemoveConfirmTitle"),
                i18n::trFmt("VideoOutputs.RemoveActiveConfirm", manager_->slotDisplayLabel(slotIndex)),
                QMessageBox::Yes | QMessageBox::No,
                QMessageBox::No);
            if (ans != QMessageBox::Yes) {
                return;
            }
        }
        manager_->removeConfigurableSlot(slotIndex);
    });
    topRow->addWidget(w.removeBtn);

    cardLay->addLayout(topRow);

    // Form grid
    auto *grid = new QGridLayout();
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(6);

    // Row 0: Fonte & Entrada
    grid->addWidget(new QLabel(i18n::tr("VideoOutputs.SourceLabel"), card), 0, 0);
    w.sourceKindCombo = new QComboBox(card);
    w.sourceKindCombo->addItem(i18n::tr("Common.Program"), static_cast<int>(VideoOutputSourceKind::Program));
    w.sourceKindCombo->addItem(i18n::tr("Common.Preview"), static_cast<int>(VideoOutputSourceKind::Preview));
    w.sourceKindCombo->addItem(i18n::tr("VideoOutputs.MultiViewOption"), static_cast<int>(VideoOutputSourceKind::MultiView));
    w.sourceKindCombo->addItem(i18n::tr("Common.VerticalProgram"), static_cast<int>(VideoOutputSourceKind::VerticalProgram));
    w.sourceKindCombo->addItem(i18n::tr("Common.SpecificInput"), static_cast<int>(VideoOutputSourceKind::Input));
    connect(w.sourceKindCombo, &QComboBox::currentIndexChanged, this, [this, slotIndex](int) {
        if (!syncingUi_) {
            populateSlotCombos(slotIndex);
            updateSlotEnabledStates(slotIndex);
            commitSlotFromUi(slotIndex);
        }
    });
    grid->addWidget(w.sourceKindCombo, 0, 1);

    w.sourceItemCombo = new QComboBox(card);
    connect(w.sourceItemCombo, &QComboBox::currentIndexChanged, this, [this, slotIndex](int) {
        commitSlotFromUi(slotIndex);
    });
    grid->addWidget(w.sourceItemCombo, 0, 2, 1, 2);

    // Row 1: DSK 1..4 & Bus Áudio
    grid->addWidget(new QLabel(i18n::tr("VideoOutputs.DskLabel"), card), 1, 0);
    auto *dskRow = new QHBoxLayout();
    dskRow->setSpacing(4);
    for (int d = 0; d < VideoOutputManager::kDskCount; ++d) {
        auto *btn = new QPushButton(QString::number(d + 1), card);
        btn->setObjectName(QStringLiteral("DskToggleBtn"));
        btn->setCheckable(true);
        btn->setChecked(true);
        btn->setFixedSize(32, 26);
        btn->setCursor(Qt::PointingHandCursor);
        btn->setAttribute(Qt::WA_AlwaysShowToolTips, true);
        btn->setToolTip(i18n::trFmt("VideoOutputs.DskToggleTip", d + 1));
        connect(btn, &QPushButton::toggled, this, [this, slotIndex](bool) { commitSlotFromUi(slotIndex); });
        w.dskBtns[static_cast<size_t>(d)] = btn;
        dskRow->addWidget(btn);
    }
    w.overlayBtn = new QPushButton(i18n::tr("VideoOutputs.OverlayShort"), card);
    w.overlayBtn->setObjectName(QStringLiteral("DskToggleBtn"));
    w.overlayBtn->setCheckable(true);
    w.overlayBtn->setChecked(true);
    w.overlayBtn->setFixedSize(36, 26);
    w.overlayBtn->setCursor(Qt::PointingHandCursor);
    w.overlayBtn->setToolTip(i18n::tr("VideoOutputs.OverlayToggleTip"));
    connect(w.overlayBtn, &QPushButton::toggled, this, [this, slotIndex](bool) { commitSlotFromUi(slotIndex); });
    dskRow->addWidget(w.overlayBtn);
    dskRow->addStretch(1);
    grid->addLayout(dskRow, 1, 1);

    auto *audioBox = new QHBoxLayout();
    audioBox->setSpacing(6);
    audioBox->addWidget(new QLabel(i18n::tr("VideoOutputs.AudioBusLabel"), card));
    w.audioBusCombo = new QComboBox(card);
    w.audioBusCombo->addItem(i18n::tr("AudioBus.BusMFull"), 0);
    w.audioBusCombo->addItem(i18n::tr("AudioBus.BusA"), 1);
    w.audioBusCombo->addItem(i18n::tr("AudioBus.BusB"), 2);
    w.audioBusCombo->addItem(i18n::tr("AudioBus.BusC"), 3);
    w.audioBusCombo->addItem(i18n::tr("AudioBus.BusD"), 4);
    w.audioBusCombo->addItem(i18n::tr("AudioBus.BusE"), 5);
    w.audioBusCombo->setToolTip(i18n::tr("VideoOutputs.AudioBusTip"));
    connect(w.audioBusCombo, &QComboBox::currentIndexChanged, this, [this, slotIndex](int) {
        commitSlotFromUi(slotIndex);
    });
    audioBox->addWidget(w.audioBusCombo, 1);
    grid->addLayout(audioBox, 1, 2, 1, 2);

    // Row 2: Destino
    grid->addWidget(new QLabel(i18n::tr("VideoOutputs.TargetLabel"), card), 2, 0);
    w.targetKindCombo = new QComboBox(card);
    if (isVc) {
        w.targetKindCombo->addItem(i18n::tr("VideoOutputs.TargetVirtualCam"), static_cast<int>(VideoOutputTargetKind::VirtualCamera));
        w.targetKindCombo->setEnabled(false);
    } else {
        w.targetKindCombo->addItem(i18n::tr("VideoOutputs.TargetMonitor"), static_cast<int>(VideoOutputTargetKind::ScreenFullscreen));
        w.targetKindCombo->addItem(i18n::tr("VideoOutputs.TargetWindow"), static_cast<int>(VideoOutputTargetKind::Windowed));
        w.targetKindCombo->addItem(i18n::tr("VideoOutputs.TargetHardwarePlugin"), static_cast<int>(VideoOutputTargetKind::Hardware));
        w.targetKindCombo->addItem(i18n::tr("VideoOutputs.TargetNetworkSrtNdi"), static_cast<int>(VideoOutputTargetKind::NetworkSrtNdi));
    }
    connect(w.targetKindCombo, &QComboBox::currentIndexChanged, this, [this, slotIndex](int) {
        if (!syncingUi_) {
            populateSlotCombos(slotIndex);
            updateSlotEnabledStates(slotIndex);
            commitSlotFromUi(slotIndex);
        }
    });
    grid->addWidget(w.targetKindCombo, 2, 1);

    w.targetDeviceCombo = new QComboBox(card);
    connect(w.targetDeviceCombo, &QComboBox::currentIndexChanged, this, [this, slotIndex](int) {
        updateSlotEnabledStates(slotIndex);
        commitSlotFromUi(slotIndex);
    });
    grid->addWidget(w.targetDeviceCombo, 2, 2);

    w.deviceConfigBtn = new QPushButton(i18n::tr("VideoOutputs.ConfigBtn"), card);
    w.deviceConfigBtn->setCursor(Qt::PointingHandCursor);
    w.deviceConfigBtn->setToolTip(i18n::tr("VideoOutputs.ConfigVirtualCamTip"));
    connect(w.deviceConfigBtn, &QPushButton::clicked, this, [this, slotIndex]() {
        openDevicePropertiesDialog(slotIndex);
    });
    grid->addWidget(w.deviceConfigBtn, 2, 3);

    grid->setColumnStretch(1, 2);
    grid->setColumnStretch(2, 2);
    grid->setColumnStretch(3, 0);
    cardLay->addLayout(grid);

    w.hardwareInfoLabel = new QLabel(card);
    w.hardwareInfoLabel->setObjectName(QStringLiteral("HardwareInfoLabel"));
    w.hardwareInfoLabel->setWordWrap(true);
    w.hardwareInfoLabel->hide();
    cardLay->addWidget(w.hardwareInfoLabel);

    w.errorLabel = new QLabel(card);
    w.errorLabel->setObjectName(QStringLiteral("ErrorLabel"));
    w.errorLabel->setWordWrap(true);
    w.errorLabel->hide();
    cardLay->addWidget(w.errorLabel);

    cards_.insert(slotIndex, w);
    return card;
}

void VideoOutputsDialog::applyTheme()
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
        "QFrame#HardwareCapacityBanner {"
        "  background-color: %10; border: 1px solid %11; border-radius: 6px;"
        "}"
        "QFrame#HardwareCapacityBanner[warning=\"true\"] {"
        "  background-color: %12; border: 1px solid %13;"
        "}"
        "QLabel#HardwareCapacityText { color: %14; font-size: 11px; }"
        "QLabel#SectionBannerLabel {"
        "  color: %15; font-size: 11px; font-weight: 700; padding: 6px 2px 2px 2px;"
        "}"
        "QFrame#SlotCard { background-color: %1; border: 1px solid %2; border-radius: 6px; }"
        "QLabel#StatusIdle {"
        "  color: %3; background-color: %4; border: 1px solid %5;"
        "  border-radius: 10px; padding: 2px 8px; font-size: 11px; font-weight: 600;"
        "}"
        "QLabel#StatusLive {"
        "  color: %6; background-color: %7; border: 1px solid %8;"
        "  border-radius: 10px; padding: 2px 8px; font-size: 11px; font-weight: 700;"
        "}"
        "QLabel#HardwareInfoLabel { color: %15; font-size: 11px; font-style: italic; padding-top: 1px; }"
        "QLabel#ErrorLabel { color: %9; font-size: 11px; padding-top: 2px; }"
        "QPushButton#RemoveSlotBtn { font-weight: 700; font-size: 14px; padding: 0px; }"
    ).arg(t.bgSurface, t.borderSubtle, idle.fg, idle.bg, idle.border,
          t.onAirFg, t.outputsActiveBg, t.outputsActiveBorder, t.logDangerColor.name())
     .arg(info.bg, info.border, warn.bg, warn.border, t.textPrimary, t.textSecondary);

    qss += QStringLiteral(
        "QPushButton#DskToggleBtn { padding: 2px; font-weight: 700; }"
        "QPushButton#DskToggleBtn:checked { background-color: %1; border-color: %2; color: %3; }"
        "QPushButton#StartButton:checked { background-color: %4; border-color: %5; color: %3; }"
    ).arg(t.accent, t.accentBorder, t.onAirFg, t.recBg, t.recBorder);

    setStyleSheet(qss);
}

void VideoOutputsDialog::syncUiFromManager()
{
    if (!manager_) {
        return;
    }

    syncingUi_ = true;

    const int configCount = manager_->configurableSlotCount();
    if (configCount != lastBuiltConfigurableCount_ || !cards_.contains(VideoOutputManager::kVirtualCamSlotIndex)) {
        rebuildCards();
    }

    if (addOutputBtn_) {
        const bool canAdd = manager_->canAddConfigurableSlot();
        const bool atHardCap = manager_->configurableSlotCount() >= VideoOutputManager::kMaxConfigurableSlots;
        addOutputBtn_->setEnabled(!atHardCap);
        addOutputBtn_->setText((!canAdd && !atHardCap)
                                   ? QStringLiteral("%1 ★").arg(i18n::tr("VideoOutputs.AddOutputBtn"))
                                   : i18n::tr("VideoOutputs.AddOutputBtn"));
        addOutputBtn_->setToolTip((!canAdd && !atHardCap)
                                      ? i18n::tr("License.ProLock.VideoOutputs")
                                      : i18n::tr("VideoOutputs.AddOutputTip"));
    }

    const int activeCount = manager_->activeOutputCount();
    summaryLabel_->setText(i18n::trFmt(
        "VideoOutputs.SummaryDynamic",
        activeCount,
        configCount,
        manager_->maxAllowedConfigurableSlots()));

    if (capacityBanner_ && capacityBannerLabel_) {
        const bool warnActive = (activeCount >= 4);
        capacityBanner_->setProperty("warning", warnActive);
        capacityBannerLabel_->setText(
            warnActive
                ? i18n::trFmt("VideoOutputs.HardwareCapacityWarn", activeCount)
                : i18n::tr("VideoOutputs.HardwareCapacityNotice"));
        ThemeStyle::repolish(capacityBanner_);
        ThemeStyle::repolish(capacityBannerLabel_);
    }

    for (const VideoOutputSlotConfig &cfg : manager_->allConfiguredSlots()) {
        const int slotIndex = cfg.index;
        if (!cards_.contains(slotIndex)) {
            continue;
        }
        SlotCardWidgets &w = cards_[slotIndex];

        if (w.removeBtn) {
            const bool isVc = VideoOutputManager::isVirtualCamSlot(slotIndex);
            w.removeBtn->setVisible(!isVc);
            w.removeBtn->setEnabled(!isVc && manager_->canRemoveConfigurableSlot(slotIndex));
        }

        {
            QSignalBlocker b1(w.labelEdit);
            w.labelEdit->setText(cfg.label);
        }
        {
            QSignalBlocker b2(w.autoStartCheck);
            w.autoStartCheck->setChecked(cfg.autoStart);
        }
        const bool slotAllowed = manager_->isSlotAllowedByLicense(slotIndex);
        const bool targetAllowed = manager_->isTargetKindAllowedByLicense(cfg.targetKind);
        const bool slotProLocked = !slotAllowed || !targetAllowed;
        {
            QSignalBlocker b4(w.toggleBtn);
            w.toggleBtn->setChecked(cfg.active);
            w.toggleBtn->setText(cfg.active ? i18n::tr("Common.Stop")
                                            : (slotProLocked ? QStringLiteral("PRO") : i18n::tr("Common.Start")));
            w.toggleBtn->setToolTip(
                !slotAllowed ? i18n::tr("License.ProLock.VideoOutputs")
                             : (!targetAllowed ? i18n::tr("License.ProLock.VideoOutputsProTarget") : QString()));
        }

        w.statusPill->setObjectName(cfg.active ? QStringLiteral("StatusLive") : QStringLiteral("StatusIdle"));
        w.statusPill->setText(cfg.active ? i18n::tr("VideoOutputs.StatusLive")
                                         : (slotProLocked ? QStringLiteral("PRO") : i18n::tr("VideoOutputs.StatusIdle")));
        ThemeStyle::repolish(w.statusPill);

        {
            QSignalBlocker b5(w.sourceKindCombo);
            const int sIdx = w.sourceKindCombo->findData(static_cast<int>(cfg.sourceKind));
            if (sIdx >= 0) {
                w.sourceKindCombo->setCurrentIndex(sIdx);
            }
        }
        for (int d = 0; d < VideoOutputManager::kDskCount; ++d) {
            QPushButton *btn = w.dskBtns[static_cast<size_t>(d)];
            QSignalBlocker bd(btn);
            btn->setChecked((cfg.dskMask & (1u << d)) != 0);
        }
        if (w.overlayBtn) {
            QSignalBlocker bo(w.overlayBtn);
            w.overlayBtn->setChecked(cfg.includeVerticalOverlay);
        }
        {
            QSignalBlocker b6(w.audioBusCombo);
            const int aIdx = w.audioBusCombo->findData(cfg.audioBus);
            if (aIdx >= 0) {
                w.audioBusCombo->setCurrentIndex(aIdx);
            }
        }
        {
            QSignalBlocker b7(w.targetKindCombo);
            const int tIdx = w.targetKindCombo->findData(static_cast<int>(cfg.targetKind));
            if (tIdx >= 0) {
                w.targetKindCombo->setCurrentIndex(tIdx);
            }
        }

        populateSlotCombos(slotIndex);

        {
            QSignalBlocker bItem(w.sourceItemCombo);
            const int idx = w.sourceItemCombo->findData(cfg.sourceName);
            if (idx >= 0) {
                w.sourceItemCombo->setCurrentIndex(idx);
            }
        }
        {
            QSignalBlocker bDev(w.targetDeviceCombo);
            const QString targetKey = VideoOutputManager::isObsOutputTarget(cfg.targetKind)
                ? cfg.obsOutputId
                : cfg.screenName;
            const int idx = w.targetDeviceCombo->findData(targetKey);
            if (idx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(idx);
            }
        }

        updateSlotEnabledStates(slotIndex);

        if (w.hardwareInfoLabel) {
            if (cfg.targetKind == VideoOutputTargetKind::Hardware ||
                cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi) {
                const bool isNet = (cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi);
                const QString summary = VideoOutputManager::hardwareChannelSummary(cfg);
                w.hardwareInfoLabel->setText(
                    summary.isEmpty()
                        ? i18n::tr(isNet ? "VideoOutputs.NetworkUnconfigured" : "VideoOutputs.HardwareUnconfigured")
                        : i18n::trFmt(isNet ? "VideoOutputs.NetworkChannelInfo" : "VideoOutputs.HardwareChannelInfo", summary));
                w.hardwareInfoLabel->show();
            } else {
                w.hardwareInfoLabel->hide();
            }
        }

        if (!cfg.lastError.trimmed().isEmpty()) {
            w.errorLabel->setText(i18n::trFmt("VideoOutputs.WarningPrefix", cfg.lastError));
            w.errorLabel->show();
        } else {
            w.errorLabel->hide();
        }
    }

    syncingUi_ = false;
}

void VideoOutputsDialog::populateSlotCombos(int slotIndex)
{
    if (!manager_ || !cards_.contains(slotIndex)) {
        return;
    }

    SlotCardWidgets &w = cards_[slotIndex];
    const auto srcKind = static_cast<VideoOutputSourceKind>(w.sourceKindCombo->currentData().toInt());
    const auto tgtKind = static_cast<VideoOutputTargetKind>(w.targetKindCombo->currentData().toInt());

    {
        QSignalBlocker b(w.sourceItemCombo);
        const QString prev = w.sourceItemCombo->currentData().toString();
        w.sourceItemCombo->clear();

        if (srcKind == VideoOutputSourceKind::Input) {
            for (const QString &name : manager_->availableInputNames()) {
                w.sourceItemCombo->addItem(name, name);
            }
            if (w.sourceItemCombo->count() == 0) {
                w.sourceItemCombo->addItem(i18n::tr("VideoOutputs.NoInputAvailable"), QString());
            }
        } else {
            w.sourceItemCombo->addItem(i18n::tr("VideoOutputs.AutoOption"), QString());
        }

        const int idx = w.sourceItemCombo->findData(prev);
        if (idx >= 0) {
            w.sourceItemCombo->setCurrentIndex(idx);
        }
    }

    {
        QSignalBlocker b(w.targetDeviceCombo);
        const QString prev = w.targetDeviceCombo->currentData().toString();
        w.targetDeviceCombo->clear();

        if (tgtKind == VideoOutputTargetKind::ScreenFullscreen) {
            const std::vector<ScreenDisplayInfo> screens = manager_->availableScreens();
            int firstEnabledIdx = -1;
            int selectedIdx = -1;
            for (const auto &scr : screens) {
                int owner = -1;
                const bool used = manager_->isDestinationUsedByOtherSlot(
                    slotIndex, VideoOutputTargetKind::ScreenFullscreen, scr.name, &owner);
                const QString text = used
                    ? i18n::trFmt("VideoOutputs.InUseBy", scr.description, manager_->slotDisplayLabel(owner))
                    : scr.description;
                const int row = w.targetDeviceCombo->count();
                w.targetDeviceCombo->addItem(text, scr.name);
                setComboItemEnabled(w.targetDeviceCombo, row, !used);
                if (!used && firstEnabledIdx < 0) {
                    firstEnabledIdx = row;
                }
                if (!used && scr.name == prev) {
                    selectedIdx = row;
                }
            }
            if (screens.empty()) {
                w.targetDeviceCombo->addItem(i18n::tr("VideoOutputs.PrimaryMonitor"), QString());
            } else if (selectedIdx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(selectedIdx);
            } else if (firstEnabledIdx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(firstEnabledIdx);
            }
        } else if (tgtKind == VideoOutputTargetKind::Windowed) {
            w.targetDeviceCombo->addItem(i18n::tr("VideoOutputs.FloatingWindowDesc"), QString());
        } else if (tgtKind == VideoOutputTargetKind::Hardware) {
            const std::vector<VideoOutputDeviceInfo> hwDevs = manager_->availableHardwareOutputDevices();
            int selectedIdx = -1;
            for (const auto &d : hwDevs) {
                const QString text = QStringLiteral("%1 (%2)").arg(d.displayName, d.id);
                const int row = w.targetDeviceCombo->count();
                w.targetDeviceCombo->addItem(text, d.id);
                if (d.id == prev) {
                    selectedIdx = row;
                }
            }
            if (hwDevs.empty()) {
                w.targetDeviceCombo->addItem(i18n::tr("VideoOutputs.NoHardwareOutputs"), QString());
            } else if (selectedIdx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(selectedIdx);
            } else {
                w.targetDeviceCombo->setCurrentIndex(0);
            }
        } else if (tgtKind == VideoOutputTargetKind::NetworkSrtNdi) {
            const std::vector<VideoOutputDeviceInfo> netDevs = manager_->availableNetworkOutputDevices();
            int selectedIdx = -1;
            bool hasNdi = false;
            for (const auto &d : netDevs) {
                if (d.id.contains(QStringLiteral("ndi"), Qt::CaseInsensitive)) {
                    hasNdi = true;
                }
                const QString text = (d.id == QLatin1String(VideoOutputManager::kSrtOutputId))
                    ? d.displayName
                    : QStringLiteral("%1 (%2)").arg(d.displayName, d.id);
                const int row = w.targetDeviceCombo->count();
                w.targetDeviceCombo->addItem(text, d.id);
                if (d.id == prev) {
                    selectedIdx = row;
                }
            }
            if (!hasNdi) {
                const int row = w.targetDeviceCombo->count();
                w.targetDeviceCombo->addItem(i18n::tr("VideoOutputs.NdiUnavailableOption"), QString());
                setComboItemEnabled(w.targetDeviceCombo, row, false);
            }
            if (selectedIdx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(selectedIdx);
            } else if (w.targetDeviceCombo->count() > 0) {
                w.targetDeviceCombo->setCurrentIndex(0);
            }
        } else {
            const std::vector<VideoOutputDeviceInfo> devs = manager_->availableVirtualCameraDevices();
            int firstEnabledIdx = -1;
            int selectedIdx = -1;
            for (const auto &d : devs) {
                int owner = -1;
                const bool used = manager_->isDestinationUsedByOtherSlot(
                    slotIndex, VideoOutputTargetKind::VirtualCamera, d.id, &owner);
                const QString baseTitle = (d.id == QLatin1String("virtualcam_output"))
                    ? d.displayName
                    : QStringLiteral("%1 (%2)").arg(d.displayName, d.id);
                const QString text = used
                    ? i18n::trFmt("VideoOutputs.InUseBy", baseTitle, manager_->slotDisplayLabel(owner))
                    : baseTitle;
                const int row = w.targetDeviceCombo->count();
                w.targetDeviceCombo->addItem(text, d.id);
                setComboItemEnabled(w.targetDeviceCombo, row, !used);
                if (!used && firstEnabledIdx < 0) {
                    firstEnabledIdx = row;
                }
                if (!used && d.id == prev) {
                    selectedIdx = row;
                }
            }
            if (devs.empty()) {
                w.targetDeviceCombo->addItem(i18n::tr("VideoOutputs.VirtualCamUnavailable"), QString());
            } else if (selectedIdx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(selectedIdx);
            } else if (firstEnabledIdx >= 0) {
                w.targetDeviceCombo->setCurrentIndex(firstEnabledIdx);
            }
        }
    }
}

void VideoOutputsDialog::updateSlotEnabledStates(int slotIndex)
{
    if (!cards_.contains(slotIndex)) {
        return;
    }
    SlotCardWidgets &w = cards_[slotIndex];
    const auto srcKind = static_cast<VideoOutputSourceKind>(w.sourceKindCombo->currentData().toInt());
    const auto tgtKind = static_cast<VideoOutputTargetKind>(w.targetKindCombo->currentData().toInt());

    w.sourceItemCombo->setEnabled(srcKind == VideoOutputSourceKind::Input);

    const bool isProgram = (srcKind == VideoOutputSourceKind::Program);
    const bool isVertical = (srcKind == VideoOutputSourceKind::VerticalProgram);
    const bool proOutputs = manager_ && manager_->isTargetKindAllowedByLicense(VideoOutputTargetKind::NetworkSrtNdi);
    const bool allowDsk = isProgram || (isVertical && proOutputs);
    for (int d = 0; d < VideoOutputManager::kDskCount; ++d) {
        QPushButton *btn = w.dskBtns[static_cast<size_t>(d)];
        btn->setEnabled(allowDsk);
        if (isVertical && !proOutputs) {
            const QSignalBlocker bd(btn);
            btn->setChecked(true);
            btn->setToolTip(i18n::tr("License.Gate.VerticalCleanFeed"));
        } else {
            btn->setToolTip(isVertical
                                ? i18n::trFmt("VideoOutputs.VerticalDskToggleTip", d + 1)
                                : i18n::trFmt("VideoOutputs.DskToggleTip", d + 1));
        }
    }
    if (w.overlayBtn) {
        w.overlayBtn->setVisible(isVertical);
        w.overlayBtn->setEnabled(isVertical && proOutputs);
        if (isVertical && !proOutputs) {
            const QSignalBlocker bo(w.overlayBtn);
            w.overlayBtn->setChecked(true);
            w.overlayBtn->setToolTip(i18n::tr("License.Gate.VerticalCleanFeed"));
        } else {
            w.overlayBtn->setToolTip(i18n::tr("Vertical.Rec.OverlayToggleTip"));
        }
    }

    w.audioBusCombo->setEnabled(true);

    w.targetDeviceCombo->setEnabled(tgtKind != VideoOutputTargetKind::Windowed);
    const bool isObsTarget = VideoOutputManager::isObsOutputTarget(tgtKind);
    w.deviceConfigBtn->setEnabled(isObsTarget && !w.targetDeviceCombo->currentData().toString().isEmpty());
    if (tgtKind == VideoOutputTargetKind::NetworkSrtNdi) {
        w.deviceConfigBtn->setToolTip(i18n::tr("VideoOutputs.ConfigNetworkTip"));
    } else if (tgtKind == VideoOutputTargetKind::Hardware) {
        w.deviceConfigBtn->setToolTip(i18n::tr("VideoOutputs.ConfigHardwareTip"));
    } else {
        w.deviceConfigBtn->setToolTip(i18n::tr("VideoOutputs.ConfigVirtualCamTip"));
    }
}

void VideoOutputsDialog::commitSlotFromUi(int slotIndex)
{
    if (syncingUi_ || !manager_ || !cards_.contains(slotIndex)) {
        return;
    }

    const SlotCardWidgets &w = cards_[slotIndex];
    VideoOutputSlotConfig cfg = manager_->slotConfig(slotIndex);

    cfg.label = w.labelEdit->text().trimmed();
    cfg.autoStart = w.autoStartCheck->isChecked();
    cfg.sourceKind = static_cast<VideoOutputSourceKind>(w.sourceKindCombo->currentData().toInt());
    cfg.sourceName = w.sourceItemCombo->currentData().toString();

    uint8_t dskMask = 0;
    for (int d = 0; d < VideoOutputManager::kDskCount; ++d) {
        if (w.dskBtns[static_cast<size_t>(d)]->isChecked()) {
            dskMask |= static_cast<uint8_t>(1u << d);
        }
    }
    cfg.dskMask = dskMask;
    if (w.overlayBtn) {
        cfg.includeVerticalOverlay = w.overlayBtn->isChecked();
    }

    cfg.audioBus = w.audioBusCombo->currentData().toInt();
    cfg.targetKind = static_cast<VideoOutputTargetKind>(w.targetKindCombo->currentData().toInt());

    if (cfg.targetKind == VideoOutputTargetKind::ScreenFullscreen) {
        cfg.screenName = w.targetDeviceCombo->currentData().toString();
    } else if (VideoOutputManager::isObsOutputTarget(cfg.targetKind)) {
        const QString nextOutId = w.targetDeviceCombo->currentData().toString();
        if ((cfg.targetKind == VideoOutputTargetKind::Hardware ||
             cfg.targetKind == VideoOutputTargetKind::NetworkSrtNdi) &&
            cfg.obsOutputId != nextOutId) {
            cfg.obsOutputSettingsJson.clear();
        }
        cfg.obsOutputId = nextOutId;
    }

    updateSlotEnabledStates(slotIndex);
    manager_->updateSlotConfig(slotIndex, cfg);
}

void VideoOutputsDialog::openDevicePropertiesDialog(int slotIndex)
{
    if (!manager_ || !cards_.contains(slotIndex)) {
        return;
    }

    VideoOutputSlotConfig cfg = manager_->slotConfig(slotIndex);
    const SlotCardWidgets &w = cards_[slotIndex];
    const QString outId = w.targetDeviceCombo->currentData().toString();
    const QString outTitle = w.targetDeviceCombo->currentText();
    if (outId.isEmpty()) {
        return;
    }

    if (outId == QLatin1String(VideoOutputManager::kSrtOutputId)) {
        const SrtOutputSettings initialSrt = VideoOutputManager::parseSrtSettings(cfg.obsOutputSettingsJson, slotIndex);
        SrtConfigDialog dlg(manager_->slotDisplayLabel(slotIndex),
                            initialSrt,
                            manager_->availableSrtVideoEncoders(),
                            this);
        if (dlg.exec() == QDialog::Accepted) {
            cfg.obsOutputId = outId;
            cfg.obsOutputSettingsJson = VideoOutputManager::serializeSrtSettings(dlg.resultSettings());
            manager_->updateSlotConfig(slotIndex, cfg);
        }
        return;
    }

    ObsOutputPropsDialog dlg(outId, outTitle, cfg.obsOutputSettingsJson, cfg.label, this);
    if (dlg.exec() == QDialog::Accepted) {
        cfg.obsOutputId = outId;
        cfg.obsOutputSettingsJson = dlg.resultJson();
        manager_->updateSlotConfig(slotIndex, cfg);
    }
}

void VideoOutputsDialog::onRefreshDevices()
{
    syncUiFromManager();
}
