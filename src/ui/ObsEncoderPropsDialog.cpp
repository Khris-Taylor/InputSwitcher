#include "ui/ObsEncoderPropsDialog.hpp"
#include "core/I18n.hpp"
#include "ui/ThemeStyle.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMetaObject>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace i18n = obs_inputswitcher::i18n;

namespace {

constexpr int kMaxEncoderSettingsBytes = 32768;

} // namespace

ObsEncoderPropsDialog::ObsEncoderPropsDialog(const QString &encoderId,
                                             const QString &encoderDisplayName,
                                             const QString &initialSettingsJson,
                                             int baseBitrateKbps,
                                             int baseKeyintSec,
                                             QWidget *parent)
    : QDialog(parent),
      encoderId_(encoderId.trimmed()),
      encoderDisplayName_(encoderDisplayName.trimmed().isEmpty() ? encoderId.trimmed() : encoderDisplayName.trimmed()),
      baseBitrateKbps_(std::clamp(baseBitrateKbps, 500, 50000)),
      baseKeyintSec_(std::clamp(baseKeyintSec, 1, 10))
{
    setWindowTitle(i18n::trFmt("EncoderProps.DialogTitle", encoderDisplayName_));
    ThemeStyle::applyAppIcon(this);
    resize(560, 520);
    setMinimumSize(460, 380);

    initSettings(initialSettingsJson, true);
    const QByteArray idUtf8 = encoderId_.toUtf8();
    props_ = obs_get_encoder_properties(idUtf8.constData());
    if (props_ && settings_) {
        obs_properties_apply_settings(props_, settings_);
    }

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                             ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    root->setSpacing(10);

    auto *subLbl = new QLabel(i18n::trFmt("EncoderProps.Subtitle", encoderDisplayName_), this);
    subLbl->setObjectName(QStringLiteral("DialogSubtitle"));
    subLbl->setWordWrap(true);
    root->addWidget(subLbl);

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

    auto *footerRow = new QHBoxLayout();
    footerRow->setSpacing(8);

    auto *resetBtn = new QPushButton(i18n::tr("EncoderProps.ResetDefaultsBtn"), this);
    resetBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    resetBtn->setCursor(Qt::PointingHandCursor);
    connect(resetBtn, &QPushButton::clicked, this, &ObsEncoderPropsDialog::onResetDefaultsClicked);
    footerRow->addWidget(resetBtn);

    footerRow->addStretch(1);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    footerRow->addWidget(buttons);
    root->addLayout(footerRow);

    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
}

ObsEncoderPropsDialog::~ObsEncoderPropsDialog()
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

void ObsEncoderPropsDialog::initSettings(const QString &initialSettingsJson, bool seedBroadcastBaseline)
{
    if (settings_) {
        obs_data_release(settings_);
        settings_ = nullptr;
    }

    const QByteArray idUtf8 = encoderId_.toUtf8();
    settings_ = obs_encoder_defaults(idUtf8.constData());
    if (!settings_) {
        settings_ = obs_data_create();
    }

    if (seedBroadcastBaseline) {
        obs_data_set_string(settings_, "rate_control", "CBR");
        obs_data_set_int(settings_, "bitrate", baseBitrateKbps_);
        obs_data_set_int(settings_, "keyint_sec", baseKeyintSec_);
        if (encoderId_ == QLatin1String("obs_x264")) {
            obs_data_set_string(settings_, "preset", "veryfast");
            obs_data_set_string(settings_, "tune", "zerolatency");
        }
    }

    const QByteArray jsonUtf8 = initialSettingsJson.trimmed().toUtf8();
    if (!jsonUtf8.isEmpty() && jsonUtf8.size() <= kMaxEncoderSettingsBytes) {
        OBSDataAutoRelease overlay = obs_data_create_from_json(jsonUtf8.constData());
        if (overlay) {
            obs_data_apply(settings_, overlay);
        }
    }
}

QString ObsEncoderPropsDialog::resultJson() const
{
    if (wasResetToDefaults_ || !settings_) {
        return {};
    }
    const char *json = obs_data_get_json(settings_);
    return json ? QString::fromUtf8(json) : QString();
}

