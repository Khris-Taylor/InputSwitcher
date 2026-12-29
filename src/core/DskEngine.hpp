#pragma once

#include <QObject>
#include <QString>

#include <array>
#include <atomic>
#include <cstdint>

#include <obs.hpp>
#include <obs-frontend-api.h>

class DskEngine : public QObject {
    Q_OBJECT

public:
    static constexpr int kSlotCount = 4;
    static constexpr uint32_t kDefaultFadeMs = 300;
    static constexpr uint32_t kFirstCandidateChannel = 16;

    explicit DskEngine(QObject *parent = nullptr);
    ~DskEngine() override;

    void initialize();
    void shutdown();

    bool isSlotAssigned(int slot) const;
    bool isSlotActive(int slot) const; // On-Air state
    bool isSlotAllowedByLicense(int slot) const;
    uint32_t slotChannel(int slot) const;
    OBSWeakSource slotScene(int slot) const;
    QString slotSceneName(int slot) const;
    bool isSceneAssignedInSlot(int slot, const OBSWeakSource &sceneWeak) const;
    bool isSceneActiveInSlot(int slot, const OBSWeakSource &sceneWeak) const;

public slots:
    void toggleSlotAssignment(int slot, const OBSWeakSource &sceneWeak);
    void assignSlot(int slot, const OBSWeakSource &sceneWeak);
    void unassignSlot(int slot, bool instant = false);

    void toggleSlotOnAir(int slot);
    void setSlotOnAir(int slot, bool onAir, bool instant = false);

    void clearSlot(int slot, bool instant = false);
    void clearAll(bool instant = true);

signals:
    void slotsChanged();
    void slotChanged(int slot);

private:
    struct DskSlot {
        uint32_t channel = 0;
        OBSSource transition;
        OBSWeakSource sceneWeak;
        bool active = false; // On-Air flag
    };

    static void onSaveCallback(obs_data_t *saveData, bool saving, void *privateData);
    static void onFrontendEvent(enum obs_frontend_event event, void *privateData);

    bool ensureSlotInitialized(int slot);
    void updateTransitionVideoSize(obs_source_t *transition) const;
    void applySavedSlots();
    void validateSlots();
    void releaseSlots();

    std::array<DskSlot, kSlotCount> slots_{};
    std::array<QString, kSlotCount> pendingSavedSceneNames_{};
    std::array<bool, kSlotCount> pendingSavedOnAir_{};
    bool hasPendingSavedState_ = false;
    bool suppressBatchSlotsChanged_ = false;
    bool batchSlotsDirty_ = false;
    bool initialized_ = false;
    std::atomic<bool> shutDown_{false};
};
