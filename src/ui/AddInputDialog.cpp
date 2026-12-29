#include "ui/AddInputDialog.hpp"
#include "core/I18n.hpp"
#include "ui/ThemeStyle.hpp"

#include <obs.h>

#include <QCheckBox>
#include <QComboBox>
#include <QEvent>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>

namespace {

namespace i18n = obs_inputswitcher::i18n;

constexpr const char *kEmptySceneId = "__empty_scene__";

QString describeSourceFlags(const QString &typeId, uint32_t flags)
{
    if (typeId == QLatin1String(kEmptySceneId)) {
        return i18n::tr("AddInput.EmptySceneDesc");
    }
    if (typeId == QLatin1String(InputManager::kPlaylistSourceTypeId)) {
        return i18n::tr("AddInput.PlaylistDesc");
    }

    QStringList tags;
    if ((flags & OBS_SOURCE_VIDEO) != 0) {
        tags << i18n::tr("Common.Video");
    }
    if ((flags & OBS_SOURCE_AUDIO) != 0) {
        tags << i18n::tr("Common.Audio");
    }
    if ((flags & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0) {
        tags << i18n::tr("Common.Media");
    }
    if ((flags & OBS_SOURCE_INTERACTION) != 0) {
        tags << i18n::tr("Common.Interactive");
    }
    tags << typeId;
    return tags.join(QStringLiteral(" • "));
}

} // namespace

AddInputDialog::AddInputDialog(const std::vector<InputCategoryInfo> &categories, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(i18n::tr("AddInput.WindowTitle"));
    ThemeStyle::applyAppIcon(this);
    resize(680, 440);
    setModal(true);

    setupUi(categories);
    applyTheme();
    ThemeStyle::connectThemeChanged(this, [this]() { applyTheme(); });
    discoverObsInputTypes();

    if (groupList_->count() > 0) {
        groupList_->setCurrentRow(0);
    }
}

void AddInputDialog::changeEvent(QEvent *event)
{
    QDialog::changeEvent(event);
    if (!applyingTheme_ && event &&
        (event->type() == QEvent::PaletteChange ||
         event->type() == QEvent::ApplicationPaletteChange ||
         event->type() == QEvent::StyleChange)) {
        applyTheme();
    }
}

void AddInputDialog::applyTheme()
{
    if (applyingTheme_) {
        return;
    }
    const ThemeStyle::ScopedGuard guard(applyingTheme_);
    const ThemeStyle::Tokens t = ThemeStyle::tokens();
    setStyleSheet(ThemeStyle::dialogBaseQss(t));
}

void AddInputDialog::setupUi(const std::vector<InputCategoryInfo> &categories)
{
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin,
                                   ThemeStyle::kDialogMargin, ThemeStyle::kDialogMargin);
    mainLayout->setSpacing(10);

    auto *splitLayout = new QHBoxLayout();
    splitLayout->setSpacing(10);

    // Left panel: high-level source groups
    auto *leftLayout = new QVBoxLayout();
    leftLayout->setSpacing(6);
    auto *groupHeader = new QLabel(i18n::tr("AddInput.InputTypesHeader"), this);
    groupHeader->setObjectName(QStringLiteral("SectionTitle"));
    leftLayout->addWidget(groupHeader);

    groupList_ = new QListWidget(this);
    groupList_->setFixedWidth(185);

    auto addGroupItem = [this](const QString &label, SourceGroup grp) {
        auto *item = new QListWidgetItem(label, groupList_);
        item->setData(Qt::UserRole, static_cast<int>(grp));
    };

    addGroupItem(i18n::tr("AddInput.Group.All"), SourceGroup::All);
    addGroupItem(i18n::tr("AddInput.Group.CameraCapture"), SourceGroup::CameraCapture);
    addGroupItem(i18n::tr("AddInput.Group.VideoMedia"), SourceGroup::VideoMedia);
    addGroupItem(i18n::tr("AddInput.Group.BrowserWeb"), SourceGroup::BrowserWeb);
    addGroupItem(i18n::tr("AddInput.Group.ImageColor"), SourceGroup::ImageColor);
    addGroupItem(i18n::tr("AddInput.Group.TextGraphics"), SourceGroup::TextGraphics);
    addGroupItem(i18n::tr("AddInput.Group.AudioMic"), SourceGroup::AudioMic);
    addGroupItem(i18n::tr("AddInput.Group.CompositeScene"), SourceGroup::EmptyComposite);