int ObsEncoderPropsDialog::resultBitrateKbps(int fallback) const
{
    if (!settings_ ||
        (!obs_data_has_user_value(settings_, "bitrate") &&
         obs_data_get_int(settings_, "bitrate") <= 0)) {
        return std::clamp(fallback, 500, 50000);
    }
    const long long val = obs_data_get_int(settings_, "bitrate");
    return (val >= 500 && val <= 50000) ? static_cast<int>(val) : std::clamp(fallback, 500, 50000);
}

int ObsEncoderPropsDialog::resultKeyintSec(int fallback) const
{
    if (!settings_) {
        return std::clamp(fallback, 1, 10);
    }
    const long long val = obs_data_get_int(settings_, "keyint_sec");
    return (val >= 1 && val <= 10) ? static_cast<int>(val) : std::clamp(fallback, 1, 10);
}

QString ObsEncoderPropsDialog::syncBasicFieldsIntoJson(const QString &json, int bitrateKbps, int keyintSec)
{
    const QByteArray jsonUtf8 = json.trimmed().toUtf8();
    if (jsonUtf8.isEmpty() || jsonUtf8.size() > kMaxEncoderSettingsBytes) {
        return {};
    }
    OBSDataAutoRelease data = obs_data_create_from_json(jsonUtf8.constData());
    if (!data) {
        return {};
    }
    obs_data_set_int(data, "bitrate", std::clamp(bitrateKbps, 500, 50000));
    obs_data_set_int(data, "keyint_sec", std::clamp(keyintSec, 1, 10));
    const char *out = obs_data_get_json(data);
    return out ? QString::fromUtf8(out) : QString();
}

void ObsEncoderPropsDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void ObsEncoderPropsDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    QString qss = ThemeStyle::dialogBaseQss(t);
    qss += QStringLiteral(
        "QGroupBox {"
        "  border: 1px solid %1; border-radius: 6px; margin-top: 8px; padding-top: 10px;"
        "  font-weight: 600; color: %2;"
        "}"
        "QGroupBox::title { subcontrol-origin: margin; left: 8px; padding: 0 4px; }"
    ).arg(t.borderSubtle, t.textPrimary);
    setStyleSheet(qss);
}

void ObsEncoderPropsDialog::onResetDefaultsClicked()
{
    initSettings({}, false);
    if (props_) {
        obs_properties_destroy(props_);
        props_ = nullptr;
    }
    const QByteArray idUtf8 = encoderId_.toUtf8();
    props_ = obs_get_encoder_properties(idUtf8.constData());
    if (props_ && settings_) {
        obs_properties_apply_settings(props_, settings_);
    }
    wasResetToDefaults_ = true;
    rebuildForm();
}

