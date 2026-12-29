#pragma once

#include <QDialog>
#include <QString>

#include <obs.hpp>

class QEvent;
class QFormLayout;
class QWidget;

class ObsEncoderPropsDialog final : public QDialog {
    Q_OBJECT

public:
    ObsEncoderPropsDialog(const QString &encoderId,
                          const QString &encoderDisplayName,
                          const QString &initialSettingsJson,
                          int baseBitrateKbps,
                          int baseKeyintSec,
                          QWidget *parent = nullptr);
    ~ObsEncoderPropsDialog() override;

    QString resultJson() const;
    int resultBitrateKbps(int fallback) const;
    int resultKeyintSec(int fallback) const;

    static QString syncBasicFieldsIntoJson(const QString &json, int bitrateKbps, int keyintSec);

protected:
    void changeEvent(QEvent *event) override;

private:
    void applyTheme();
    void initSettings(const QString &initialSettingsJson, bool seedBroadcastBaseline);
    void scheduleRebuildForm();
    void rebuildForm();
    void addPropertiesToForm(obs_properties_t *props, QFormLayout *form, QWidget *host);
    void addPropertyRow(obs_property_t *prop, QFormLayout *form, QWidget *host);
    void onResetDefaultsClicked();

    QString encoderId_;
    QString encoderDisplayName_;
    int baseBitrateKbps_ = 6000;
    int baseKeyintSec_ = 2;

    obs_properties_t *props_ = nullptr;
    obs_data_t *settings_ = nullptr;

    QWidget *formHost_ = nullptr;
    QFormLayout *formLayout_ = nullptr;

    bool rebuildPending_ = false;
    bool wasResetToDefaults_ = false;
    bool applyingTheme_ = false;
};
