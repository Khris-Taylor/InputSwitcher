#include "core/DskEngine.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/SafeCallback.hpp"

#include <QByteArray>
#include <QMetaObject>
#include <QPointer>
#include <QThread>

#include <obs-defs.h>
#include <util/base.h>

namespace {

constexpr const char *kSaveRootKey = "inputswitcher_dsk";
constexpr const char *kSlotKeyPrefix = "slot_";
constexpr const char *kSlotOnAirKeyPrefix = "slot_on_air_";

bool checkDskEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
            pub[24 + i] = static_cast<uint8_t>(lg::detail::kPubPart3[i] ^ lg::detail::kMaskPart3[i]);
        }
    }

    if (!proof.rawLicenseKey.isEmpty()) {
        QString cleaned;
        cleaned.reserve(proof.rawLicenseKey.size());
        for (const QChar ch : proof.rawLicenseKey) {
            if (!ch.isSpace()) {
                cleaned.append(ch);
            }
        }
        const QString prefix = QString::fromLatin1(lg::kLicensePrefix);
        const int dot = cleaned.indexOf(QLatin1Char('.'), prefix.size());
        if (cleaned.startsWith(prefix, Qt::CaseInsensitive) && dot > prefix.size() && dot < cleaned.size() - 1) {
            const QByteArray payload = lg::detail::base64UrlDecode(cleaned.mid(prefix.size(), dot - prefix.size()));
            const QByteArray sig = lg::detail::base64UrlDecode(cleaned.mid(dot + 1));
            if (!payload.isEmpty() && sig.size() == 64 &&
                crypto_ed25519_check(reinterpret_cast<const uint8_t *>(sig.constData()),
                                     pub.data(),
                                     reinterpret_cast<const uint8_t *>(payload.constData()),
                                     static_cast<size_t>(payload.size())) == 0) {
                const QJsonObject obj = QJsonDocument::fromJson(payload).object();
                const QString ed = obj.value(QStringLiteral("ed")).toString();
                const QString oid = obj.value(QStringLiteral("id")).toString().trimmed();
                if (obj.value(QStringLiteral("v")).toInt(0) == 1 && !oid.isEmpty() &&
                    !obj.value(QStringLiteral("name")).toString().trimmed().isEmpty() &&
                    !obj.value(QStringLiteral("email")).toString().trimmed().isEmpty() &&
                    !lg::detail::isOrderIdRevoked(oid)) {
                    if (ed == QLatin1String("PRO_PORTABLE")) {
                        return true;
                    }
                    if (ed == QLatin1String("PRO_SINGLE")) {
                        const QString keyMid = lg::detail::normalizeHexMachineId(obj.value(QStringLiteral("mid")).toString());
                        const QString curMid = lg::detail::normalizeHexMachineId(proof.machineIdHex);
                        if (keyMid.size() == 16) {
                            if (keyMid == curMid) {
                                return true;
                            }
                            for (const QString &cand : proof.machineIdCandidates) {
                                if (lg::detail::normalizeHexMachineId(cand) == keyMid) {
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (proof.trialClockTampered ||
        proof.trialFirstSeenUtc <= 0 || proof.evaluatedNowUtc <= 0 || proof.trialSealMac.size() != 32) {
        return false;
    }
    const QByteArray mac = lg::detail::computeTrialHmac(
        proof.trialFirstSeenUtc, proof.trialLastSeenUtc, proof.trialClockTampered, proof.machineIdHex, pub);
    if (!lg::detail::constantTimeEqual(proof.trialSealMac, mac)) {
        return false;
    }
    if (proof.trialLastSeenUtc > 0 &&
        (proof.evaluatedNowUtc + lg::kClockRollbackToleranceSec) < proof.trialLastSeenUtc) {
        return false;
    }
    return (proof.evaluatedNowUtc < proof.trialFirstSeenUtc + lg::kTrialDurationSec) ||
           proof.liveBroadcastGrace;
}

} // namespace

DskEngine::DskEngine(QObject *parent)
    : QObject(parent)
{
}

DskEngine::~DskEngine()
{
    shutdown();
}

void DskEngine::initialize()
{
    if (initialized_) {
        return;
    }

    shutDown_.store(false, std::memory_order_release);
    initialized_ = true;

    obs_frontend_add_save_callback(&DskEngine::onSaveCallback, this);
    obs_frontend_add_event_callback(&DskEngine::onFrontendEvent, this);

    if (LicenseManager *lm = LicenseManager::instance()) {
        connect(lm, &LicenseManager::licenseStateChanged, this, [this]() {
            if (shutDown_.load(std::memory_order_acquire)) {
                return;
            }
            const int maxSlots = checkDskEntitlement(LicenseManager::currentGlobalProof())
                                     ? obs_inputswitcher::license_gate::kProDskSlots
                                     : obs_inputswitcher::license_gate::kFreeDskSlots;
            for (int i = maxSlots; i < kSlotCount; ++i) {
                if (slots_[static_cast<size_t>(i)].active) {
                    setSlotOnAir(i, false, false);
                }
            }
            emit slotsChanged();
        });
    }
}

void DskEngine::releaseSlots()
{
    clearAll(true);

    for (auto &slot : slots_) {
        if (slot.channel != 0) {
            OBSSourceAutoRelease current = obs_get_output_source(slot.channel);
            if (current && current.Get() == slot.transition.Get()) {
                obs_set_output_source(slot.channel, nullptr);
            }
            slot.channel = 0;
        }
        if (slot.transition) {
            obs_transition_clear(slot.transition);
            slot.transition = nullptr;
        }
        slot.sceneWeak = nullptr;
        slot.active = false;
    }
}

void DskEngine::shutdown()
{
    if (shutDown_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    if (initialized_) {
        obs_frontend_remove_save_callback(&DskEngine::onSaveCallback, this);
        obs_frontend_remove_event_callback(&DskEngine::onFrontendEvent, this);
        initialized_ = false;
    }

    releaseSlots();
}

bool DskEngine::isSlotAllowedByLicense(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return false;
    }
    const int allowed = checkDskEntitlement(LicenseManager::currentGlobalProof())
                            ? obs_inputswitcher::license_gate::kProDskSlots
                            : obs_inputswitcher::license_gate::kFreeDskSlots;
    return slot < allowed;
}

bool DskEngine::isSlotAssigned(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return false;
    }
    return slots_[static_cast<size_t>(slot)].sceneWeak != nullptr;
}

bool DskEngine::isSlotActive(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return false;
    }
    return slots_[static_cast<size_t>(slot)].active &&
           slots_[static_cast<size_t>(slot)].sceneWeak != nullptr;
}

uint32_t DskEngine::slotChannel(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return 0;
    }
    return slots_[static_cast<size_t>(slot)].channel;
}

OBSWeakSource DskEngine::slotScene(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return {};
    }
    return slots_[static_cast<size_t>(slot)].sceneWeak;
}

QString DskEngine::slotSceneName(int slot) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return {};
    }
    const OBSWeakSource &weak = slots_[static_cast<size_t>(slot)].sceneWeak;
    if (!weak) {
        return {};
    }
    OBSSourceAutoRelease src = OBSGetStrongRef(weak);
    if (!src) {
        return {};
    }
    const char *name = obs_source_get_name(src);
    return name ? QString::fromUtf8(name) : QString();
}

