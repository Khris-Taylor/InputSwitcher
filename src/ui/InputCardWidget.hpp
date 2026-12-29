#pragma once

#include "core/InputManager.hpp"

#include <QFrame>
#include <QPoint>
#include <QString>

#include <array>
#include <vector>

class AudioVuMeterWidget;
class QContextMenuEvent;
class QEvent;
class QLabel;
class QMouseEvent;
class QPushButton;
class QSlider;
class MediaController;
class PlaylistController;
class SourcePreviewWidget;

class InputCardWidget : public QFrame {
    Q_OBJECT

public:
    enum class TallyState {
        None,
        Preview,
        Program
    };

    static constexpr int kCardWidth = 238;
    static constexpr int kCollapsedCardWidth = 56;
    static constexpr int kCardHeight = 250;
    static constexpr int kMinZoomPct = 70;
    static constexpr int kMaxZoomPct = 160;

    static int scaledCardWidth(double scale);
    static int scaledCollapsedWidth(double scale);
    static int scaledPreviewHeight(double scale);
    static int scaledCardHeight(double scale);

    explicit InputCardWidget(const InputEntry &entry,
                             std::vector<InputCategoryInfo> availableCategories,
                             PlaylistController *playlistController = nullptr,
                             QWidget *parent = nullptr);
    ~InputCardWidget() override = default;

    int index() const { return entry_.index; }
    int currentWidth() const { return collapsed_ ? scaledCollapsedWidth(scaleFactor_) : scaledCardWidth(scaleFactor_); }
    int currentHeight() const { return scaledCardHeight(scaleFactor_); }
    double scaleFactor() const { return scaleFactor_; }
    void setScaleFactor(double scale);
    bool isCollapsed() const { return collapsed_; }
    QString name() const { return entry_.name; }
    const QString &categoryId() const { return entry_.categoryId; }
    const OBSWeakSource &weakSource() const { return entry_.weakSource; }
    TallyState tallyState() const { return tallyState_; }

    void setAvailableCategories(std::vector<InputCategoryInfo> availableCategories);
    void updateEntry(const InputEntry &entry, std::vector<InputCategoryInfo> availableCategories);
    void setViewportVisible(bool visible);
    bool isPlaylistCard() const { return entry_.isPlaylist; }
    void setTallyState(TallyState state);
    void setAfvState(bool enabled);
    void setCollapsed(bool collapsed);
    void setDskSlotState(int slot,
                         bool assignedHere,
                         bool onAirHere,
                         const QString &assignedElsewhereName = QString(),
                         bool proLocked = false);
    void setTriggerCount(int activeCount, int exhaustedCount, bool inputEnabled = true);

signals:
    void previewRequested(const OBSWeakSource &weakSource);
    void cutRequested(const OBSWeakSource &weakSource);
    void dskAssignRequested(int slot, const OBSWeakSource &weakSource);
    void afvToggleRequested(const OBSWeakSource &weakSource, bool enabled);
    void collapseToggleRequested(const OBSWeakSource &weakSource, bool collapsed);
    void tagColorChangeRequested(const OBSWeakSource &weakSource, const QString &colorHex);
    void duplicateInputRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void virtualInputRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void dragStarted(InputCardWidget *card);
    void dragMoved(InputCardWidget *card, const QPoint &globalPos);
    void dragFinished(InputCardWidget *card, const QPoint &globalPos);

