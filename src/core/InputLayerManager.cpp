#include "core/InputLayerManager.hpp"
#include "core/I18n.hpp"
#include "core/ObsCompat.hpp"
#include "core/SafeCallback.hpp"
#include "core/Validation.hpp"

#include <obs-frontend-api.h>

#include <QMetaObject>
#include <QPointer>
#include <QSet>

#include <algorithm>
#include <cmath>

namespace {

struct ScopedBoolGuard {
    std::atomic<bool> &flag;
    explicit ScopedBoolGuard(std::atomic<bool> &f) : flag(f) { flag.store(true, std::memory_order_release); }
    ~ScopedBoolGuard() { flag.store(false, std::memory_order_release); }
};

constexpr const char *kPrivLayersKey = "inputswitcher_layer_slots";

struct RectSpec {
    float x = 0.0f;
    float y = 0.0f;
    float w = 1920.0f;
    float h = 1080.0f;
    bool crop = false;
};

RectSpec presetRectForCanvas(LayerSlotPreset preset, float cw, float ch)
{
    const float pipW = std::round(cw * 0.30f);
    const float pipH = std::round(ch * 0.30f);
    const float marginX = std::round(cw * 0.025f);
    const float marginY = std::round(ch * 0.035f);
    const float halfW = cw * 0.5f;
    const float halfH = ch * 0.5f;

    switch (preset) {
    case LayerSlotPreset::FullScreen:
        return { 0.0f, 0.0f, cw, ch, false };
    case LayerSlotPreset::PipBottomRight:
        return { cw - pipW - marginX, ch - pipH - marginY, pipW, pipH, true };
    case LayerSlotPreset::PipBottomLeft:
        return { marginX, ch - pipH - marginY, pipW, pipH, true };
    case LayerSlotPreset::PipTopRight:
        return { cw - pipW - marginX, marginY, pipW, pipH, true };
    case LayerSlotPreset::PipTopLeft:
        return { marginX, marginY, pipW, pipH, true };
    case LayerSlotPreset::SplitLeft:
        return { 0.0f, 0.0f, halfW, ch, true };
    case LayerSlotPreset::SplitRight:
        return { halfW, 0.0f, halfW, ch, true };
    case LayerSlotPreset::GridTopLeft:
        return { 0.0f, 0.0f, halfW, halfH, true };
    case LayerSlotPreset::GridTopRight:
        return { halfW, 0.0f, halfW, halfH, true };
    case LayerSlotPreset::GridBottomLeft:
        return { 0.0f, halfH, halfW, halfH, true };
    case LayerSlotPreset::GridBottomRight:
        return { halfW, halfH, halfW, halfH, true };
    case LayerSlotPreset::ResetTransform:
        return { 0.0f, 0.0f, cw, ch, false };
    }
    return { 0.0f, 0.0f, cw, ch, false };
}

} // namespace

InputLayerManager::InputLayerManager(const OBSWeakSource &inputSceneWeak,
                                     QObject *parent,
                                     bool connectSignals)
    : QObject(parent),
      inputSceneWeak_(inputSceneWeak)
{
    refreshFromScene();
    if (connectSignals) {
        connectSceneSignals();
    }
}

InputLayerManager::~InputLayerManager()
{
    sceneSignals_.clear();
}

void InputLayerManager::connectSceneSignals()
{
    sceneSignals_.clear();
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    if (!sceneSrc) {
        return;
    }
    signal_handler_t *sh = obs_source_get_signal_handler(sceneSrc);
    if (!sh) {
        return;
    }

    sceneSignals_.emplace_back(sh, "item_add", &InputLayerManager::onSceneSignal, this);
    sceneSignals_.emplace_back(sh, "item_remove", &InputLayerManager::onSceneSignal, this);
    sceneSignals_.emplace_back(sh, "item_visible", &InputLayerManager::onSceneSignal, this);
    sceneSignals_.emplace_back(sh, "item_locked", &InputLayerManager::onSceneSignal, this);
    sceneSignals_.emplace_back(sh, "item_transform", &InputLayerManager::onSceneSignal, this);
    sceneSignals_.emplace_back(sh, "reorder", &InputLayerManager::onSceneSignal, this);
}

void InputLayerManager::onSceneSignal(void *data, calldata_t *cd)
{
    obs_inputswitcher::safeInvoke("InputLayerManager::onSceneSignal", [&]() {
        (void)cd;
        auto *self = static_cast<InputLayerManager *>(data);
        if (!self || self->updatingScene_.load(std::memory_order_acquire)) {
            return;
        }
        if (self->refreshPending_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }

        QPointer<InputLayerManager> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard]() {
                if (!guard) {
                    return;
                }
                guard->refreshPending_.store(false, std::memory_order_release);
                if (guard->updatingScene_.load(std::memory_order_acquire)) {
                    return;
                }
                guard->refreshFromScene();
                emit guard->layersChanged();
            },
            Qt::QueuedConnection);
    });
}