bool DskEngine::isSceneAssignedInSlot(int slot, const OBSWeakSource &sceneWeak) const
{
    if (slot < 0 || slot >= kSlotCount || !sceneWeak) {
        return false;
    }
    const auto &s = slots_[static_cast<size_t>(slot)];
    if (!s.sceneWeak) {
        return false;
    }
    OBSSourceAutoRelease target = OBSGetStrongRef(sceneWeak);
    if (!target) {
        return false;
    }
    return obs_weak_source_references_source(s.sceneWeak, target);
}

bool DskEngine::isSceneActiveInSlot(int slot, const OBSWeakSource &sceneWeak) const
{
    if (slot < 0 || slot >= kSlotCount) {
        return false;
    }
    return slots_[static_cast<size_t>(slot)].active && isSceneAssignedInSlot(slot, sceneWeak);
}

void DskEngine::updateTransitionVideoSize(obs_source_t *transition) const
{
    if (!transition) {
        return;
    }
    struct obs_video_info ovi {};
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        obs_transition_set_size(transition, ovi.base_width, ovi.base_height);
    }
}

bool DskEngine::ensureSlotInitialized(int slotIndex)
{
    if (shutDown_.load(std::memory_order_acquire) || slotIndex < 0 || slotIndex >= kSlotCount) {
        return false;
    }

    DskSlot &slot = slots_[static_cast<size_t>(slotIndex)];
    if (!slot.transition) {
        const QByteArray nameUtf8 =
            QStringLiteral("InputSwitcher_DSK_%1").arg(slotIndex + 1).toUtf8();
        OBSSourceAutoRelease created =
            obs_source_create_private("fade_transition", nameUtf8.constData(), nullptr);
        if (!created) {
            blog(LOG_ERROR, "[InputSwitcher] Failed to create fade_transition for DSK %d",
                 slotIndex + 1);
            return false;
        }
        slot.transition = created.Get();
        obs_transition_set_scale_type(slot.transition, OBS_TRANSITION_SCALE_ASPECT);
        obs_transition_set_alignment(slot.transition, OBS_ALIGN_CENTER);
        updateTransitionVideoSize(slot.transition);
    }

    if (slot.channel == 0) {
        // Reserve monotonically ascending channels for DSK 1..4 so upper slots layer cleanly above lower ones.
        uint32_t ch = 0;
        const uint32_t minCh = kFirstCandidateChannel + static_cast<uint32_t>(slotIndex);
        for (uint32_t candidate = minCh; candidate < MAX_CHANNELS; ++candidate) {
            bool usedByUs = false;
            for (const auto &s : slots_) {
                if (s.channel == candidate) {
                    usedByUs = true;
                    break;
                }
            }
            if (usedByUs) {
                continue;
            }
            OBSSourceAutoRelease existing = obs_get_output_source(candidate);
            if (!existing) {
                ch = candidate;
                break;
            }
        }
        if (ch == 0) {
            blog(LOG_ERROR, "[InputSwitcher] No free output channel available for DSK %d",
                 slotIndex + 1);
            return false;
        }
        slot.channel = ch;
        obs_set_output_source(slot.channel, slot.transition);
    } else {
        OBSSourceAutoRelease current = obs_get_output_source(slot.channel);
        if (!current || current.Get() != slot.transition.Get()) {
            obs_set_output_source(slot.channel, slot.transition);
        }
    }

    return true;
}