    void propertiesRequested(const OBSWeakSource &weakSource);
    void playlistEditorRequested(const OBSWeakSource &weakSource);
    void filtersRequested(const OBSWeakSource &weakSource);
    void copyFiltersRequested(const OBSWeakSource &weakSource);
    void pasteFiltersRequested(const OBSWeakSource &weakSource);
    void transformRequested(const OBSWeakSource &weakSource);
    void layersRequested(const OBSWeakSource &weakSource);
    void triggersRequested(const OBSWeakSource &weakSource, const QString &inputName);
    void interactionRequested(const OBSWeakSource &weakSource);
    void refreshBrowserRequested(const OBSWeakSource &weakSource);
    void screenshotRequested(const OBSWeakSource &weakSource);
    void projectorRequested(const OBSWeakSource &weakSource);
    void renameRequested(const OBSWeakSource &weakSource, const QString &currentName);
    void categoryChangeRequested(const OBSWeakSource &weakSource, const QString &categoryId);
    void removeRequested(const OBSWeakSource &weakSource, const QString &currentName);

protected:
    void changeEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;

private:
    void setupUi();
    void setupCollapsedUi();
    void applyThemeStyle();
    void applyTallyStyle();
    void applyCollapseGeometry();
    void applyScaleGeometry();
    void syncVuMeterVisibility();
    void updateElidedLabels();
    bool isPlaylistMode() const { return entry_.isPlaylist && playlistController_ != nullptr; }
    void syncPlaylistUi();
    void updatePlaylistProgressUi(qint64 currentMs, qint64 durationMs, bool playing);
    void updateMediaControlsState();
    void updateProgressUi(qint64 currentMs, qint64 durationMs);
    void updateAudioUi(bool hasAudio, bool muted, int volumePercent);
    void showActionMenu(const QPoint &globalPos);
    static QString formatCountdown(qint64 currentMs, qint64 durationMs);
    static QString shortCategoryTag(const QString &categoryId,
                                    const QString &categoryName,
                                    bool isVirtual,
                                    bool isPlaylist = false);

    InputEntry entry_;
    std::vector<InputCategoryInfo> availableCategories_;
    TallyState tallyState_ = TallyState::None;
    bool afvEnabled_ = false;
    bool collapsed_ = false;
    bool hasAudio_ = false;
    bool isMuted_ = false;
    bool viewportVisible_ = true;
    bool applyingTheme_ = false;
    double scaleFactor_ = 1.0;
    QString rawPlaylistItemText_;

    MediaController *mediaController_ = nullptr;
    PlaylistController *playlistController_ = nullptr;

    QWidget *expandedWidget_ = nullptr;
    QWidget *collapsedWidget_ = nullptr;

    QLabel *indexLabel_ = nullptr;
    QLabel *nameLabel_ = nullptr;
    QLabel *tallyBadge_ = nullptr;
    QPushButton *triggersBadgeBtn_ = nullptr;
    QPushButton *collapseBtn_ = nullptr;
    QFrame *previewPlaceholder_ = nullptr;
    SourcePreviewWidget *previewWidget_ = nullptr;
    AudioVuMeterWidget *vuMeter_ = nullptr;

    QPushButton *prevItemButton_ = nullptr;
    QPushButton *playPauseButton_ = nullptr;
    QPushButton *restartButton_ = nullptr;
    QPushButton *nextItemButton_ = nullptr;
    QPushButton *loopButton_ = nullptr;
    QLabel *playlistItemLabel_ = nullptr;
    QSlider *mediaSlider_ = nullptr;
    QLabel *mediaTimeLabel_ = nullptr;

    QPushButton *cutButton_ = nullptr;
    QPushButton *muteButton_ = nullptr;
    QPushButton *afvButton_ = nullptr;
    QSlider *volumeSlider_ = nullptr;
    std::array<QPushButton *, 4> dskButtons_{};

    QPushButton *propertiesBtn_ = nullptr;
    QPushButton *filtersBtn_ = nullptr;
    QPushButton *transformBtn_ = nullptr;
    QPushButton *layersBtn_ = nullptr;
    QPushButton *interactBtn_ = nullptr;
    QLabel *categoryTagLabel_ = nullptr;
    QPushButton *moreBtn_ = nullptr;

    // Controles do modo colapsado (coluna vertical compacta)
    QLabel *collapsedIndexLabel_ = nullptr;
    QPushButton *expandBtn_ = nullptr;
    QLabel *collapsedNameLabel_ = nullptr;
    QLabel *collapsedTallyBadge_ = nullptr;
    QSlider *collapsedVolumeSlider_ = nullptr;
    AudioVuMeterWidget *collapsedVuMeter_ = nullptr;
    QPushButton *collapsedCutBtn_ = nullptr;
    QPushButton *collapsedMuteBtn_ = nullptr;
    QPushButton *collapsedAfvBtn_ = nullptr;
    QPushButton *collapsedPropsBtn_ = nullptr;
    QPushButton *collapsedMoreBtn_ = nullptr;

    bool leftPressed_ = false;
    bool dragging_ = false;
    QPoint dragStartGlobalPos_;
    bool isSeekingMedia_ = false;
    qint64 cachedDurationMs_ = 0;
};