QString InputLayerManager::inputName() const
{
    OBSSourceAutoRelease src = OBSGetStrongRef(inputSceneWeak_);
    if (!src) {
        return {};
    }
    const char *raw = obs_source_get_name(src);
    return raw ? QString::fromUtf8(raw) : QString();
}

QSize InputLayerManager::canvasResolution()
{
    obs_video_info ovi = {};
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        return QSize(static_cast<int>(ovi.base_width), static_cast<int>(ovi.base_height));
    }
    return QSize(1920, 1080);
}

void InputLayerManager::readSlotGeometry(obs_sceneitem_t *item,
                                         const QSize &canvas,
                                         InputLayerSlotInfo &slot)
{
    if (!item) {
        return;
    }

    slot.sceneItemId = obs_sceneitem_get_id(item);
    slot.visible = obs_sceneitem_visible(item);
    slot.scaleFilter = obs_sceneitem_get_scale_filter(item);
    slot.blendingMode = obs_sceneitem_get_blending_mode(item);

    if (obs_source_t *showTr = obs_sceneitem_get_transition(item, true)) {
        const char *id = obs_source_get_id(showTr);
        slot.showTransitionId = id ? QString::fromUtf8(id) : QString();
        slot.showTransitionMs = obs_sceneitem_get_transition_duration(item, true);
    } else {
        slot.showTransitionId.clear();
        slot.showTransitionMs = 300;
    }

    if (obs_source_t *hideTr = obs_sceneitem_get_transition(item, false)) {
        const char *id = obs_source_get_id(hideTr);
        slot.hideTransitionId = id ? QString::fromUtf8(id) : QString();
        slot.hideTransitionMs = obs_sceneitem_get_transition_duration(item, false);
    } else {
        slot.hideTransitionId.clear();
        slot.hideTransitionMs = 300;
    }

    obs_source_t *itemSrc = obs_sceneitem_get_source(item);
    if (itemSrc) {
        const char *rawName = obs_source_get_name(itemSrc);
        slot.sourceName = rawName ? QString::fromUtf8(rawName) : QString();
        slot.sourceWeak = OBSGetWeakRef(itemSrc);
    }

    obs_sceneitem_crop crop = {};
    obs_sceneitem_get_crop(item, &crop);
    slot.cropLeft = crop.left;
    slot.cropTop = crop.top;
    slot.cropRight = crop.right;
    slot.cropBottom = crop.bottom;

    struct vec2 scale = { 1.0f, 1.0f };
    obs_sceneitem_get_scale(item, &scale);
    slot.scaleX = scale.x;
    slot.scaleY = scale.y;

    const enum obs_bounds_type bType = obs_sceneitem_get_bounds_type(item);
    slot.boundsType = static_cast<uint32_t>(bType);
    slot.boundsCrop = obs_inputswitcher::compat::sceneItemGetBoundsCrop(item);

    float boxW = static_cast<float>(canvas.width());
    float boxH = static_cast<float>(canvas.height());

    if (bType != OBS_BOUNDS_NONE) {
        struct vec2 bounds = {};
        obs_sceneitem_get_bounds(item, &bounds);
        if (std::isfinite(bounds.x) && bounds.x > 1.0f) {
            boxW = obs_inputswitcher::safeFiniteClamp(bounds.x, 1.0f, 32768.0f, boxW);
        }
        if (std::isfinite(bounds.y) && bounds.y > 1.0f) {
            boxH = obs_inputswitcher::safeFiniteClamp(bounds.y, 1.0f, 32768.0f, boxH);
        }
    } else if (itemSrc) {
        const float safeScaleX = obs_inputswitcher::safeFiniteClamp(std::fabs(scale.x), 0.001f, 1000.0f, 1.0f);
        const float safeScaleY = obs_inputswitcher::safeFiniteClamp(std::fabs(scale.y), 0.001f, 1000.0f, 1.0f);
        const uint32_t rawW = obs_source_get_width(itemSrc);
        const uint32_t rawH = obs_source_get_height(itemSrc);
        if (rawW > 0 && rawH > 0) {
            const int64_t effW64 = static_cast<int64_t>(rawW) -
                                   static_cast<int64_t>(crop.left) -
                                   static_cast<int64_t>(crop.right);
            const int64_t effH64 = static_cast<int64_t>(rawH) -
                                   static_cast<int64_t>(crop.top) -
                                   static_cast<int64_t>(crop.bottom);
            const float effW = static_cast<float>(std::max<int64_t>(1, effW64));
            const float effH = static_cast<float>(std::max<int64_t>(1, effH64));
            boxW = effW * safeScaleX;
            boxH = effH * safeScaleY;
        } else {
            boxW = static_cast<float>(canvas.width()) * safeScaleX;
            boxH = static_cast<float>(canvas.height()) * safeScaleY;
        }
    }

    slot.boundsW = obs_inputswitcher::safeFiniteClamp(boxW, 1.0f, 32768.0f, static_cast<float>(canvas.width()));
    slot.boundsH = obs_inputswitcher::safeFiniteClamp(boxH, 1.0f, 32768.0f, static_cast<float>(canvas.height()));

    // Converte a posição ancorada no alinhamento atual para coordenada top-left (X, Y)
    struct vec2 pos = { 0.0f, 0.0f };
    obs_sceneitem_get_pos(item, &pos);
    const float safePosX = obs_inputswitcher::safeFiniteClamp(pos.x, -32768.0f, 32768.0f, 0.0f);
    const float safePosY = obs_inputswitcher::safeFiniteClamp(pos.y, -32768.0f, 32768.0f, 0.0f);
    const uint32_t align = obs_sceneitem_get_alignment(item);

    float anchorX = slot.boundsW * 0.5f;
    if ((align & OBS_ALIGN_LEFT) != 0) {
        anchorX = 0.0f;
    } else if ((align & OBS_ALIGN_RIGHT) != 0) {
        anchorX = slot.boundsW;
    }

    float anchorY = slot.boundsH * 0.5f;
    if ((align & OBS_ALIGN_TOP) != 0) {
        anchorY = 0.0f;
    } else if ((align & OBS_ALIGN_BOTTOM) != 0) {
        anchorY = slot.boundsH;
    }

    slot.posX = safePosX - anchorX;
    slot.posY = safePosY - anchorY;
}