    connect(groupList_, &QListWidget::currentRowChanged, this, &AddInputDialog::onGroupChanged);
    leftLayout->addWidget(groupList_, 1);
    splitLayout->addLayout(leftLayout);

    // Right panel: search + OBS discovered sources
    auto *rightLayout = new QVBoxLayout();
    rightLayout->setSpacing(6);

    searchEdit_ = new QLineEdit(this);
    searchEdit_->setPlaceholderText(i18n::tr("AddInput.FilterPlaceholder"));
    searchEdit_->setClearButtonEnabled(true);
    connect(searchEdit_, &QLineEdit::textChanged, this, &AddInputDialog::onSearchTextChanged);
    rightLayout->addWidget(searchEdit_);

    sourceList_ = new QListWidget(this);
    connect(sourceList_, &QListWidget::currentRowChanged, this, &AddInputDialog::onSourceSelectionChanged);
    connect(sourceList_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem *) {
        if (okButton_->isEnabled()) {
            accept();
        }
    });
    rightLayout->addWidget(sourceList_, 1);

    splitLayout->addLayout(rightLayout, 1);
    mainLayout->addLayout(splitLayout, 1);

    // Form fields at bottom
    auto *formLayout = new QFormLayout();
    formLayout->setSpacing(8);

    nameEdit_ = new QLineEdit(this);
    nameEdit_->setPlaceholderText(i18n::tr("AddInput.NamePlaceholder"));
    connect(nameEdit_, &QLineEdit::textEdited, this, [this](const QString &txt) {
        if (!settingNameProgrammatically_) {
            userEditedName_ = !txt.trimmed().isEmpty();
        }
    });
    formLayout->addRow(i18n::tr("AddInput.NameLabel"), nameEdit_);

    auto *optionsRow = new QHBoxLayout();
    optionsRow->setSpacing(12);

    categoryCombo_ = new QComboBox(this);
    categoryCombo_->addItem(i18n::tr("AddInput.CategoryAuto"), QString());
    for (const InputCategoryInfo &cat : categories) {
        categoryCombo_->addItem(cat.name, cat.id);
    }
    optionsRow->addWidget(categoryCombo_, 1);

    openPropsCheck_ = new QCheckBox(i18n::tr("AddInput.OpenSourceSettings"), this);
    openPropsCheck_->setChecked(true);
    optionsRow->addWidget(openPropsCheck_);

    formLayout->addRow(i18n::tr("AddInput.CategoryLabel"), optionsRow);
    mainLayout->addLayout(formLayout);

    // Dialog buttons
    auto *btnLayout = new QHBoxLayout();
    btnLayout->addStretch(1);

    auto *cancelBtn = new QPushButton(i18n::tr("Common.Cancel"), this);
    cancelBtn->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    cancelBtn->setCursor(Qt::PointingHandCursor);
    connect(cancelBtn, &QPushButton::clicked, this, &QDialog::reject);
    btnLayout->addWidget(cancelBtn);

    okButton_ = new QPushButton(i18n::tr("AddInput.AddButton"), this);
    okButton_->setObjectName(QStringLiteral("PrimaryButton"));
    okButton_->setFixedHeight(ThemeStyle::kBtnHeightDefault);
    okButton_->setCursor(Qt::PointingHandCursor);
    okButton_->setDefault(true);
    okButton_->setEnabled(false);
    connect(okButton_, &QPushButton::clicked, this, &QDialog::accept);
    btnLayout->addWidget(okButton_);

    mainLayout->addLayout(btnLayout);
}