void DskEngine::toggleSlotAssignment(int slot, const OBSWeakSource &sceneWeak)
{
    if (slot < 0 || slot >= kSlotCount || !sceneWeak) {
        return;
    }

    if (isSceneAssignedInSlot(slot, sceneWeak)) {
        unassignSlot(slot, false);
    } else {
        if (!isSlotAllowedByLicense(slot)) {
            return;
        }
        assignSlot(slot, sceneWeak);
    }
}

void DskEngine::assignSlot(int slotIndex, const OBSWeakSource &sceneWeak)
{
    if (shutDown_.load(std::memory_order_acquire) || slotIndex < 0 || slotIndex >= kSlotCount || !sceneWeak) {
        return;
    }
    if (!isSlotAllowedByLicense(slotIndex)) {
        return;
    }

    OBSSourceAutoRelease targetScene = OBSGetStrongRef(sceneWeak);
    if (!targetScene || obs_source_removed(targetScene)) {
        return;
    }

    DskSlot &slot = slots_[static_cast<size_t>(slotIndex)];
    slot.sceneWeak = sceneWeak;

    // If this DSK channel is already live on PGM, crossfade to the newly assigned input.
    if (slot.active && ensureSlotInitialized(slotIndex)) {
        updateTransitionVideoSize(slot.transition);
        obs_transition_start(slot.transition, OBS_TRANSITION_MODE_AUTO, kDefaultFadeMs, targetScene);
    }

    emit slotChanged(slotIndex);
    if (suppressBatchSlotsChanged_) {
        batchSlotsDirty_ = true;
    } else {
        emit slotsChanged();
    }
}

void DskEngine::unassignSlot(int slotIndex, bool instant)
{
    clearSlot(slotIndex, instant);
}

void DskEngine::toggleSlotOnAir(int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= kSlotCount) {
        return;
    }
    if (!isSlotAssigned(slotIndex)) {
        return;
    }
    const bool wantOnAir = !isSlotActive(slotIndex);
    if (wantOnAir && !isSlotAllowedByLicense(slotIndex)) {
        return;
    }
    setSlotOnAir(slotIndex, wantOnAir, false);
}