void InputLayerManager::saveSlotMapping(obs_source_t *sceneSrc) const
{
    if (!sceneSrc) {
        return;
    }
    OBSDataAutoRelease priv = obs_source_get_private_settings(sceneSrc);
    if (!priv) {
        return;
    }
    OBSDataAutoRelease obj = obs_data_create();
    for (int i = 0; i < kLayerSlotCount; ++i) {
        const QByteArray key = QByteArrayLiteral("slot_") + QByteArray::number(i);
        obs_data_set_int(obj, key.constData(), slots_[static_cast<size_t>(i)].sceneItemId);
    }
    obs_data_set_obj(priv, kPrivLayersKey, obj);
}

void InputLayerManager::loadSlotMapping(obs_source_t *sceneSrc,
                                        std::array<int64_t, kLayerSlotCount> &outIds) const
{
    outIds.fill(-1);
    if (!sceneSrc) {
        return;
    }
    OBSDataAutoRelease priv = obs_source_get_private_settings(sceneSrc);
    if (!priv) {
        return;
    }
    OBSDataAutoRelease obj = obs_data_get_obj(priv, kPrivLayersKey);
    if (!obj) {
        return;
    }
    for (int i = 0; i < kLayerSlotCount; ++i) {
        const QByteArray key = QByteArrayLiteral("slot_") + QByteArray::number(i);
        if (obs_data_has_user_value(obj, key.constData())) {
            outIds[static_cast<size_t>(i)] = obs_data_get_int(obj, key.constData());
        }
    }
}

