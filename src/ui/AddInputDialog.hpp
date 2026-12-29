#pragma once

#include "core/InputManager.hpp"

#include <QDialog>
#include <QString>

#include <vector>

class QCheckBox;
class QComboBox;
class QEvent;
class QLineEdit;
class QListWidget;
class QPushButton;

class AddInputDialog : public QDialog {
    Q_OBJECT

public:
    explicit AddInputDialog(const std::vector<InputCategoryInfo> &categories,
                            QWidget *parent = nullptr);
    ~AddInputDialog() override = default;

    QString selectedSourceTypeId() const { return selectedTypeId_; }
    QString inputName() const;
    QString selectedCategoryId() const;
    bool openPropertiesOnCreate() const;

protected:
    void changeEvent(QEvent *event) override;

private slots:
    void onGroupChanged();
    void onSourceSelectionChanged();
    void onSearchTextChanged(const QString &text);

private:
    enum class SourceGroup {
        All = 0,
        CameraCapture,
        VideoMedia,
        BrowserWeb,
        ImageColor,
        TextGraphics,
        AudioMic,
        EmptyComposite
    };

    struct AvailableSourceType {
        QString typeId;
        QString unversionedId;
        QString displayName;
        uint32_t outputFlags = 0;
        SourceGroup group = SourceGroup::ImageColor;
        QString defaultCategoryId;
    };

    void setupUi(const std::vector<InputCategoryInfo> &categories);
    void applyTheme();
    void discoverObsInputTypes();
    void rebuildSourceList();
    static SourceGroup classifyGroup(const QString &typeId, const QString &unversionedId, uint32_t flags);

    QListWidget *groupList_ = nullptr;
    QLineEdit *searchEdit_ = nullptr;
    QListWidget *sourceList_ = nullptr;
    QLineEdit *nameEdit_ = nullptr;
    QComboBox *categoryCombo_ = nullptr;
    QCheckBox *openPropsCheck_ = nullptr;
    QPushButton *okButton_ = nullptr;

    std::vector<AvailableSourceType> discoveredTypes_;
    QString selectedTypeId_;
    bool userEditedName_ = false;
    bool settingNameProgrammatically_ = false;
    bool applyingTheme_ = false;
};