void ObsEncoderPropsDialog::scheduleRebuildForm()
{
    if (rebuildPending_) {
        return;
    }
    rebuildPending_ = true;
    QPointer<ObsEncoderPropsDialog> guard(this);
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

void ObsEncoderPropsDialog::rebuildForm()
{
    if (!formLayout_) {
        return;
    }
    while (formLayout_->rowCount() > 0) {
        formLayout_->removeRow(0);
    }

    if (!props_) {
        auto *lbl = new QLabel(i18n::tr("EncoderProps.NoProperties"), formHost_);
        lbl->setWordWrap(true);
        formLayout_->addRow(lbl);
        return;
    }

    addPropertiesToForm(props_, formLayout_, formHost_);

    if (formLayout_->rowCount() == 0) {
        auto *lbl = new QLabel(i18n::tr("EncoderProps.NoProperties"), formHost_);
        lbl->setWordWrap(true);
        formLayout_->addRow(lbl);
    }
}

void ObsEncoderPropsDialog::addPropertiesToForm(obs_properties_t *props, QFormLayout *form, QWidget *host)
{
    if (!props || !form) {
        return;
    }
    obs_property_t *prop = obs_properties_first(props);
    while (prop) {
        addPropertyRow(prop, form, host);
        obs_property_next(&prop);
    }
}

void ObsEncoderPropsDialog::addPropertyRow(obs_property_t *prop, QFormLayout *form, QWidget *host)
{
    if (!prop || !obs_property_visible(prop) || !settings_) {
        return;
    }

    const char *rawName = obs_property_name(prop);
    const char *rawDesc = obs_property_description(prop);
    const char *rawLongDesc = obs_property_long_description(prop);
    if (!rawName || !*rawName) {
        return;
    }

    const QString key = QString::fromUtf8(rawName);
    const QString desc = (rawDesc && *rawDesc) ? QString::fromUtf8(rawDesc) : key;
    const QString tip = (rawLongDesc && *rawLongDesc) ? QString::fromUtf8(rawLongDesc) : QString();
    const bool enabled = obs_property_enabled(prop);

    switch (obs_property_get_type(prop)) {
    case OBS_PROPERTY_BOOL: {
        auto *chk = new QCheckBox(desc, host);
        chk->setEnabled(enabled);
        chk->setChecked(obs_data_get_bool(settings_, rawName));
        if (!tip.isEmpty()) {
            chk->setToolTip(tip);
        }
        connect(chk, &QCheckBox::toggled, this, [this, prop, key](bool checked) {
            const QByteArray k = key.toUtf8();
            obs_data_set_bool(settings_, k.constData(), checked);
            wasResetToDefaults_ = false;
            if (obs_property_modified(prop, settings_)) {
                scheduleRebuildForm();
            }
        });
        form->addRow(QString(), chk);
        break;
    }

    case OBS_PROPERTY_INT: {
        auto *spin = new QSpinBox(host);
        spin->setEnabled(enabled);
        const int minV = obs_property_int_min(prop);
        const int maxV = std::max(minV, obs_property_int_max(prop));
        spin->setRange(minV, maxV);
        spin->setSingleStep(std::max(1, obs_property_int_step(prop)));
        if (const char *suffix = obs_property_int_suffix(prop); suffix && *suffix) {
            spin->setSuffix(QString::fromUtf8(suffix));
        }
        spin->setValue(std::clamp(static_cast<int>(obs_data_get_int(settings_, rawName)), minV, maxV));
        if (!tip.isEmpty()) {
            spin->setToolTip(tip);
        }
        connect(spin, &QSpinBox::valueChanged, this, [this, prop, key](int val) {
            const QByteArray k = key.toUtf8();
            obs_data_set_int(settings_, k.constData(), val);
            wasResetToDefaults_ = false;
            if (obs_property_modified(prop, settings_)) {
                scheduleRebuildForm();
            }
        });
        form->addRow(desc, spin);
        break;
    }

    case OBS_PROPERTY_FLOAT: {
        auto *dspin = new QDoubleSpinBox(host);
        dspin->setEnabled(enabled);
        const double minV = obs_property_float_min(prop);
        const double maxV = std::max(minV, obs_property_float_max(prop));
        dspin->setRange(minV, maxV);
        dspin->setSingleStep(std::max(0.01, obs_property_float_step(prop)));
        if (const char *suffix = obs_property_float_suffix(prop); suffix && *suffix) {
            dspin->setSuffix(QString::fromUtf8(suffix));
        }
        dspin->setValue(std::clamp(obs_data_get_double(settings_, rawName), minV, maxV));
        if (!tip.isEmpty()) {
            dspin->setToolTip(tip);
        }
        connect(dspin, &QDoubleSpinBox::valueChanged, this, [this, prop, key](double val) {
            const QByteArray k = key.toUtf8();
            obs_data_set_double(settings_, k.constData(), val);
            wasResetToDefaults_ = false;
            if (obs_property_modified(prop, settings_)) {
                scheduleRebuildForm();
            }
        });
        form->addRow(desc, dspin);
        break;
    }

    case OBS_PROPERTY_TEXT: {
        const enum obs_text_type ttype = obs_property_text_type(prop);
        if (ttype == OBS_TEXT_INFO) {
            auto *lbl = new QLabel(desc, host);
            lbl->setWordWrap(true);
            if (!tip.isEmpty()) {
                lbl->setToolTip(tip);
            }
            form->addRow(lbl);
        } else if (ttype == OBS_TEXT_MULTILINE) {
            auto *edit = new QPlainTextEdit(QString::fromUtf8(obs_data_get_string(settings_, rawName)), host);
            edit->setEnabled(enabled);
            edit->setFixedHeight(64);
            if (!tip.isEmpty()) {
                edit->setToolTip(tip);
            }
            connect(edit, &QPlainTextEdit::textChanged, this, [this, prop, key, edit]() {
                const QByteArray k = key.toUtf8();
                obs_data_set_string(settings_, k.constData(), edit->toPlainText().toUtf8().constData());
                wasResetToDefaults_ = false;
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
            form->addRow(desc, edit);
        } else {
            auto *edit = new QLineEdit(QString::fromUtf8(obs_data_get_string(settings_, rawName)), host);
            edit->setEnabled(enabled);
            if (ttype == OBS_TEXT_PASSWORD) {
                edit->setEchoMode(QLineEdit::Password);
            }
            if (!tip.isEmpty()) {
                edit->setToolTip(tip);
            }
            connect(edit, &QLineEdit::textChanged, this, [this, prop, key](const QString &txt) {
                const QByteArray k = key.toUtf8();
                obs_data_set_string(settings_, k.constData(), txt.toUtf8().constData());
                wasResetToDefaults_ = false;
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
            form->addRow(desc, edit);
        }
        break;
    }

    case OBS_PROPERTY_LIST: {
        auto *combo = new QComboBox(host);
        combo->setEnabled(enabled);
        const enum obs_combo_type ctype = obs_property_list_type(prop);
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
                if (std::abs(v - curFloat) < 1e-6) {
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

        const bool isEditable = (ctype == OBS_COMBO_TYPE_EDITABLE && fmt == OBS_COMBO_FORMAT_STRING);
        if (isEditable) {
            combo->setEditable(true);
        }
        if (curIdx >= 0) {
            combo->setCurrentIndex(curIdx);
        } else if (isEditable) {
            combo->setEditText(curStr);
        }
        if (!tip.isEmpty()) {
            combo->setToolTip(tip);
        }

        connect(combo, &QComboBox::currentIndexChanged, this, [this, prop, key, fmt, combo](int idx) {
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
            wasResetToDefaults_ = false;
            if (obs_property_modified(prop, settings_)) {
                scheduleRebuildForm();
            }
        });

        if (isEditable) {
            connect(combo, &QComboBox::editTextChanged, this, [this, prop, key](const QString &txt) {
                const QByteArray k = key.toUtf8();
                obs_data_set_string(settings_, k.constData(), txt.toUtf8().constData());
                wasResetToDefaults_ = false;
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
        }

        form->addRow(desc, combo);
        break;
    }

    case OBS_PROPERTY_GROUP: {
        obs_properties_t *groupContent = obs_property_group_content(prop);
        if (!groupContent) {
            break;
        }
        auto *box = new QGroupBox(desc, host);
        box->setEnabled(enabled);
        if (!tip.isEmpty()) {
            box->setToolTip(tip);
        }
        if (obs_property_group_type(prop) == OBS_GROUP_CHECKABLE) {
            box->setCheckable(true);
            box->setChecked(obs_data_get_bool(settings_, rawName));
            connect(box, &QGroupBox::toggled, this, [this, prop, key](bool checked) {
                const QByteArray k = key.toUtf8();
                obs_data_set_bool(settings_, k.constData(), checked);
                wasResetToDefaults_ = false;
                if (obs_property_modified(prop, settings_)) {
                    scheduleRebuildForm();
                }
            });
        }
        auto *groupForm = new QFormLayout(box);
        groupForm->setContentsMargins(8, 8, 8, 8);
        groupForm->setSpacing(6);
        addPropertiesToForm(groupContent, groupForm, box);
        form->addRow(box);
        break;
    }

    default:
        break;
    }
}