void InputLayerManager::refreshFromScene()
{
    const QSize canvas = canvasResolution();
    for (int i = 0; i < kLayerSlotCount; ++i) {
        InputLayerSlotInfo empty;
        empty.slotIndex = i;
        empty.boundsW = static_cast<float>(canvas.width());
        empty.boundsH = static_cast<float>(canvas.height());
        slots_[static_cast<size_t>(i)] = std::move(empty);
    }

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    if (!scene) {
        return;
    }

    struct Collector {
        std::vector<OBSSceneItem> items;
    } collector;

    auto enumCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("InputLayerManager::refreshFromScene::enumCb", true, [&]() {
            if (item) {
                static_cast<Collector *>(param)->items.emplace_back(item);
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, enumCb, &collector);

    std::array<int64_t, kLayerSlotCount> savedIds{};
    loadSlotMapping(sceneSrc.Get(), savedIds);

    QSet<int64_t> assignedIds;

    // 1. Reassocia itens já salvos nas suas respectivas camadas
    for (int i = 0; i < kLayerSlotCount; ++i) {
        const int64_t targetId = savedIds[static_cast<size_t>(i)];
        if (targetId < 0) {
            continue;
        }
        for (const OBSSceneItem &item : collector.items) {
            if (obs_sceneitem_get_id(item.Get()) == targetId && !assignedIds.contains(targetId)) {
                readSlotGeometry(item.Get(), canvas, slots_[static_cast<size_t>(i)]);
                assignedIds.insert(targetId);
                break;
            }
        }
    }

    // 2. Itens existentes sem mapeamento prévio ocupam as primeiras vagas livres
    for (const OBSSceneItem &item : collector.items) {
        const int64_t itemId = obs_sceneitem_get_id(item.Get());
        if (assignedIds.contains(itemId)) {
            continue;
        }
        for (int i = 0; i < kLayerSlotCount; ++i) {
            auto &slot = slots_[static_cast<size_t>(i)];
            if (!slot.isOccupied()) {
                readSlotGeometry(item.Get(), canvas, slot);
                assignedIds.insert(itemId);
                break;
            }
        }
    }
}

std::vector<InputSourceOption> InputLayerManager::availableSources() const
{
    std::vector<InputSourceOption> result;
    OBSSourceAutoRelease targetSrc = OBSGetStrongRef(inputSceneWeak_);
    const char *rawTargetName = targetSrc ? obs_source_get_name(targetSrc) : nullptr;
    const QString targetName = rawTargetName ? QString::fromUtf8(rawTargetName) : QString();
    QSet<QString> seenNames;

    // 1. Outros Inputs (cenas), impedindo ciclos recursivos
    obs_frontend_source_list scenes = {};
    obs_frontend_get_scenes(&scenes);
    for (size_t i = 0; i < scenes.sources.num; ++i) {
        obs_source_t *candSrc = scenes.sources.array[i];
        if (!candSrc || candSrc == targetSrc.Get()) {
            continue;
        }
        const char *rawName = obs_source_get_name(candSrc);
        if (!rawName || !*rawName) {
            continue;
        }
        const QString candName = QString::fromUtf8(rawName);
        if (seenNames.contains(candName)) {
            continue;
        }

        obs_scene_t *candScene = obs_scene_from_source(candSrc);
        if (candScene && !targetName.isEmpty()) {
            const QByteArray targetUtf8 = targetName.toUtf8();
            if (obs_scene_find_source_recursive(candScene, targetUtf8.constData()) != nullptr) {
                continue;
            }
        }

        seenNames.insert(candName);
        result.push_back(InputSourceOption{
            candName,
            obs_inputswitcher::i18n::tr("Common.Input"),
            OBSGetWeakRef(candSrc),
        });
    }
    obs_frontend_source_list_free(&scenes);

    return result;
}

bool InputLayerManager::resolveSceneAndItem(int slotIndex,
                                            OBSSource &outSceneSrc,
                                            obs_scene_t *&outScene,
                                            obs_sceneitem_t *&outItem) const
{
    if (slotIndex < 0 || slotIndex >= kLayerSlotCount) {
        return false;
    }
    const int64_t itemId = slots_[static_cast<size_t>(slotIndex)].sceneItemId;
    if (itemId < 0) {
        return false;
    }

    outSceneSrc = OBSGetStrongRef(inputSceneWeak_);
    outScene = outSceneSrc ? obs_scene_from_source(outSceneSrc) : nullptr;
    if (!outScene) {
        return false;
    }

    outItem = obs_scene_find_sceneitem_by_id(outScene, itemId);
    return outItem != nullptr;
}

void InputLayerManager::syncSceneZOrder(obs_scene_t *scene)
{
    if (!scene) {
        return;
    }

    // Coleta os itens na ordem dos slots (Layer 1 = fundo/base -> Layer 10 = topo/frente)
    std::vector<obs_sceneitem_t *> ordered;
    ordered.reserve(kLayerSlotCount);
    QSet<int64_t> trackedIds;

    for (int i = 0; i < kLayerSlotCount; ++i) {
        const int64_t itemId = slots_[static_cast<size_t>(i)].sceneItemId;
        if (itemId < 0) {
            continue;
        }
        if (obs_sceneitem_t *item = obs_scene_find_sceneitem_by_id(scene, itemId)) {
            ordered.push_back(item);
            trackedIds.insert(itemId);
        }
    }

    // Preserva eventuais itens extras além dos 10 slots acima dos demais
    struct ExtraCollector {
        const QSet<int64_t> *tracked;
        std::vector<obs_sceneitem_t *> *out;
    } extra{ &trackedIds, &ordered };

    auto extraCb = [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
        return obs_inputswitcher::safeInvokeRet("InputLayerManager::syncSceneZOrder::extraCb", true, [&]() {
            auto *e = static_cast<ExtraCollector *>(param);
            if (item && !e->tracked->contains(obs_sceneitem_get_id(item))) {
                e->out->push_back(item);
            }
            return true;
        });
    };
    obs_scene_enum_items(scene, extraCb, &extra);

    if (!ordered.empty()) {
        obs_scene_reorder_items(scene, ordered.data(), ordered.size());
    }
}

void InputLayerManager::applyRectTransform(obs_sceneitem_t *item,
                                           float x,
                                           float y,
                                           float w,
                                           float h,
                                           bool cropToBounds)
{
    if (!item) {
        return;
    }
    const float safeX = obs_inputswitcher::safeFiniteClamp(x, -32768.0f, 32768.0f, 0.0f);
    const float safeY = obs_inputswitcher::safeFiniteClamp(y, -32768.0f, 32768.0f, 0.0f);
    const float safeW = obs_inputswitcher::safeFiniteClamp(w, 16.0f, 32768.0f, 1920.0f);
    const float safeH = obs_inputswitcher::safeFiniteClamp(h, 16.0f, 32768.0f, 1080.0f);

    struct vec2 pos = { safeX, safeY };
    struct vec2 bounds = { safeW, safeH };

    obs_sceneitem_defer_update_begin(item);
    obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
    obs_sceneitem_set_pos(item, &pos);
    obs_sceneitem_set_bounds_type(
        item, cropToBounds ? OBS_BOUNDS_SCALE_OUTER : OBS_BOUNDS_SCALE_INNER);
    obs_sceneitem_set_bounds_alignment(item, OBS_ALIGN_CENTER);
    obs_inputswitcher::compat::sceneItemSetBoundsCrop(item, cropToBounds);
    obs_sceneitem_set_bounds(item, &bounds);
    obs_sceneitem_defer_update_end(item);
    obs_sceneitem_force_update_transform(item);
}

bool InputLayerManager::setSlotSource(int slotIndex, const QString &sourceName)
{
    if (slotIndex < 0 || slotIndex >= kLayerSlotCount) {
        return false;
    }

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    if (!scene) {
        return false;
    }

    auto &slot = slots_[static_cast<size_t>(slotIndex)];
    const bool hadExisting = slot.sceneItemId >= 0;
    const RectSpec prevRect{
        slot.posX,
        slot.posY,
        slot.boundsW,
        slot.boundsH,
        slot.boundsCrop,
    };
    const bool prevVisible = slot.visible;

    if (hadExisting) {
        ScopedBoolGuard guard(updatingScene_);
        if (obs_sceneitem_t *oldItem = obs_scene_find_sceneitem_by_id(scene, slot.sceneItemId)) {
            obs_sceneitem_remove(oldItem);
        }
        slot.sceneItemId = -1;
        slot.sourceName.clear();
        slot.sourceWeak = nullptr;
    }

    const QString trimmed = sourceName.trimmed();
    if (!trimmed.isEmpty()) {
        const QByteArray nameUtf8 = trimmed.toUtf8();
        OBSSourceAutoRelease targetSrc = obs_get_source_by_name(nameUtf8.constData());
        if (!targetSrc || targetSrc.Get() == sceneSrc.Get()) {
            saveSlotMapping(sceneSrc.Get());
            refreshFromScene();
            emit layersChanged();
            return false;
        }

        // Evita ciclos entre cenas
        if (obs_scene_t *targetAsScene = obs_scene_from_source(targetSrc)) {
            const char *selfName = obs_source_get_name(sceneSrc.Get());
            if (selfName && obs_scene_find_source_recursive(targetAsScene, selfName) != nullptr) {
                saveSlotMapping(sceneSrc.Get());
                refreshFromScene();
                emit layersChanged();
                return false;
            }
        }

        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_t *newItem = obs_scene_add(scene, targetSrc.Get());
        if (!newItem) {
            saveSlotMapping(sceneSrc.Get());
            refreshFromScene();
            emit layersChanged();
            return false;
        }

        const QSize canvas = canvasResolution();
        if (hadExisting) {
            applyRectTransform(newItem, prevRect.x, prevRect.y, prevRect.w, prevRect.h, prevRect.crop);
            obs_sceneitem_set_visible(newItem, prevVisible);
        } else {
            applyRectTransform(
                newItem,
                0.0f,
                0.0f,
                static_cast<float>(canvas.width()),
                static_cast<float>(canvas.height()),
                false);
            obs_sceneitem_set_visible(newItem, true);
        }

        slot.sceneItemId = obs_sceneitem_get_id(newItem);
    }

    {
        ScopedBoolGuard guard(updatingScene_);
        saveSlotMapping(sceneSrc.Get());
        syncSceneZOrder(scene);
        refreshFromScene();
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSlotVisible(int slotIndex, bool visible)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }

    {
        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_set_visible(item, visible);
        slots_[static_cast<size_t>(slotIndex)].visible = visible;
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::swapSlots(int slotA, int slotB)
{
    if (slotA < 0 || slotA >= kLayerSlotCount ||
        slotB < 0 || slotB >= kLayerSlotCount ||
        slotA == slotB) {
        return false;
    }

    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    if (!scene) {
        return false;
    }

    {
        ScopedBoolGuard guard(updatingScene_);
        std::swap(slots_[static_cast<size_t>(slotA)], slots_[static_cast<size_t>(slotB)]);
        slots_[static_cast<size_t>(slotA)].slotIndex = slotA;
        slots_[static_cast<size_t>(slotB)].slotIndex = slotB;

        saveSlotMapping(sceneSrc.Get());
        syncSceneZOrder(scene);
        refreshFromScene();
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSlotTransform(int slotIndex,
                                         float posX,
                                         float posY,
                                         float widthPx,
                                         float heightPx,
                                         bool cropToBounds)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }

    {
        ScopedBoolGuard guard(updatingScene_);
        applyRectTransform(item, posX, posY, widthPx, heightPx, cropToBounds);
        readSlotGeometry(item, canvasResolution(), slots_[static_cast<size_t>(slotIndex)]);
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSlotCrop(int slotIndex, int left, int top, int right, int bottom)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }

    {
        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_crop crop = {};
        crop.left = obs_inputswitcher::safeClampInt64ToInt(left, 0, 16384);
        crop.top = obs_inputswitcher::safeClampInt64ToInt(top, 0, 16384);
        crop.right = obs_inputswitcher::safeClampInt64ToInt(right, 0, 16384);
        crop.bottom = obs_inputswitcher::safeClampInt64ToInt(bottom, 0, 16384);
        obs_sceneitem_set_crop(item, &crop);

        readSlotGeometry(item, canvasResolution(), slots_[static_cast<size_t>(slotIndex)]);
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSlotScaleFilter(int slotIndex, obs_scale_type filter)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }
    {
        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_set_scale_filter(item, filter);
        slots_[static_cast<size_t>(slotIndex)].scaleFilter = filter;
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSlotBlendingMode(int slotIndex, obs_blending_type mode)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }
    {
        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_set_blending_mode(item, mode);
        slots_[static_cast<size_t>(slotIndex)].blendingMode = mode;
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSlotVisibilityTransition(int slotIndex,
                                                    bool show,
                                                    const QString &transitionId,
                                                    uint32_t durationMs)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }
    {
        ScopedBoolGuard guard(updatingScene_);
        if (transitionId.isEmpty()) {
            obs_sceneitem_set_transition(item, show, nullptr);
        } else {
            const QByteArray idUtf8 = transitionId.toUtf8();
            OBSSourceAutoRelease tr = obs_source_create_private(idUtf8.constData(), idUtf8.constData(), nullptr);
            if (tr) {
                obs_sceneitem_set_transition(item, show, tr.Get());
                obs_sceneitem_set_transition_duration(item, show, durationMs);
            }
        }
        auto &slot = slots_[static_cast<size_t>(slotIndex)];
        if (show) {
            slot.showTransitionId = transitionId;
            slot.showTransitionMs = durationMs;
        } else {
            slot.hideTransitionId = transitionId;
            slot.hideTransitionMs = durationMs;
        }
    }
    emit layersChanged();
    return true;
}

namespace {
obs_sceneitem_t *resolveSceneItemByIdHelper(obs_scene_t *scene, int64_t parentGroupItemId, int64_t itemId)
{
    if (!scene || itemId < 0) {
        return nullptr;
    }
    if (parentGroupItemId >= 0) {
        obs_sceneitem_t *groupItem = obs_scene_find_sceneitem_by_id(scene, parentGroupItemId);
        if (groupItem && obs_sceneitem_is_group(groupItem)) {
            if (obs_scene_t *groupScene = obs_sceneitem_group_get_scene(groupItem)) {
                return obs_scene_find_sceneitem_by_id(groupScene, itemId);
            }
        }
        return nullptr;
    }
    return obs_scene_find_sceneitem_by_id(scene, itemId);
}

void collectAllSceneItemsRecursive(obs_scene_t *scene,
                                   int64_t parentGroupItemId,
                                   int depth,
                                   const std::array<InputLayerSlotInfo, InputLayerManager::kLayerSlotCount> &layerSlots,
                                   std::vector<SceneSourceItemInfo> &out)
{
    if (!scene || depth > 4) {
        return;
    }
    struct WalkCtx {
        int64_t parentGroupItemId = -1;
        int depth = 0;
        const std::array<InputLayerSlotInfo, InputLayerManager::kLayerSlotCount> *layerSlots = nullptr;
        std::vector<SceneSourceItemInfo> *out = nullptr;
    } ctx{parentGroupItemId, depth, &layerSlots, &out};

    obs_scene_enum_items(
        scene,
        [](obs_scene_t *, obs_sceneitem_t *item, void *param) -> bool {
            return obs_inputswitcher::safeInvokeRet("InputLayerManager::collectAllSceneItemsRecursive", true, [&]() {
                if (!item) {
                    return true;
                }
                auto *c = static_cast<WalkCtx *>(param);
                obs_source_t *src = obs_sceneitem_get_source(item);
                SceneSourceItemInfo info;
                info.itemId = obs_sceneitem_get_id(item);
                info.parentGroupItemId = c->parentGroupItemId;
                info.depth = c->depth;
                info.isGroup = obs_sceneitem_is_group(item);
                info.visible = obs_sceneitem_visible(item);
                info.locked = obs_sceneitem_locked(item);
                if (src) {
                    const char *name = obs_source_get_name(src);
                    const char *typeId = obs_source_get_id(src);
                    info.name = name ? QString::fromUtf8(name) : QString();
                    info.typeId = typeId ? QString::fromUtf8(typeId) : QString();
                }
                if (c->parentGroupItemId < 0 && c->layerSlots) {
                    for (int i = 0; i < InputLayerManager::kLayerSlotCount; ++i) {
                        if ((*c->layerSlots)[static_cast<size_t>(i)].sceneItemId == info.itemId) {
                            info.layerSlot = i + 1;
                            break;
                        }
                    }
                }
                c->out->push_back(info);

                if (info.isGroup) {
                    if (obs_scene_t *groupScene = obs_sceneitem_group_get_scene(item)) {
                        collectAllSceneItemsRecursive(groupScene, info.itemId, c->depth + 1, *c->layerSlots, *c->out);
                    }
                }
                return true;
            });
        },
        &ctx);
}
} // namespace

std::vector<SceneSourceItemInfo> InputLayerManager::allSceneSources() const
{
    std::vector<SceneSourceItemInfo> result;
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    if (!scene) {
        return result;
    }
    collectAllSceneItemsRecursive(scene, -1, 0, slots_, result);
    return result;
}

bool InputLayerManager::setSceneItemVisibleById(int64_t parentGroupItemId, int64_t itemId, bool visible)
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    obs_sceneitem_t *item = resolveSceneItemByIdHelper(scene, parentGroupItemId, itemId);
    if (!item) {
        return false;
    }
    {
        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_set_visible(item, visible);
        refreshFromScene();
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::setSceneItemLockedById(int64_t parentGroupItemId, int64_t itemId, bool locked)
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    obs_sceneitem_t *item = resolveSceneItemByIdHelper(scene, parentGroupItemId, itemId);
    if (!item) {
        return false;
    }
    {
        ScopedBoolGuard guard(updatingScene_);
        obs_sceneitem_set_locked(item, locked);
    }
    emit layersChanged();
    return true;
}

void InputLayerManager::openSceneItemPropertiesById(int64_t parentGroupItemId, int64_t itemId)
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    obs_sceneitem_t *item = resolveSceneItemByIdHelper(scene, parentGroupItemId, itemId);
    if (item) {
        if (obs_source_t *src = obs_sceneitem_get_source(item)) {
            obs_frontend_open_source_properties(src);
        }
    }
}

void InputLayerManager::openSceneItemFiltersById(int64_t parentGroupItemId, int64_t itemId)
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    obs_sceneitem_t *item = resolveSceneItemByIdHelper(scene, parentGroupItemId, itemId);
    if (item) {
        if (obs_source_t *src = obs_sceneitem_get_source(item)) {
            obs_frontend_open_source_filters(src);
        }
    }
}

bool InputLayerManager::applySlotPreset(int slotIndex, LayerSlotPreset preset)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return false;
    }

    if (preset == LayerSlotPreset::ResetTransform) {
        ScopedBoolGuard guard(updatingScene_);
        struct vec2 zeroPos = { 0.0f, 0.0f };
        struct vec2 oneScale = { 1.0f, 1.0f };
        struct vec2 zeroBounds = { 0.0f, 0.0f };
        obs_sceneitem_crop zeroCrop = { 0, 0, 0, 0 };

        obs_sceneitem_defer_update_begin(item);
        obs_sceneitem_set_crop(item, &zeroCrop);
        obs_sceneitem_set_alignment(item, OBS_ALIGN_LEFT | OBS_ALIGN_TOP);
        obs_sceneitem_set_pos(item, &zeroPos);
        obs_sceneitem_set_scale(item, &oneScale);
        obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_NONE);
        obs_inputswitcher::compat::sceneItemSetBoundsCrop(item, false);
        obs_sceneitem_set_bounds(item, &zeroBounds);
        obs_sceneitem_defer_update_end(item);
        obs_sceneitem_force_update_transform(item);

        readSlotGeometry(item, canvasResolution(), slots_[static_cast<size_t>(slotIndex)]);
    } else {
        ScopedBoolGuard guard(updatingScene_);
        const QSize canvas = canvasResolution();
        const RectSpec rect = presetRectForCanvas(
            preset,
            static_cast<float>(canvas.width()),
            static_cast<float>(canvas.height()));

        applyRectTransform(item, rect.x, rect.y, rect.w, rect.h, rect.crop);
        readSlotGeometry(item, canvas, slots_[static_cast<size_t>(slotIndex)]);
    }
    emit layersChanged();
    return true;
}

