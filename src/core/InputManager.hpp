#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>

#include <obs.hpp>
#include <obs-frontend-api.h>

#include <atomic>
#include <vector>

class PlaylistController;
class QTimer;

struct InputCategoryInfo {
    QString id;
    QString name;
    bool builtin = true;
};

struct InputEntry {
    int index = 0;
    QString name;
    OBSWeakSource weakSource;
    QString categoryId = QStringLiteral("graphics");
    QString categoryName;
    QString primarySourceTypeId;
    bool hasPrimarySource = false;
    bool hasVideo = false;
    bool hasAudio = false;
    bool supportsInteraction = false;
    QString tagColor;
    bool collapsed = false;
    bool isVirtualInput = false;
    QString virtualSourceName;
    bool isPlaylist = false;
    int playlistCurrentPos = 0;
    int playlistTotalCount = 0;
    int playlistEnabledCount = 0;
    QString playlistCurrentTitle;
};

class InputManager : public QObject {
    Q_OBJECT

public:
    static constexpr const char *kPlaylistSourceTypeId = "__playlist__";
    static constexpr const char *kCatAll = "all";
    static constexpr const char *kCatCamera = "camera";
    static constexpr const char *kCatMedia = "media";
    static constexpr const char *kCatGraphics = "graphics";
    static constexpr const char *kCatAudio = "audio";

    static void registerEarlySaveCallback();
    static void unregisterEarlySaveCallback();

    explicit InputManager(QObject *parent = nullptr);
    ~InputManager() override;

    std::vector<InputCategoryInfo> categories() const;
    QString categoryDisplayName(const QString &categoryId) const;
    static QString classifySourceType(const QString &typeId, uint32_t outputFlags);

    QString addCustomCategory(const QString &name);
    bool renameCustomCategory(const QString &categoryId, const QString &newName);
    bool removeCustomCategory(const QString &categoryId);

    QString createInput(const QString &sourceTypeId,
                        const QString &requestedName,
                        const QString &preferredCategoryId = QString(),
                        bool openProperties = true);
    QString createVirtualInput(const OBSWeakSource &sourceWeak,
                               const QString &requestedName = QString());
    QString duplicateInput(const OBSWeakSource &sourceWeak,
                           const QString &requestedName = QString());

    bool renameInput(const OBSWeakSource &weakSource, const QString &newName);
    bool removeInput(const OBSWeakSource &weakSource, QString *errorOut = nullptr);
    void setInputCategory(const OBSWeakSource &weakSource, const QString &categoryId);
    void setInputTagColor(const OBSWeakSource &weakSource, const QString &colorHex);
    void setInputCollapsed(const OBSWeakSource &weakSource, bool collapsed);
    void moveInputOrder(const OBSWeakSource &draggedWeak,
                        const OBSWeakSource &targetWeak,
                        bool insertAfter);

    void openInputProperties(const OBSWeakSource &weakSource);
    void openInputFilters(const OBSWeakSource &weakSource);
    bool copyInputFilters(const OBSWeakSource &weakSource);
    bool pasteInputFilters(const OBSWeakSource &weakSource);
    void openInputInteraction(const OBSWeakSource &weakSource);
    void openInputTransform(const OBSWeakSource &weakSource);
    void takeInputScreenshot(const OBSWeakSource &weakSource);
    void refreshBrowserInput(const OBSWeakSource &weakSource);
    void openInputProjector(const OBSWeakSource &weakSource);
    PlaylistController *playlistController() const { return playlistController_; }
    const std::vector<InputEntry> &cachedEntries() const { return cachedEntries_; }

public slots:
    void refreshInputs();
    void refreshTally();
    void clearInputs();

    void sendToPreview(const OBSWeakSource &weakSource);
    void cutToProgram(const OBSWeakSource &weakSource);

signals:
    void inputsChanged(const std::vector<InputEntry> &entries);
    void tallyChanged(const OBSWeakSource &programWeak, const OBSWeakSource &previewWeak);
    void categoriesChanged();
    void openPlaylistEditorRequested(const OBSWeakSource &weakSource);

private slots:
    void restorePreviousTransition();
    void onSceneCollectionChanged();

private:
    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);
    static void onSourceRenamed(void *privateData, calldata_t *cd);
    static void onEarlySaveCallback(obs_data_t *saveData, bool saving, void *privateData);

    void buildSaveRootObsData(obs_data_t *rootObj) const;
    void applyLoadedRootData(obs_data_t *root);
    void saveStateToSettings() const;
    void scheduleSaveState();
    void flushPendingSave();
    void scheduleRefreshInputs();
    void scheduleRefreshTally();
    bool loadStateFromSettings();
    static QString currentCollectionStorageKey();

    static QString makeUniqueName(const QString &baseName);
    bool isValidCategoryId(const QString &categoryId) const;
    void loadCustomCategories();
    void saveCustomCategories() const;
    InputEntry buildEntry(int index, obs_source_t *sceneSource) const;
    OBSSource resolveFilterTargetSource(const OBSWeakSource &weakSource) const;

    OBSWeakSource savedTransitionBeforeCut_;
    bool restoreTransitionAfterCut_ = false;
    OBSSignal renameSignal_;
    std::vector<InputCategoryInfo> customCategories_;
    QHash<QString, QString> categoryOverrides_;
    QStringList inputOrder_;
    QHash<QString, QString> tagColors_;
    QSet<QString> collapsedInputs_;
    QHash<QString, QString> virtualInputOrigins_;
    PlaylistController *playlistController_ = nullptr;
    QTimer *saveDebounceTimer_ = nullptr;
    bool savePending_ = false;
    std::vector<InputEntry> cachedEntries_;
    bool loadedFromObsDataThisCollection_ = false;
    std::atomic<bool> refreshInputsPending_{false};
    std::atomic<bool> refreshTallyPending_{false};
    std::atomic<bool> shutDown_{false};
};