void DskEngine::setSlotOnAir(int slotIndex, bool onAir, bool instant)
{
    if (shutDown_.load(std::memory_order_acquire) || slotIndex < 0 || slotIndex >= kSlotCount) {
        return;
    }
    if (onAir && !isSlotAllowedByLicense(slotIndex)) {
        return;
    }

    DskSlot &slot = slots_[static_cast<size_t>(slotIndex)];
    if (onAir) {
        if (!slot.sceneWeak) {
            return;
        }
        OBSSourceAutoRelease targetScene = OBSGetStrongRef(slot.sceneWeak);
        if (!targetScene || obs_source_removed(targetScene)) {
            slot.sceneWeak = nullptr;
            slot.active = false;
            emit slotChanged(slotIndex);
            if (suppressBatchSlotsChanged_) {
                batchSlotsDirty_ = true;
            } else {
                emit slotsChanged();
            }
            return;
        }
        if (!ensureSlotInitialized(slotIndex)) {
            return;
        }
        updateTransitionVideoSize(slot.transition);
        if (instant) {
            obs_transition_set(slot.transition, targetScene);
        } else {
            obs_transition_start(slot.transition, OBS_TRANSITION_MODE_AUTO, kDefaultFadeMs, targetScene);
        }
        slot.active = true;
    } else {
        if (slot.transition) {
            if (instant) {
                obs_transition_clear(slot.transition);
            } else {
                updateTransitionVideoSize(slot.transition);
                obs_transition_start(slot.transition, OBS_TRANSITION_MODE_AUTO, kDefaultFadeMs, nullptr);
            }
        }
        slot.active = false;
    }

    emit slotChanged(slotIndex);
    if (suppressBatchSlotsChanged_) {
        batchSlotsDirty_ = true;
    } else {
        emit slotsChanged();
    }
}

void DskEngine::clearSlot(int slotIndex, bool instant)
{
    if (slotIndex < 0 || slotIndex >= kSlotCount) {
        return;
    }

    DskSlot &slot = slots_[static_cast<size_t>(slotIndex)];
    const bool hadState = slot.active || slot.sceneWeak != nullptr;

    if (slot.transition) {
        if (instant) {
            obs_transition_clear(slot.transition);
        } else {
            updateTransitionVideoSize(slot.transition);
            obs_transition_start(slot.transition, OBS_TRANSITION_MODE_AUTO, kDefaultFadeMs, nullptr);
        }
    }

    slot.sceneWeak = nullptr;
    slot.active = false;

    if (hadState) {
        emit slotChanged(slotIndex);
        if (suppressBatchSlotsChanged_) {
            batchSlotsDirty_ = true;
        } else {
            emit slotsChanged();
        }
    }
}

void DskEngine::clearAll(bool instant)
{
    const bool outerBatch = suppressBatchSlotsChanged_;
    if (!outerBatch) {
        suppressBatchSlotsChanged_ = true;
        batchSlotsDirty_ = false;
    }
    for (int i = 0; i < kSlotCount; ++i) {
        clearSlot(i, instant);
    }
    if (!outerBatch) {
        suppressBatchSlotsChanged_ = false;
        if (batchSlotsDirty_) {
            batchSlotsDirty_ = false;
            emit slotsChanged();
        }
    }
}

void DskEngine::validateSlots()
{
    bool changed = false;
    for (int i = 0; i < kSlotCount; ++i) {
        auto &slot = slots_[static_cast<size_t>(i)];
        if (!slot.sceneWeak) {
            continue;
        }
        OBSSourceAutoRelease src = OBSGetStrongRef(slot.sceneWeak);
        if (!src || obs_source_removed(src)) {
            if (slot.transition) {
                obs_transition_clear(slot.transition);
            }
            slot.sceneWeak = nullptr;
            slot.active = false;
            changed = true;
            emit slotChanged(i);
        }
    }
    if (changed) {
        emit slotsChanged();
    }
}

