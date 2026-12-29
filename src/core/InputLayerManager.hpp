#pragma once

#include <QObject>
#include <QSize>
#include <QString>

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include <obs.hpp>

struct InputSourceOption {
    QString name;
    QString typeLabel;
    OBSWeakSource weakSource;
};

struct SceneSourceItemInfo {
    int64_t itemId = -1;
    int64_t parentGroupItemId = -1;
    QString name;
    QString typeId;
    int depth = 0;
    bool isGroup = false;
    bool visible = true;
    bool locked = false;
    int layerSlot = 0; // 1..10 if mapped, 0 otherwise
};

struct InputLayerSlotInfo {
    int slotIndex = 0;
    int64_t sceneItemId = -1;
    QString sourceName;
    OBSWeakSource sourceWeak;
    bool visible = true;

    float posX = 0.0f;
    float posY = 0.0f;
    float scaleX = 1.0f;
    float scaleY = 1.0f;
    uint32_t boundsType = OBS_BOUNDS_NONE;
    float boundsW = 1920.0f;
    float boundsH = 1080.0f;
    bool boundsCrop = false;

    int cropLeft = 0;
    int cropTop = 0;
    int cropRight = 0;
    int cropBottom = 0;

    obs_scale_type scaleFilter = OBS_SCALE_DISABLE;
    obs_blending_type blendingMode = OBS_BLEND_NORMAL;
    QString showTransitionId;
    uint32_t showTransitionMs = 300;
    QString hideTransitionId;
    uint32_t hideTransitionMs = 300;

    bool isOccupied() const { return sceneItemId >= 0 && !sourceName.isEmpty(); }
};

enum class LayerSlotPreset {
    FullScreen,
    PipBottomRight,
    PipBottomLeft,
    PipTopRight,
    PipTopLeft,
    SplitLeft,
    SplitRight,
    GridTopLeft,
    GridTopRight,
    GridBottomLeft,
    GridBottomRight,
    ResetTransform,
};

enum class MultiViewTemplate {
    SingleFull,
    PipBottomRight,
    Split2Up,
    Layout3Up,
    Grid4Up,
};

class InputLayerManager : public QObject {
    Q_OBJECT

public:
    static constexpr int kLayerSlotCount = 10;

    explicit InputLayerManager(const OBSWeakSource &inputSceneWeak,
                               QObject *parent = nullptr,
                               bool connectSignals = true);
    ~InputLayerManager() override;

    QString inputName() const;
    OBSWeakSource inputSceneWeak() const { return inputSceneWeak_; }
    static QSize canvasResolution();

    void refreshFromScene();
    const std::array<InputLayerSlotInfo, kLayerSlotCount> &slotsInfo() const { return slots_; }
    std::vector<InputSourceOption> availableSources() const;

    bool setSlotSource(int slotIndex, const QString &sourceName);
    bool setSlotVisible(int slotIndex, bool visible);
    bool swapSlots(int slotA, int slotB);
    bool setSlotTransform(int slotIndex,
                          float posX,
                          float posY,
                          float widthPx,
                          float heightPx,
                          bool cropToBounds);
    bool setSlotCrop(int slotIndex, int left, int top, int right, int bottom);
    bool setSlotScaleFilter(int slotIndex, obs_scale_type filter);
    bool setSlotBlendingMode(int slotIndex, obs_blending_type mode);
    bool setSlotVisibilityTransition(int slotIndex, bool show, const QString &transitionId, uint32_t durationMs);
    bool applySlotPreset(int slotIndex, LayerSlotPreset preset);
    bool applyMultiViewTemplate(MultiViewTemplate tmpl);
    void openNativeTransformDialog(int slotIndex);

    std::vector<SceneSourceItemInfo> allSceneSources() const;
    bool setSceneItemVisibleById(int64_t parentGroupItemId, int64_t itemId, bool visible);
    bool setSceneItemLockedById(int64_t parentGroupItemId, int64_t itemId, bool locked);
    void openSceneItemPropertiesById(int64_t parentGroupItemId, int64_t itemId);
    void openSceneItemFiltersById(int64_t parentGroupItemId, int64_t itemId);

signals:
    void layersChanged();

private:
    bool resolveSceneAndItem(int slotIndex,
                             OBSSource &outSceneSrc,
                             obs_scene_t *&outScene,
                             obs_sceneitem_t *&outItem) const;
    void saveSlotMapping(obs_source_t *sceneSrc) const;
    void loadSlotMapping(obs_source_t *sceneSrc, std::array<int64_t, kLayerSlotCount> &outIds) const;
    void syncSceneZOrder(obs_scene_t *scene);
    void applyRectTransform(obs_sceneitem_t *item,
                            float x,
                            float y,
                            float w,
                            float h,
                            bool cropToBounds);
    static void readSlotGeometry(obs_sceneitem_t *item, const QSize &canvas, InputLayerSlotInfo &slot);
    static void onSceneSignal(void *data, calldata_t *cd);
    void connectSceneSignals();

    OBSWeakSource inputSceneWeak_;
    std::array<InputLayerSlotInfo, kLayerSlotCount> slots_{};
    std::vector<OBSSignal> sceneSignals_;
    std::atomic<bool> updatingScene_{false};
    std::atomic<bool> refreshPending_{false};
};