bool InputLayerManager::applyMultiViewTemplate(MultiViewTemplate tmpl)
{
    OBSSourceAutoRelease sceneSrc = OBSGetStrongRef(inputSceneWeak_);
    obs_scene_t *scene = sceneSrc ? obs_scene_from_source(sceneSrc) : nullptr;
    if (!scene) {
        return false;
    }

    // Coleta os primeiros slots ocupados (até 4) ou usa slots 0..3 na ordem em que estiverem
    std::vector<int> targets;
    for (int i = 0; i < kLayerSlotCount && targets.size() < 4; ++i) {
        if (slots_[static_cast<size_t>(i)].isOccupied()) {
            targets.push_back(i);
        }
    }
    if (targets.empty()) {
        return false;
    }

    const QSize canvas = canvasResolution();
    const float cw = static_cast<float>(canvas.width());
    const float ch = static_cast<float>(canvas.height());

    std::vector<LayerSlotPreset> presets;
    switch (tmpl) {
    case MultiViewTemplate::SingleFull:
        presets = { LayerSlotPreset::FullScreen };
        break;
    case MultiViewTemplate::PipBottomRight:
        presets = { LayerSlotPreset::FullScreen, LayerSlotPreset::PipBottomRight };
        break;
    case MultiViewTemplate::Split2Up:
        presets = { LayerSlotPreset::SplitLeft, LayerSlotPreset::SplitRight };
        break;
    case MultiViewTemplate::Layout3Up:
        presets = { LayerSlotPreset::SplitLeft, LayerSlotPreset::GridTopRight, LayerSlotPreset::GridBottomRight };
        break;
    case MultiViewTemplate::Grid4Up:
        presets = {
            LayerSlotPreset::GridTopLeft,
            LayerSlotPreset::GridTopRight,
            LayerSlotPreset::GridBottomLeft,
            LayerSlotPreset::GridBottomRight,
        };
        break;
    }

    {
        ScopedBoolGuard guard(updatingScene_);
        const size_t count = std::min(targets.size(), presets.size());
        for (size_t k = 0; k < count; ++k) {
            const int slotIdx = targets[k];
            obs_sceneitem_t *item = obs_scene_find_sceneitem_by_id(
                scene, slots_[static_cast<size_t>(slotIdx)].sceneItemId);
            if (!item) {
                continue;
            }
            const RectSpec rect = presetRectForCanvas(presets[k], cw, ch);
            obs_sceneitem_set_visible(item, true);
            applyRectTransform(item, rect.x, rect.y, rect.w, rect.h, rect.crop);
        }

        refreshFromScene();
    }
    emit layersChanged();
    return true;
}

void InputLayerManager::openNativeTransformDialog(int slotIndex)
{
    OBSSource sceneSrc;
    obs_scene_t *scene = nullptr;
    obs_sceneitem_t *item = nullptr;
    if (!resolveSceneAndItem(slotIndex, sceneSrc, scene, item)) {
        return;
    }
    obs_frontend_open_sceneitem_edit_transform(item);
}