void DskEngine::applySavedSlots()
{
    if (!hasPendingSavedState_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    hasPendingSavedState_ = false;

    suppressBatchSlotsChanged_ = true;
    batchSlotsDirty_ = false;

    for (int i = 0; i < kSlotCount; ++i) {
        const QString &sceneName = pendingSavedSceneNames_[static_cast<size_t>(i)];
        const bool wasOnAir = pendingSavedOnAir_[static_cast<size_t>(i)];
        if (sceneName.isEmpty()) {
            clearSlot(i, true);
            continue;
        }

        const QByteArray nameUtf8 = sceneName.toUtf8();
        OBSSourceAutoRelease src = obs_get_source_by_name(nameUtf8.constData());
        if (src && !obs_source_removed(src)) {
            if (isSlotAllowedByLicense(i)) {
                assignSlot(i, OBSGetWeakRef(src));
                if (wasOnAir) {
                    setSlotOnAir(i, true, true);
                }
            } else {
                // Preserve assigned scene reference silently for Pro restoration, never go On-Air in Free
                slots_[static_cast<size_t>(i)].sceneWeak = OBSGetWeakRef(src);
                slots_[static_cast<size_t>(i)].active = false;
            }
        } else {
            clearSlot(i, true);
        }
    }

    suppressBatchSlotsChanged_ = false;
    if (batchSlotsDirty_) {
        batchSlotsDirty_ = false;
        emit slotsChanged();
    }
}

void DskEngine::onSaveCallback(obs_data_t *saveData, bool saving, void *privateData)
{
    obs_inputswitcher::safeInvoke("DskEngine::onSaveCallback", [&]() {
        auto *self = static_cast<DskEngine *>(privateData);
        if (!self || !saveData || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        if (saving) {
            OBSDataAutoRelease root = obs_data_create();
            for (int i = 0; i < kSlotCount; ++i) {
                const QByteArray key = QStringLiteral("%1%2").arg(QLatin1String(kSlotKeyPrefix)).arg(i).toUtf8();
                const QByteArray onAirKey = QStringLiteral("%1%2").arg(QLatin1String(kSlotOnAirKeyPrefix)).arg(i).toUtf8();
                const QString sceneName = self->isSlotAssigned(i) ? self->slotSceneName(i) : QString();
                const QByteArray valUtf8 = sceneName.toUtf8();
                obs_data_set_string(root, key.constData(), valUtf8.constData());
                obs_data_set_bool(root, onAirKey.constData(), self->isSlotActive(i));
            }
            obs_data_set_obj(saveData, kSaveRootKey, root);
            return;
        }

        OBSDataAutoRelease root = obs_data_get_obj(saveData, kSaveRootKey);
        std::array<QString, kSlotCount> loaded{};
        std::array<bool, kSlotCount> loadedOnAir{};
        if (root) {
            for (int i = 0; i < kSlotCount; ++i) {
                const QByteArray key = QStringLiteral("%1%2").arg(QLatin1String(kSlotKeyPrefix)).arg(i).toUtf8();
                const QByteArray onAirKey = QStringLiteral("%1%2").arg(QLatin1String(kSlotOnAirKeyPrefix)).arg(i).toUtf8();
                const char *name = obs_data_get_string(root, key.constData());
                loaded[static_cast<size_t>(i)] = name ? QString::fromUtf8(name) : QString();
                loadedOnAir[static_cast<size_t>(i)] = obs_data_get_bool(root, onAirKey.constData());
            }
        }

        QPointer<DskEngine> guard(self);
        QMetaObject::invokeMethod(
            self,
            [guard, loaded, loadedOnAir]() {
                if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                    return;
                }
                guard->pendingSavedSceneNames_ = loaded;
                guard->pendingSavedOnAir_ = loadedOnAir;
                guard->hasPendingSavedState_ = true;
                if (obs_video_active()) {
                    guard->applySavedSlots();
                }
            },
            Qt::QueuedConnection);
    });
}

void DskEngine::onFrontendEvent(enum obs_frontend_event event, void *privateData)
{
    obs_inputswitcher::safeInvoke("DskEngine::onFrontendEvent", [&]() {
        auto *self = static_cast<DskEngine *>(privateData);
        if (!self || self->shutDown_.load(std::memory_order_acquire)) {
            return;
        }

        switch (event) {
        case OBS_FRONTEND_EVENT_FINISHED_LOADING:
        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED: {
            QPointer<DskEngine> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->applySavedSlots();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED: {
            QPointer<DskEngine> guard(self);
            QMetaObject::invokeMethod(
                self,
                [guard]() {
                    if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                        guard->validateSlots();
                    }
                },
                Qt::QueuedConnection);
            break;
        }

        case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP: {
            if (QThread::currentThread() == self->thread()) {
                self->clearAll(true);
            } else {
                QPointer<DskEngine> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard]() {
                        if (guard && !guard->shutDown_.load(std::memory_order_acquire)) {
                            guard->clearAll(true);
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;
        }

        case OBS_FRONTEND_EVENT_EXIT: {
            // Evita BlockingQueuedConnection que pode causar deadlock no encerramento do event loop Qt
            if (QThread::currentThread() == self->thread()) {
                self->releaseSlots();
            } else {
                QPointer<DskEngine> guard(self);
                QMetaObject::invokeMethod(
                    self,
                    [guard]() {
                        if (guard) {
                            guard->releaseSlots();
                        }
                    },
                    Qt::QueuedConnection);
            }
            break;
        }

        default:
            break;
        }
    });
}