AddInputDialog::SourceGroup AddInputDialog::classifyGroup(const QString &typeId,
                                                          const QString &unversionedId,
                                                          uint32_t flags)
{
    const QString id = unversionedId.isEmpty() ? typeId : unversionedId;

    if (id.contains(QStringLiteral("browser"))) {
        return SourceGroup::BrowserWeb;
    }
    if (id.contains(QStringLiteral("text"))) {
        return SourceGroup::TextGraphics;
    }
    if (id.contains(QStringLiteral("image")) ||
        id.contains(QStringLiteral("slideshow")) ||
        id.contains(QStringLiteral("color_source"))) {
        return SourceGroup::ImageColor;
    }
    if ((flags & OBS_SOURCE_CONTROLLABLE_MEDIA) != 0 ||
        id.contains(QStringLiteral("ffmpeg_source")) ||
        id.contains(QStringLiteral("vlc_source"))) {
        return SourceGroup::VideoMedia;
    }
    if (id.contains(QStringLiteral("v4l2")) ||
        id.contains(QStringLiteral("dshow")) ||
        id.contains(QStringLiteral("av_capture")) ||
        id.contains(QStringLiteral("decklink")) ||
        id.contains(QStringLiteral("ndi")) ||
        id.contains(QStringLiteral("pipewire")) ||
        id.contains(QStringLiteral("xshm")) ||
        id.contains(QStringLiteral("xcomposite")) ||
        id.contains(QStringLiteral("monitor_capture")) ||
        id.contains(QStringLiteral("window_capture")) ||
        id.contains(QStringLiteral("game_capture")) ||
        id.contains(QStringLiteral("screen_capture"))) {
        return SourceGroup::CameraCapture;
    }
    if ((flags & OBS_SOURCE_AUDIO) != 0 && (flags & OBS_SOURCE_VIDEO) == 0) {
        return SourceGroup::AudioMic;
    }
    if ((flags & OBS_SOURCE_VIDEO) != 0) {
        return SourceGroup::ImageColor;
    }
    return SourceGroup::AudioMic;
}

void AddInputDialog::discoverObsInputTypes()
{
    discoveredTypes_.clear();

    size_t idx = 0;
    const char *rawId = nullptr;
    const char *rawUnversionedId = nullptr;

    while (obs_enum_input_types2(idx++, &rawId, &rawUnversionedId)) {
        if (!rawId) {
            continue;
        }
        const uint32_t flags = obs_get_source_output_flags(rawId);
        if ((flags & OBS_SOURCE_DEPRECATED) != 0 ||
            (flags & OBS_SOURCE_CAP_DISABLED) != 0) {
            continue;
        }

        const char *rawDisplay = obs_source_get_display_name(rawId);
        const QString typeId = QString::fromUtf8(rawId);
        const QString unversionedId = rawUnversionedId ? QString::fromUtf8(rawUnversionedId) : typeId;
        const QString displayName = rawDisplay ? QString::fromUtf8(rawDisplay) : typeId;

        AvailableSourceType entry;
        entry.typeId = typeId;
        entry.unversionedId = unversionedId;
        entry.displayName = displayName;
        entry.outputFlags = flags;
        entry.group = classifyGroup(typeId, unversionedId, flags);
        entry.defaultCategoryId = InputManager::classifySourceType(typeId, flags);
        discoveredTypes_.push_back(std::move(entry));
    }

    std::sort(discoveredTypes_.begin(), discoveredTypes_.end(),
              [](const AvailableSourceType &a, const AvailableSourceType &b) {
                  return a.displayName.localeAwareCompare(b.displayName) < 0;
              });

    AvailableSourceType playlistEntry;
    playlistEntry.typeId = QLatin1String(InputManager::kPlaylistSourceTypeId);
    playlistEntry.unversionedId = QLatin1String(InputManager::kPlaylistSourceTypeId);
    playlistEntry.displayName = i18n::tr("AddInput.PlaylistItemTitle");
    playlistEntry.outputFlags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CONTROLLABLE_MEDIA;
    playlistEntry.group = SourceGroup::VideoMedia;
    playlistEntry.defaultCategoryId = QString::fromLatin1(InputManager::kCatMedia);
    discoveredTypes_.insert(discoveredTypes_.begin(), std::move(playlistEntry));

    AvailableSourceType compositeEntry;
    compositeEntry.typeId = QLatin1String(kEmptySceneId);
    compositeEntry.unversionedId = QLatin1String(kEmptySceneId);
    compositeEntry.displayName = i18n::tr("AddInput.CompositeItemTitle");
    compositeEntry.outputFlags = OBS_SOURCE_VIDEO;
    compositeEntry.group = SourceGroup::EmptyComposite;
    compositeEntry.defaultCategoryId = QString::fromLatin1(InputManager::kCatGraphics);
    discoveredTypes_.push_back(std::move(compositeEntry));
}

void AddInputDialog::rebuildSourceList()
{
    sourceList_->clear();

    QListWidgetItem *groupItem = groupList_->currentItem();
    const auto activeGroup = groupItem
        ? static_cast<SourceGroup>(groupItem->data(Qt::UserRole).toInt())
        : SourceGroup::All;

    const QString query = searchEdit_->text().trimmed();

    for (size_t i = 0; i < discoveredTypes_.size(); ++i) {
        const AvailableSourceType &src = discoveredTypes_[i];

        if (activeGroup != SourceGroup::All && src.group != activeGroup) {
            continue;
        }
        if (!query.isEmpty() &&
            !src.displayName.contains(query, Qt::CaseInsensitive) &&
            !src.typeId.contains(query, Qt::CaseInsensitive)) {
            continue;
        }

        auto *item = new QListWidgetItem(src.displayName, sourceList_);
        item->setData(Qt::UserRole, static_cast<qulonglong>(i));
        item->setToolTip(describeSourceFlags(src.typeId, src.outputFlags));
    }

    if (sourceList_->count() > 0) {
        sourceList_->setCurrentRow(0);
    } else {
        onSourceSelectionChanged();
    }
}

void AddInputDialog::onGroupChanged()
{
    rebuildSourceList();
}

void AddInputDialog::onSearchTextChanged(const QString &)
{
    rebuildSourceList();
}

void AddInputDialog::onSourceSelectionChanged()
{
    QListWidgetItem *item = sourceList_->currentItem();
    if (!item) {
        selectedTypeId_.clear();
        okButton_->setEnabled(false);
        return;
    }

    const size_t idx = static_cast<size_t>(item->data(Qt::UserRole).toULongLong());
    if (idx >= discoveredTypes_.size()) {
        selectedTypeId_.clear();
        okButton_->setEnabled(false);
        return;
    }

    const AvailableSourceType &src = discoveredTypes_[idx];
    selectedTypeId_ = src.typeId;
    okButton_->setEnabled(true);

    const bool isEmpty = (src.typeId == QLatin1String(kEmptySceneId));
    const bool isPlaylist = (src.typeId == QLatin1String(InputManager::kPlaylistSourceTypeId));
    openPropsCheck_->setEnabled(!isEmpty);
    if (isEmpty) {
        openPropsCheck_->setChecked(false);
        openPropsCheck_->setText(i18n::tr("AddInput.OpenSourceSettings"));
    } else if (isPlaylist) {
        openPropsCheck_->setChecked(true);
        openPropsCheck_->setText(i18n::tr("AddInput.OpenPlaylistEditor"));
    } else {
        openPropsCheck_->setText(i18n::tr("AddInput.OpenSourceSettings"));
    }

    if (!userEditedName_) {
        settingNameProgrammatically_ = true;
        nameEdit_->setText(isPlaylist ? i18n::tr("Common.Playlist") : src.displayName);
        settingNameProgrammatically_ = false;
    }
}

QString AddInputDialog::inputName() const
{
    return nameEdit_ ? nameEdit_->text().trimmed() : QString();
}

QString AddInputDialog::selectedCategoryId() const
{
    if (!categoryCombo_) {
        return {};
    }
    return categoryCombo_->currentData().toString();
}

bool AddInputDialog::openPropertiesOnCreate() const
{
    return openPropsCheck_ && openPropsCheck_->isEnabled() && openPropsCheck_->isChecked();
}
