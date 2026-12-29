#include "core/AudioOutputRouter.hpp"
#include "core/I18n.hpp"
#include "core/SafeCallback.hpp"

#include <QMetaObject>
#include <QMutexLocker>
#include <QPointer>
#include <QTimer>

#include <util/base.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

#if defined(__linux__)
#include <pulse/pulseaudio.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <propkey.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ksmedia.h>
#endif

namespace {

constexpr uint32_t kRingCapacityFrames = 16384; // Potência de 2 (~341 ms a 48 kHz)
constexpr uint32_t kRingMask = kRingCapacityFrames - 1u;
constexpr uint32_t kTargetBufferedFrames = 2048; // ~42.7 ms (2x bloco OBS de 1024 frames)
constexpr uint32_t kMaxBufferedFrames = 4096;    // ~85.3 ms (4x bloco OBS — absorve jitter sem cortes)
#if defined(__linux__)
constexpr uint32_t kMinReqFrames = 512;          // ~10.7 ms
constexpr int kInitialReconnectDelayMs = 2000;
constexpr int kMaxReconnectDelayMs = 15000;
#endif

uint32_t sanitizeSampleRate(uint32_t sr) noexcept
{
#if defined(__linux__) && defined(PA_RATE_MAX)
    constexpr uint32_t kMaxRate = (PA_RATE_MAX < 384000u) ? static_cast<uint32_t>(PA_RATE_MAX) : 384000u;
#else
    constexpr uint32_t kMaxRate = 384000u;
#endif
    if (sr < 8000u || sr > kMaxRate) {
        return 48000u;
    }
    return sr;
}

inline float sanitizePcmSample(float sample) noexcept
{
    return std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
}

#if defined(__linux__)
QString busDisplayLabel(int busIdx)
{
    namespace i18n = obs_inputswitcher::i18n;
    switch (busIdx) {
    case 0:
        return i18n::tr("AudioBus.MasterShort");
    case 1:
        return i18n::tr("AudioBus.BusA");
    case 2:
        return i18n::tr("AudioBus.BusB");
    case 3:
        return i18n::tr("AudioBus.BusC");
    case 4:
        return i18n::tr("AudioBus.BusD");
    case 5:
        return i18n::tr("AudioBus.BusE");
    default:
        return i18n::tr("AudioBus.Generic");
    }
}
#endif

} // namespace

#if defined(__linux__)

struct AudioOutputRouter::Impl {
    struct BusSlot {
        int busIdx = 0;
        std::atomic<int> sourceBusIdx{0};
        bool isAuxMirror = false;
        bool isHeadphoneMonitor = false;
        bool isChannelMonitor = false;
        int auxSlotIdx = -1;
        AudioOutputRouter::Impl *owner = nullptr;
        QString desiredDeviceId;
        std::atomic<bool> active{false};
        std::atomic<bool> muted{false};
        std::atomic<uint32_t> writePos{0};
        std::atomic<uint32_t> readPos{0};
        std::vector<float> ringData;
        pa_stream *stream = nullptr;
    };

    explicit Impl(AudioOutputRouter *q) : parent(q)
    {
        for (int i = 0; i < AudioOutputRouter::kBusCount; ++i) {
            auto &slot = busSlots_[static_cast<size_t>(i)];
            slot.busIdx = i;
            slot.sourceBusIdx.store(i, std::memory_order_relaxed);
            slot.isAuxMirror = false;
            slot.owner = this;
            slot.ringData.assign(static_cast<size_t>(kRingCapacityFrames) * 2u, 0.0f);
        }
        for (int i = 0; i < AudioOutputRouter::kAuxVideoSlotCount; ++i) {
            auto &slot = auxSlots_[static_cast<size_t>(i)];
            slot.busIdx = 0;
            slot.sourceBusIdx.store(0, std::memory_order_relaxed);
            slot.isAuxMirror = true;
            slot.auxSlotIdx = i;
            slot.owner = this;
            slot.ringData.assign(static_cast<size_t>(kRingCapacityFrames) * 2u, 0.0f);
        }
    }

    template<typename Fn>
    void forEachSlot(Fn &&fn)
    {
        for (auto &slot : busSlots_) {
            fn(slot);
        }
        for (auto &slot : auxSlots_) {
            fn(slot);
        }
        for (auto &slot : monSlots_) {
            fn(slot);
        }
        for (auto &slot : channelMonSlots_) {
            fn(slot);
        }
    }

    ~Impl()
    {
        shutdown();
    }

    void initialize(uint32_t sr)
    {
        ensureMonitorSlotsInitialized();
        manualShutdown.store(false, std::memory_order_release);
        if (initialized) {
            setSampleRate(sr);
            return;
        }
        shuttingDown.store(false, std::memory_order_release);
        sampleRate = sanitizeSampleRate(sr);

        mainloop = pa_threaded_mainloop_new();
        if (!mainloop) {
            blog(LOG_ERROR, "[InputSwitcher] Failed to create pa_threaded_mainloop");
            return;
        }

        pa_mainloop_api *api = pa_threaded_mainloop_get_api(mainloop);
        context = pa_context_new(api, "InputSwitcher");
        if (!context) {
            blog(LOG_ERROR, "[InputSwitcher] Failed to create pa_context");
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
            return;
        }

        pa_context_set_state_callback(context, &Impl::onContextState, this);
        pa_context_set_subscribe_callback(context, &Impl::onContextSubscribe, this);

        if (pa_context_connect(context, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
            blog(LOG_WARNING, "[InputSwitcher] PulseAudio/PipeWire context connect failed: %s",
                 pa_strerror(pa_context_errno(context)));
            pa_context_set_state_callback(context, nullptr, nullptr);
            pa_context_set_subscribe_callback(context, nullptr, nullptr);
            pa_context_unref(context);
            context = nullptr;
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
            return;
        }

        pa_threaded_mainloop_lock(mainloop);
        if (pa_threaded_mainloop_start(mainloop) < 0) {
            pa_threaded_mainloop_unlock(mainloop);
            blog(LOG_ERROR, "[InputSwitcher] Failed to start PulseAudio mainloop");
            pa_context_set_state_callback(context, nullptr, nullptr);
            pa_context_set_subscribe_callback(context, nullptr, nullptr);
            pa_context_disconnect(context);
            pa_context_unref(context);
            context = nullptr;
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
            return;
        }

        initialized = true;
        pa_threaded_mainloop_unlock(mainloop);
    }

    void shutdownInternal(bool isManual)
    {
        if (isManual) {
            manualShutdown.store(true, std::memory_order_release);
        }
        if (!initialized && !mainloop) {
            return;
        }
        shuttingDown.store(true, std::memory_order_release);

        if (mainloop) {
            pa_threaded_mainloop_lock(mainloop);

            forEachSlot([this](BusSlot &slot) {
                destroyStreamLocked(slot);
            });

            if (sinkEnumOp) {
                pa_operation_cancel(sinkEnumOp);
                pa_operation_unref(sinkEnumOp);
                sinkEnumOp = nullptr;
            }

            if (context) {
                pa_context_set_state_callback(context, nullptr, nullptr);
                pa_context_set_subscribe_callback(context, nullptr, nullptr);
                pa_context_disconnect(context);
                pa_context_unref(context);
                context = nullptr;
            }
            contextReady = false;
            pa_threaded_mainloop_unlock(mainloop);

            pa_threaded_mainloop_stop(mainloop);
            pa_threaded_mainloop_free(mainloop);
            mainloop = nullptr;
        }

        initialized = false;
    }

    void shutdown()
    {
        shutdownInternal(true);
    }

    void scheduleReconnect()
    {
        if (!parent || manualShutdown.load(std::memory_order_acquire) || shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        if (reconnectScheduled.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const int delayMs = std::clamp(reconnectDelayMs.load(std::memory_order_relaxed),
                                       kInitialReconnectDelayMs,
                                       kMaxReconnectDelayMs);
        const int nextDelayMs = std::min(delayMs * 2, kMaxReconnectDelayMs);
        reconnectDelayMs.store(nextDelayMs, std::memory_order_relaxed);

        QPointer<AudioOutputRouter> guard(parent);
        QMetaObject::invokeMethod(
            parent,
            [guard, delayMs]() {
                if (!guard || !guard->impl_ || guard->impl_->manualShutdown.load(std::memory_order_acquire)) {
                    return;
                }
                QTimer::singleShot(delayMs, guard.data(), [guard]() {
                    if (!guard || !guard->impl_) {
                        return;
                    }
                    auto *impl = guard->impl_;
                    impl->reconnectScheduled.store(false, std::memory_order_release);
                    if (impl->manualShutdown.load(std::memory_order_acquire)) {
                        return;
                    }
                    const uint32_t sr = impl->sampleRate;
                    impl->shutdownInternal(false);
                    impl->initialize(sr);
                });
            },
            Qt::QueuedConnection);
    }

    void setSampleRate(uint32_t sr)
    {
        const uint32_t validSr = sanitizeSampleRate(sr);
        if (!mainloop) {
            sampleRate = validSr;
            return;
        }

        pa_threaded_mainloop_lock(mainloop);
        if (sampleRate != validSr) {
            sampleRate = validSr;
            forEachSlot([this](BusSlot &slot) {
                if (!slot.desiredDeviceId.isEmpty() && contextReady) {
                    reopenStreamLocked(slot);
                }
            });
        }
        pa_threaded_mainloop_unlock(mainloop);
    }

    void setBusDevice(int busIdx, const QString &deviceId)
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return;
        }

        bool stateChanged = false;
        if (mainloop) {
            pa_threaded_mainloop_lock(mainloop);
            auto &slot = busSlots_[static_cast<size_t>(busIdx)];
            if (slot.desiredDeviceId != deviceId) {
                slot.desiredDeviceId = deviceId;
                stateChanged = true;
            }
            if (deviceId.isEmpty()) {
                destroyStreamLocked(slot);
            } else if (contextReady) {
                reopenStreamLocked(slot);
            }
            pa_threaded_mainloop_unlock(mainloop);
        } else {
            auto &slot = busSlots_[static_cast<size_t>(busIdx)];
            if (slot.desiredDeviceId != deviceId) {
                slot.desiredDeviceId = deviceId;
                stateChanged = true;
            }
        }

        if (stateChanged) {
            emitQueuedRoutingChanged();
        }
    }

    void setBusMuted(int busIdx, bool muted)
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return;
        }
        busSlots_[static_cast<size_t>(busIdx)].muted.store(muted, std::memory_order_relaxed);
    }

    void setAuxVideoAudioTarget(int auxSlotIdx, int sourceBusIdx, const QString &deviceId)
    {
        if (auxSlotIdx < 0 || auxSlotIdx >= AudioOutputRouter::kAuxVideoSlotCount) {
            return;
        }
        const int clampedBus = std::clamp(sourceBusIdx, 0, AudioOutputRouter::kBusCount - 1);
        auto &slot = auxSlots_[static_cast<size_t>(auxSlotIdx)];
        slot.sourceBusIdx.store(clampedBus, std::memory_order_relaxed);

        if (mainloop) {
            pa_threaded_mainloop_lock(mainloop);
            const bool alreadyMatches = (slot.busIdx == clampedBus) &&
                (slot.desiredDeviceId == deviceId) &&
                (deviceId.isEmpty() ? (!slot.stream && !slot.active.load(std::memory_order_relaxed))
                                    : (slot.stream != nullptr && slot.active.load(std::memory_order_relaxed)));
            if (alreadyMatches) {
                pa_threaded_mainloop_unlock(mainloop);
                return;
            }
            slot.busIdx = clampedBus;
            slot.desiredDeviceId = deviceId;
            if (deviceId.isEmpty()) {
                destroyStreamLocked(slot);
            } else if (contextReady) {
                reopenStreamLocked(slot);
            }
            pa_threaded_mainloop_unlock(mainloop);
        } else {
            slot.busIdx = clampedBus;
            slot.desiredDeviceId = deviceId;
        }
    }

    void refreshDevices()
    {
        if (!mainloop) {
            return;
        }
        pa_threaded_mainloop_lock(mainloop);
        if (context && contextReady) {
            startSinkEnumLocked();
        }
        pa_threaded_mainloop_unlock(mainloop);
    }

    QString busDevice(int busIdx) const
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return {};
        }
        if (!mainloop) {
            return busSlots_[static_cast<size_t>(busIdx)].desiredDeviceId;
        }
        pa_threaded_mainloop_lock(mainloop);
        const QString dev = busSlots_[static_cast<size_t>(busIdx)].desiredDeviceId;
        pa_threaded_mainloop_unlock(mainloop);
        return dev;
    }

    // --- Métodos *Locked: exigem que pa_threaded_mainloop_lock já esteja adquirido ---

    void destroyStreamLocked(BusSlot &slot)
    {
        slot.active.store(false, std::memory_order_release);
        if (slot.stream) {
            pa_stream_set_write_callback(slot.stream, nullptr, nullptr);
            pa_stream_set_state_callback(slot.stream, nullptr, nullptr);
            pa_stream_disconnect(slot.stream);
            pa_stream_unref(slot.stream);
            slot.stream = nullptr;
        }
    }

    void reopenStreamLocked(BusSlot &slot)
    {
        destroyStreamLocked(slot);
        if (shuttingDown || !context || !contextReady || slot.desiredDeviceId.isEmpty()) {
            return;
        }

        const bool useSystemDefault = (slot.desiredDeviceId == QLatin1String(AudioOutputRouter::kDefaultDeviceId));
        if (!useSystemDefault) {
            QMutexLocker lock(&cacheMutex);
            const bool known = std::any_of(
                cachedDevices.cbegin(),
                cachedDevices.cend(),
                [&](const AudioOutputDeviceInfo &d) { return d.id == slot.desiredDeviceId; });
            if (!known) {
                return;
            }
        }

        // Mantém a invariante SPSC (apenas a thread de áudio do OBS escreve writePos):
        // descarta amostras acumuladas avançando readPos até writePos enquanto o stream está desconectado.
        const uint32_t currentWrite = slot.writePos.load(std::memory_order_acquire);
        slot.readPos.store(currentWrite, std::memory_order_release);

        pa_sample_spec ss{};
        ss.format = PA_SAMPLE_FLOAT32LE;
        ss.rate = sanitizeSampleRate(sampleRate);
        ss.channels = 2;
        if (!pa_sample_spec_valid(&ss)) {
            blog(LOG_WARNING, "[InputSwitcher] Invalid PulseAudio sample spec (rate=%u)", ss.rate);
            return;
        }

        pa_channel_map cm{};
        pa_channel_map_init_stereo(&cm);

        pa_proplist *props = pa_proplist_new();
        if (!props) {
            blog(LOG_WARNING, "[InputSwitcher] Failed to allocate pa_proplist for Bus %d", slot.busIdx);
            return;
        }
        const int labelBusIdx = slot.isAuxMirror ? slot.sourceBusIdx.load(std::memory_order_relaxed) : slot.busIdx;
        namespace i18n = obs_inputswitcher::i18n;
        QString streamTitle;
        if (slot.isChannelMonitor) {
            streamTitle = i18n::trFmt("AudioBus.StreamTitle.Headphones", i18n::tr("AudioBus.Generic"));
        } else if (slot.isHeadphoneMonitor) {
            streamTitle = i18n::trFmt("AudioBus.StreamTitle.Headphones", busDisplayLabel(labelBusIdx));
        } else if (slot.isAuxMirror) {
            streamTitle = i18n::trFmt("AudioBus.StreamTitle.VideoOutput", slot.auxSlotIdx + 1, busDisplayLabel(labelBusIdx));
        } else {
            streamTitle = i18n::trFmt("AudioBus.StreamTitle.Bus", busDisplayLabel(labelBusIdx));
        }
        const QByteArray streamNameUtf8 = streamTitle.toUtf8();
        pa_proplist_sets(props, PA_PROP_APPLICATION_NAME, "InputSwitcher");
        pa_proplist_sets(props, PA_PROP_MEDIA_NAME, streamNameUtf8.constData());
        pa_proplist_sets(props, PA_PROP_MEDIA_ROLE, "production");

        pa_stream *stream = pa_stream_new_with_proplist(context, streamNameUtf8.constData(), &ss, &cm, props);
        pa_proplist_free(props);
        if (!stream) {
            blog(LOG_WARNING, "[InputSwitcher] Failed to create output stream for Bus %d", slot.busIdx);
            return;
        }

        pa_stream_set_state_callback(stream, &Impl::onStreamState, &slot);
        pa_stream_set_write_callback(stream, &Impl::onStreamWrite, &slot);

        const uint32_t bytesPerFrame = static_cast<uint32_t>(sizeof(float) * 2u);
        pa_buffer_attr attr{};
        attr.maxlength = kMaxBufferedFrames * bytesPerFrame;
        attr.tlength = kTargetBufferedFrames * bytesPerFrame;
        attr.prebuf = 1024u * bytesPerFrame; // 1 bloco OBS (~21.3 ms) para iniciar sem estalos
        attr.minreq = kMinReqFrames * bytesPerFrame;
        attr.fragsize = static_cast<uint32_t>(-1);

        // Volume explícito em 100% e flags para impedir stream-restore de silenciar ou mover de volta
        pa_cvolume vol{};
        pa_cvolume_set(&vol, 2, PA_VOLUME_NORM);

        uint32_t rawFlags =
            PA_STREAM_ADJUST_LATENCY |
            PA_STREAM_AUTO_TIMING_UPDATE |
            PA_STREAM_INTERPOLATE_TIMING |
            PA_STREAM_START_UNMUTED;
        if (!useSystemDefault) {
            rawFlags |= PA_STREAM_DONT_MOVE;
        }
        const auto flags = static_cast<pa_stream_flags_t>(rawFlags);

        const QByteArray devUtf8 = useSystemDefault ? QByteArray() : slot.desiredDeviceId.toUtf8();
        const char *devArg = useSystemDefault ? nullptr : devUtf8.constData();

        if (pa_stream_connect_playback(stream, devArg, &attr, flags, &vol, nullptr) < 0) {
            blog(LOG_WARNING, "[InputSwitcher] Failed to connect Bus %d playback to '%s': %s",
                 slot.busIdx,
                 devArg ? devArg : "<default>",
                 pa_strerror(pa_context_errno(context)));
            pa_stream_set_write_callback(stream, nullptr, nullptr);
            pa_stream_set_state_callback(stream, nullptr, nullptr);
            pa_stream_unref(stream);
            return;
        }

        slot.stream = stream;
        slot.active.store(true, std::memory_order_release);
    }

    void startSinkEnumLocked()
    {
        if (!context || !contextReady || shuttingDown) {
            return;
        }
        if (sinkEnumOp) {
            pa_operation_cancel(sinkEnumOp);
            pa_operation_unref(sinkEnumOp);
            sinkEnumOp = nullptr;
        }
        pendingDevices.clear();
        sinkEnumOp = pa_context_get_sink_info_list(context, &Impl::onSinkInfo, this);
    }

    static void onContextState(pa_context *c, void *userdata)
    {
        obs_inputswitcher::safeInvoke("AudioOutputRouter::onContextState", [&]() {
            auto *self = static_cast<Impl *>(userdata);
            if (!self || self->shuttingDown.load(std::memory_order_acquire) || !c) {
                return;
            }
            const pa_context_state_t state = pa_context_get_state(c);
            if (state == PA_CONTEXT_READY) {
                self->contextReady = true;
                self->reconnectDelayMs.store(kInitialReconnectDelayMs, std::memory_order_relaxed);
                pa_operation *subOp = pa_context_subscribe(
                    c, PA_SUBSCRIPTION_MASK_SINK, nullptr, nullptr);
                if (subOp) {
                    pa_operation_unref(subOp);
                }
                self->startSinkEnumLocked();
                self->forEachSlot([self](BusSlot &slot) {
                    if (slot.desiredDeviceId == QLatin1String(AudioOutputRouter::kDefaultDeviceId) && !slot.stream) {
                        self->reopenStreamLocked(slot);
                    }
                });
            } else if (state == PA_CONTEXT_FAILED || state == PA_CONTEXT_TERMINATED) {
                self->contextReady = false;
                self->forEachSlot([self](BusSlot &slot) {
                    self->destroyStreamLocked(slot);
                });
                self->emitQueuedRoutingChanged();
                if (state == PA_CONTEXT_FAILED && !self->manualShutdown.load(std::memory_order_acquire)) {
                    blog(LOG_WARNING, "[InputSwitcher] PulseAudio/PipeWire context failed; scheduling reconnect");
                    self->scheduleReconnect();
                }
            }
        });
    }

    static void onContextSubscribe(pa_context *, pa_subscription_event_type_t t, uint32_t, void *userdata)
    {
        obs_inputswitcher::safeInvoke("AudioOutputRouter::onContextSubscribe", [&]() {
            auto *self = static_cast<Impl *>(userdata);
            if (!self || self->shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            const uint32_t facility = static_cast<uint32_t>(t) & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
            const uint32_t eventType = static_cast<uint32_t>(t) & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
            if (facility == PA_SUBSCRIPTION_EVENT_SINK &&
                (eventType == PA_SUBSCRIPTION_EVENT_NEW || eventType == PA_SUBSCRIPTION_EVENT_REMOVE)) {
                self->startSinkEnumLocked();
            }
        });
    }

    static void onSinkInfo(pa_context *, const pa_sink_info *info, int eol, void *userdata)
    {
        obs_inputswitcher::safeInvoke("AudioOutputRouter::onSinkInfo", [&]() {
            auto *self = static_cast<Impl *>(userdata);
            if (!self || self->shuttingDown.load(std::memory_order_acquire)) {
                return;
            }
            if (eol < 0) {
                if (self->sinkEnumOp) {
                    pa_operation_unref(self->sinkEnumOp);
                    self->sinkEnumOp = nullptr;
                }
                self->pendingDevices.clear();
                return;
            }
            if (eol > 0) {
                if (self->sinkEnumOp) {
                    pa_operation_unref(self->sinkEnumOp);
                    self->sinkEnumOp = nullptr;
                }

                bool changed = false;
                {
                    QMutexLocker lock(&self->cacheMutex);
                    if (self->cachedDevices.size() != self->pendingDevices.size()) {
                        changed = true;
                    } else {
                        for (size_t i = 0; i < self->pendingDevices.size(); ++i) {
                            if (self->cachedDevices[i].id != self->pendingDevices[i].id ||
                                self->cachedDevices[i].description != self->pendingDevices[i].description) {
                                changed = true;
                                break;
                            }
                        }
                    }
                    self->cachedDevices = self->pendingDevices;
                }

                // Conecta streams pendentes quando o dispositivo desejado estiver disponível ou desconecta se removido
                self->forEachSlot([self](BusSlot &slot) {
                    if (slot.desiredDeviceId.isEmpty() ||
                        slot.desiredDeviceId == QLatin1String(AudioOutputRouter::kDefaultDeviceId)) {
                        return;
                    }
                    const bool existsNow = std::any_of(
                        self->pendingDevices.cbegin(),
                        self->pendingDevices.cend(),
                        [&](const AudioOutputDeviceInfo &d) { return d.id == slot.desiredDeviceId; });
                    if (existsNow && (!slot.stream || !slot.active.load(std::memory_order_relaxed))) {
                        self->reopenStreamLocked(slot);
                    } else if (!existsNow && slot.stream) {
                        self->destroyStreamLocked(slot);
                        if (!slot.isAuxMirror && !slot.isHeadphoneMonitor) {
                            self->emitQueuedRoutingChanged();
                        }
                    }
                });

                if (changed) {
                    self->emitQueuedDevicesChanged();
                }
                return;
            }

            if (!info || !info->name) {
                return;
            }

            AudioOutputDeviceInfo dev;
            dev.id = QString::fromUtf8(info->name);
            dev.description = (info->description && *info->description)
                ? QString::fromUtf8(info->description)
                : dev.id;
            self->pendingDevices.push_back(std::move(dev));
        });
    }

    static void onStreamState(pa_stream *s, void *userdata)
    {
        obs_inputswitcher::safeInvoke("AudioOutputRouter::onStreamState", [&]() {
            auto *slot = static_cast<BusSlot *>(userdata);
            if (!slot || !slot->owner || slot->owner->shuttingDown.load(std::memory_order_acquire) || slot->stream != s) {
                return;
            }
            const pa_stream_state_t st = pa_stream_get_state(s);
            if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
                slot->owner->destroyStreamLocked(*slot);
                slot->owner->emitQueuedRoutingChanged();
            } else if (st == PA_STREAM_READY) {
                slot->active.store(true, std::memory_order_release);
                slot->owner->emitQueuedRoutingChanged();
            }
        });
    }

    static void onStreamWrite(pa_stream *s, size_t nbytes, void *userdata)
    {
        obs_inputswitcher::safeInvokeNoLog([&]() {
            auto *slot = static_cast<BusSlot *>(userdata);
            if (!slot || !slot->owner || slot->owner->shuttingDown.load(std::memory_order_acquire) || slot->stream != s) {
                return;
            }

            const uint32_t bytesPerFrame = static_cast<uint32_t>(sizeof(float) * 2u);
            size_t remainingBytes = nbytes;

            // Preenche integralmente nbytes para nunca travar a máquina de estados REQUEST do PipeWire/PulseAudio
            while (remainingBytes >= bytesPerFrame) {
                void *dstRaw = nullptr;
                size_t outBytes = remainingBytes;
                if (pa_stream_begin_write(s, &dstRaw, &outBytes) != 0 || !dstRaw) {
                    if (dstRaw) {
                        pa_stream_cancel_write(s);
                    }
                    break;
                }
                // PulseAudio/PipeWire pode retornar um buffer maior que remainingBytes; limita para evitar underflow unsigned
                outBytes = std::min(outBytes, remainingBytes);
                if (outBytes < bytesPerFrame) {
                    pa_stream_cancel_write(s);
                    break;
                }

                const uint32_t chunkFrames = static_cast<uint32_t>(outBytes / bytesPerFrame);
                const size_t exactBytes = static_cast<size_t>(chunkFrames) * bytesPerFrame;

                uint32_t w = slot->writePos.load(std::memory_order_acquire);
                uint32_t r = slot->readPos.load(std::memory_order_relaxed);
                uint32_t avail = w - r;

                // Controle anti-deriva: se acumular muito atraso, avança para manter baixa latência
                if (avail > kMaxBufferedFrames) {
                    r = w - kTargetBufferedFrames;
                    avail = kTargetBufferedFrames;
                }

                const bool muted = slot->muted.load(std::memory_order_relaxed);
                const uint32_t fromRing = std::min(chunkFrames, avail);
                auto *dst = static_cast<float *>(dstRaw);

                if (muted || fromRing == 0) {
                    std::memset(dst, 0, exactBytes);
                } else {
                    const uint32_t startIdx = r & kRingMask;
                    const uint32_t firstPart = std::min(fromRing, kRingCapacityFrames - startIdx);
                    std::memcpy(dst,
                                &slot->ringData[static_cast<size_t>(startIdx) * 2u],
                                static_cast<size_t>(firstPart) * bytesPerFrame);
                    if (firstPart < fromRing) {
                        const uint32_t secondPart = fromRing - firstPart;
                        std::memcpy(dst + static_cast<size_t>(firstPart) * 2u,
                                    slot->ringData.data(),
                                    static_cast<size_t>(secondPart) * bytesPerFrame);
                    }
                    if (fromRing < chunkFrames) {
                        const size_t tailBytes = static_cast<size_t>(chunkFrames - fromRing) * bytesPerFrame;
                        std::memset(dst + static_cast<size_t>(fromRing) * 2u, 0, tailBytes);
                    }
                }

                if (fromRing > 0) {
                    slot->readPos.store(r + fromRing, std::memory_order_release);
                }

                if (pa_stream_write(s, dstRaw, exactBytes, nullptr, 0, PA_SEEK_RELATIVE) < 0) {
                    break;
                }
                remainingBytes -= exactBytes;
            }
        });
    }

    void emitQueuedDevicesChanged()
    {
        if (!parent || shuttingDown) {
            return;
        }
        QPointer<AudioOutputRouter> guard(parent);
        QMetaObject::invokeMethod(
            parent,
            [guard]() {
                if (guard) {
                    emit guard->devicesChanged();
                }
            },
            Qt::QueuedConnection);
    }

    void ensureMonitorSlotsInitialized()
    {
        if (monSlotsInitialized) {
            return;
        }
        for (int i = 0; i < AudioOutputRouter::kBusCount; ++i) {
            auto &slot = monSlots_[static_cast<size_t>(i)];
            slot.busIdx = i;
            slot.sourceBusIdx.store(i, std::memory_order_relaxed);
            slot.isHeadphoneMonitor = true;
            slot.owner = this;
            slot.ringData.assign(kRingCapacityFrames * 2u, 0.0f);
        }
        for (int i = 0; i < AudioOutputRouter::kChannelMonSlotCount; ++i) {
            auto &slot = channelMonSlots_[static_cast<size_t>(i)];
            slot.busIdx = 0;
            slot.sourceBusIdx.store(0, std::memory_order_relaxed);
            slot.isHeadphoneMonitor = true;
            slot.isChannelMonitor = true;
            slot.auxSlotIdx = i;
            slot.owner = this;
            slot.ringData.assign(kRingCapacityFrames * 2u, 0.0f);
        }
        monSlotsInitialized = true;
    }

    void setChannelMonitorDevice(int slotIdx, const QString &deviceId)
    {
        if (slotIdx < 0 || slotIdx >= AudioOutputRouter::kChannelMonSlotCount) {
            return;
        }
        ensureMonitorSlotsInitialized();

        auto &slot = channelMonSlots_[static_cast<size_t>(slotIdx)];
        if (mainloop) {
            pa_threaded_mainloop_lock(mainloop);
            const bool alreadyMatches = (slot.desiredDeviceId == deviceId) &&
                (deviceId.isEmpty() ? (!slot.stream && !slot.active.load(std::memory_order_relaxed))
                                    : (slot.stream != nullptr && slot.active.load(std::memory_order_relaxed)));
            if (alreadyMatches) {
                pa_threaded_mainloop_unlock(mainloop);
                return;
            }
            slot.desiredDeviceId = deviceId;
            if (deviceId.isEmpty()) {
                destroyStreamLocked(slot);
            } else if (contextReady) {
                reopenStreamLocked(slot);
            }
            pa_threaded_mainloop_unlock(mainloop);
        } else {
            slot.desiredDeviceId = deviceId;
        }
    }

    void setBusHeadphoneMonitor(int busIdx, const QString &deviceId)
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return;
        }
        ensureMonitorSlotsInitialized();

        auto &slot = monSlots_[static_cast<size_t>(busIdx)];
        if (mainloop) {
            pa_threaded_mainloop_lock(mainloop);
            const bool alreadyMatches = (slot.desiredDeviceId == deviceId) &&
                (deviceId.isEmpty() ? (!slot.stream && !slot.active.load(std::memory_order_relaxed))
                                    : (slot.stream != nullptr && slot.active.load(std::memory_order_relaxed)));
            if (alreadyMatches) {
                pa_threaded_mainloop_unlock(mainloop);
                return;
            }
            slot.desiredDeviceId = deviceId;
            if (deviceId.isEmpty()) {
                destroyStreamLocked(slot);
            } else if (contextReady) {
                reopenStreamLocked(slot);
            }
            pa_threaded_mainloop_unlock(mainloop);
        } else {
            slot.desiredDeviceId = deviceId;
        }
    }

    void emitQueuedRoutingChanged()
    {
        if (!parent || shuttingDown) {
            return;
        }
        QPointer<AudioOutputRouter> guard(parent);
        QMetaObject::invokeMethod(
            parent,
            [guard]() {
                if (guard) {
                    emit guard->routingStateChanged();
                }
            },
            Qt::QueuedConnection);
    }

    AudioOutputRouter *parent = nullptr;
    pa_threaded_mainloop *mainloop = nullptr;
    pa_context *context = nullptr;
    pa_operation *sinkEnumOp = nullptr;
    bool initialized = false;
    bool contextReady = false;
    bool monSlotsInitialized = false;
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> manualShutdown{false};
    std::atomic<bool> reconnectScheduled{false};
    std::atomic<int> reconnectDelayMs{kInitialReconnectDelayMs};
    uint32_t sampleRate = 48000;

    std::array<BusSlot, AudioOutputRouter::kBusCount> busSlots_{};
    std::array<BusSlot, AudioOutputRouter::kAuxVideoSlotCount> auxSlots_{};
    std::array<BusSlot, AudioOutputRouter::kBusCount> monSlots_{};
    std::array<BusSlot, AudioOutputRouter::kChannelMonSlotCount> channelMonSlots_{};

    mutable QMutex cacheMutex;
    std::vector<AudioOutputDeviceInfo> cachedDevices;
    std::vector<AudioOutputDeviceInfo> pendingDevices;
};

#elif defined(_WIN32)

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

template <typename T>
inline void comRelease(T *&ptr)
{
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

class ComInitScope {
public:
    explicit ComInitScope(DWORD coinit)
    {
        const HRESULT hr = CoInitializeEx(nullptr, coinit);
        shouldUninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ComInitScope()
    {
        if (shouldUninit_) {
            CoUninitialize();
        }
    }
    ComInitScope(const ComInitScope &) = delete;
    ComInitScope &operator=(const ComInitScope &) = delete;

private:
    bool shouldUninit_ = false;
};

QString endpointFriendlyName(IMMDevice *device, const QString &fallbackId)
{
    if (!device) {
        return fallbackId;
    }
    IPropertyStore *props = nullptr;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &props)) || !props) {
        return fallbackId;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    QString name;
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        name = QString::fromWCharArray(pv.pwszVal).trimmed();
    }
    PropVariantClear(&pv);
    comRelease(props);
    return name.isEmpty() ? fallbackId : name;
}

} // namespace

struct AudioOutputRouter::Impl {
    class WasapiNotificationClient final : public IMMNotificationClient {
    public:
        explicit WasapiNotificationClient(Impl *owner) : owner_(owner) {}

        STDMETHODIMP QueryInterface(REFIID riid, void **ppvObject) override
        {
            if (!ppvObject) {
                return E_POINTER;
            }
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
                *ppvObject = static_cast<IMMNotificationClient *>(this);
                AddRef();
                return S_OK;
            }
            *ppvObject = nullptr;
            return E_NOINTERFACE;
        }

        STDMETHODIMP_(ULONG) AddRef() override
        {
            return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
        }

        STDMETHODIMP_(ULONG) Release() override
        {
            const LONG next = refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1;
            if (next == 0) {
                delete this;
            }
            return static_cast<ULONG>(std::max<LONG>(next, 0));
        }

        STDMETHODIMP OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override
        {
            (void)pwstrDeviceId;
            (void)dwNewState;
            scheduleNotify();
            return S_OK;
        }

        STDMETHODIMP OnDeviceAdded(LPCWSTR pwstrDeviceId) override
        {
            (void)pwstrDeviceId;
            scheduleNotify();
            return S_OK;
        }

        STDMETHODIMP OnDeviceRemoved(LPCWSTR pwstrDeviceId) override
        {
            (void)pwstrDeviceId;
            scheduleNotify();
            return S_OK;
        }

        STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR pwstrDefaultDeviceId) override
        {
            (void)role;
            (void)pwstrDefaultDeviceId;
            if (flow == eRender) {
                scheduleNotify();
            }
            return S_OK;
        }

        STDMETHODIMP OnPropertyValueChanged(LPCWSTR pwstrDeviceId, const PROPERTYKEY key) override
        {
            (void)pwstrDeviceId;
            (void)key;
            return S_OK;
        }

        void detachOwner()
        {
            owner_.store(nullptr, std::memory_order_release);
        }

    private:
        void scheduleNotify()
        {
            Impl *implPtr = owner_.load(std::memory_order_acquire);
            if (implPtr) {
                implPtr->scheduleQueuedRefresh();
            }
        }

        std::atomic<LONG> refCount_{1};
        std::atomic<Impl *> owner_{nullptr};
    };

    struct BusSlot {
        int busIdx = 0;
        std::atomic<int> sourceBusIdx{0};
        int auxSlotIdx = -1;
        bool isAuxMirror = false;
        bool isHeadphoneMonitor = false;
        bool isChannelMonitor = false;
        Impl *owner = nullptr;
        QString desiredDeviceId;
        std::atomic<bool> active{false};
        std::atomic<bool> muted{false};
        std::atomic<bool> workerStop{false};
        HANDLE stopEvent = nullptr;
        std::thread workerThread;

        std::atomic<uint32_t> writePos{0};
        std::atomic<uint32_t> readPos{0};
        std::vector<float> ringData;
    };

    explicit Impl(AudioOutputRouter *q) : parent(q)
    {
        for (int i = 0; i < AudioOutputRouter::kBusCount; ++i) {
            auto &slot = busSlots_[static_cast<size_t>(i)];
            slot.busIdx = i;
            slot.sourceBusIdx.store(i, std::memory_order_relaxed);
            slot.owner = this;
            slot.ringData.assign(kRingCapacityFrames * 2u, 0.0f);
        }
        for (int i = 0; i < AudioOutputRouter::kAuxVideoSlotCount; ++i) {
            auto &slot = auxSlots_[static_cast<size_t>(i)];
            slot.busIdx = 0;
            slot.sourceBusIdx.store(0, std::memory_order_relaxed);
            slot.isAuxMirror = true;
            slot.auxSlotIdx = i;
            slot.owner = this;
            slot.ringData.assign(kRingCapacityFrames * 2u, 0.0f);
        }
        ensureMonitorSlotsInitialized();
    }

    ~Impl()
    {
        shutdown();
    }

    void initialize(uint32_t rate)
    {
        sampleRate = sanitizeSampleRate(rate);
        if (initialized) {
            return;
        }
        shuttingDown.store(false, std::memory_order_release);
        comScope_ = std::make_unique<ComInitScope>(COINIT_APARTMENTTHREADED);

        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator_));
        if (SUCCEEDED(hr) && enumerator_) {
            notifyClient_ = new WasapiNotificationClient(this);
            hr = enumerator_->RegisterEndpointNotificationCallback(notifyClient_);
            if (FAILED(hr)) {
                blog(LOG_WARNING, "[InputSwitcher] WASAPI RegisterEndpointNotificationCallback failed (0x%08lx)",
                     static_cast<unsigned long>(hr));
            }
        } else {
            blog(LOG_WARNING, "[InputSwitcher] WASAPI MMDeviceEnumerator creation failed (0x%08lx)",
                 static_cast<unsigned long>(hr));
            comRelease(enumerator_);
        }

        initialized = true;
        refreshDevices();
        reopenAllConfiguredSlots();
    }

    void shutdown()
    {
        shuttingDown.store(true, std::memory_order_release);
        closeAllSlots();

        if (notifyClient_) {
            notifyClient_->detachOwner();
            if (enumerator_) {
                enumerator_->UnregisterEndpointNotificationCallback(notifyClient_);
            }
            notifyClient_->Release();
            notifyClient_ = nullptr;
        }
        comRelease(enumerator_);
        comScope_.reset();
        initialized = false;
    }

    void setSampleRate(uint32_t rate)
    {
        const uint32_t normalized = sanitizeSampleRate(rate);
        if (normalized == sampleRate) {
            return;
        }
        sampleRate = normalized;
        if (initialized && !shuttingDown.load(std::memory_order_acquire)) {
            closeAllSlots();
            reopenAllConfiguredSlots();
        }
    }

    void setBusDevice(int busIdx, const QString &deviceId)
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return;
        }
        bool stateChanged = false;
        {
            std::lock_guard<std::mutex> lock(slotsMutex_);
            auto &slot = busSlots_[static_cast<size_t>(busIdx)];
            const bool alreadyMatches = (slot.desiredDeviceId == deviceId) &&
                (deviceId.isEmpty() ? !slot.workerThread.joinable()
                                    : (slot.workerThread.joinable() && slot.active.load(std::memory_order_relaxed)));
            if (!alreadyMatches) {
                slot.desiredDeviceId = deviceId;
                stateChanged = true;
                if (deviceId.isEmpty()) {
                    closeSlotStreamLocked(slot);
                } else if (initialized && !shuttingDown.load(std::memory_order_acquire)) {
                    openSlotStreamLocked(slot);
                }
            }
        }
        if (stateChanged) {
            emitQueuedRoutingChanged();
        }
    }

    void setBusMuted(int busIdx, bool muted)
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return;
        }
        busSlots_[static_cast<size_t>(busIdx)].muted.store(muted, std::memory_order_relaxed);
    }

    void setAuxVideoAudioTarget(int auxSlotIdx, int sourceBusIdx, const QString &deviceId)
    {
        if (auxSlotIdx < 0 || auxSlotIdx >= AudioOutputRouter::kAuxVideoSlotCount) {
            return;
        }
        const int clampedBus = std::clamp(sourceBusIdx, 0, AudioOutputRouter::kBusCount - 1);
        std::lock_guard<std::mutex> lock(slotsMutex_);
        auto &slot = auxSlots_[static_cast<size_t>(auxSlotIdx)];
        slot.sourceBusIdx.store(clampedBus, std::memory_order_relaxed);

        const bool alreadyMatches = (slot.busIdx == clampedBus) &&
            (slot.desiredDeviceId == deviceId) &&
            (deviceId.isEmpty() ? !slot.workerThread.joinable()
                                : (slot.workerThread.joinable() && slot.active.load(std::memory_order_relaxed)));
        if (alreadyMatches) {
            return;
        }
        slot.busIdx = clampedBus;
        slot.desiredDeviceId = deviceId;
        if (deviceId.isEmpty()) {
            closeSlotStreamLocked(slot);
        } else if (initialized && !shuttingDown.load(std::memory_order_acquire)) {
            openSlotStreamLocked(slot);
        }
    }

    void setBusHeadphoneMonitor(int busIdx, const QString &deviceId)
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return;
        }
        ensureMonitorSlotsInitialized();
        std::lock_guard<std::mutex> lock(slotsMutex_);
        auto &slot = monSlots_[static_cast<size_t>(busIdx)];
        const bool alreadyMatches = (slot.desiredDeviceId == deviceId) &&
            (deviceId.isEmpty() ? !slot.workerThread.joinable()
                                : (slot.workerThread.joinable() && slot.active.load(std::memory_order_relaxed)));
        if (alreadyMatches) {
            return;
        }
        slot.desiredDeviceId = deviceId;
        if (deviceId.isEmpty()) {
            closeSlotStreamLocked(slot);
        } else if (initialized && !shuttingDown.load(std::memory_order_acquire)) {
            openSlotStreamLocked(slot);
        }
    }

    void setChannelMonitorDevice(int slotIdx, const QString &deviceId)
    {
        if (slotIdx < 0 || slotIdx >= AudioOutputRouter::kChannelMonSlotCount) {
            return;
        }
        ensureMonitorSlotsInitialized();
        std::lock_guard<std::mutex> lock(slotsMutex_);
        auto &slot = channelMonSlots_[static_cast<size_t>(slotIdx)];
        const bool alreadyMatches = (slot.desiredDeviceId == deviceId) &&
            (deviceId.isEmpty() ? !slot.workerThread.joinable()
                                : (slot.workerThread.joinable() && slot.active.load(std::memory_order_relaxed)));
        if (alreadyMatches) {
            return;
        }
        slot.desiredDeviceId = deviceId;
        if (deviceId.isEmpty()) {
            closeSlotStreamLocked(slot);
        } else if (initialized && !shuttingDown.load(std::memory_order_acquire)) {
            openSlotStreamLocked(slot);
        }
    }

    void refreshDevices()
    {
        refreshQueued.store(false, std::memory_order_release);
        if (shuttingDown.load(std::memory_order_acquire)) {
            return;
        }

        ComInitScope com(COINIT_APARTMENTTHREADED);
        IMMDeviceEnumerator *localEnum = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&localEnum))) ||
            !localEnum) {
            return;
        }

        QString defaultId;
        {
            IMMDevice *defDev = nullptr;
            if (SUCCEEDED(localEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, &defDev)) && defDev) {
                LPWSTR rawId = nullptr;
                if (SUCCEEDED(defDev->GetId(&rawId)) && rawId) {
                    defaultId = QString::fromWCharArray(rawId);
                    CoTaskMemFree(rawId);
                }
                comRelease(defDev);
            }
        }

        std::vector<AudioOutputDeviceInfo> nextDevices;
        IMMDeviceCollection *collection = nullptr;
        if (SUCCEEDED(localEnum->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) && collection) {
            UINT count = 0;
            if (SUCCEEDED(collection->GetCount(&count))) {
                nextDevices.reserve(count);
                for (UINT i = 0; i < count; ++i) {
                    IMMDevice *dev = nullptr;
                    if (FAILED(collection->Item(i, &dev)) || !dev) {
                        continue;
                    }
                    LPWSTR rawId = nullptr;
                    QString id;
                    if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
                        id = QString::fromWCharArray(rawId);
                        CoTaskMemFree(rawId);
                    }
                    if (!id.isEmpty()) {
                        AudioOutputDeviceInfo info;
                        info.id = id;
                        info.description = endpointFriendlyName(dev, id);
                        nextDevices.push_back(std::move(info));
                    }
                    comRelease(dev);
                }
            }
            comRelease(collection);
        }
        comRelease(localEnum);

        std::sort(nextDevices.begin(), nextDevices.end(), [&defaultId](const AudioOutputDeviceInfo &a, const AudioOutputDeviceInfo &b) {
            const bool aDef = (!defaultId.isEmpty() && a.id == defaultId);
            const bool bDef = (!defaultId.isEmpty() && b.id == defaultId);
            if (aDef != bDef) {
                return aDef;
            }
            return a.description.localeAwareCompare(b.description) < 0;
        });

        bool changed = false;
        {
            QMutexLocker lock(&cacheMutex);
            if (cachedDevices.size() != nextDevices.size()) {
                changed = true;
            } else {
                for (size_t i = 0; i < nextDevices.size(); ++i) {
                    if (cachedDevices[i].id != nextDevices[i].id ||
                        cachedDevices[i].description != nextDevices[i].description) {
                        changed = true;
                        break;
                    }
                }
            }
            cachedDevices = std::move(nextDevices);
        }

        reopenInactiveConfiguredSlots();

        if (changed) {
            emitQueuedDevicesChanged();
        }
    }

    QString busDevice(int busIdx) const
    {
        if (busIdx < 0 || busIdx >= AudioOutputRouter::kBusCount) {
            return {};
        }
        std::lock_guard<std::mutex> lock(slotsMutex_);
        return busSlots_[static_cast<size_t>(busIdx)].desiredDeviceId;
    }

    void scheduleQueuedRefresh()
    {
        if (!parent || shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        if (refreshQueued.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        QPointer<AudioOutputRouter> guard(parent);
        QMetaObject::invokeMethod(
            parent,
            [guard]() {
                if (guard) {
                    guard->refreshDevices();
                }
            },
            Qt::QueuedConnection);
    }

    void emitQueuedDevicesChanged()
    {
        if (!parent || shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        QPointer<AudioOutputRouter> guard(parent);
        QMetaObject::invokeMethod(
            parent,
            [guard]() {
                if (guard) {
                    emit guard->devicesChanged();
                }
            },
            Qt::QueuedConnection);
    }

    void emitQueuedRoutingChanged()
    {
        if (!parent || shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        QPointer<AudioOutputRouter> guard(parent);
        QMetaObject::invokeMethod(
            parent,
            [guard]() {
                if (guard) {
                    emit guard->routingStateChanged();
                }
            },
            Qt::QueuedConnection);
    }

    AudioOutputRouter *parent = nullptr;
    std::unique_ptr<ComInitScope> comScope_;
    IMMDeviceEnumerator *enumerator_ = nullptr;
    WasapiNotificationClient *notifyClient_ = nullptr;
    bool initialized = false;
    bool monSlotsInitialized = false;
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> refreshQueued{false};
    uint32_t sampleRate = 48000;

    mutable std::mutex slotsMutex_;
    std::array<BusSlot, AudioOutputRouter::kBusCount> busSlots_{};
    std::array<BusSlot, AudioOutputRouter::kAuxVideoSlotCount> auxSlots_{};
    std::array<BusSlot, AudioOutputRouter::kBusCount> monSlots_{};
    std::array<BusSlot, AudioOutputRouter::kChannelMonSlotCount> channelMonSlots_{};

    mutable QMutex cacheMutex;
    std::vector<AudioOutputDeviceInfo> cachedDevices;

private:
    void ensureMonitorSlotsInitialized()
    {
        if (monSlotsInitialized) {
            return;
        }
        for (int i = 0; i < AudioOutputRouter::kBusCount; ++i) {
            auto &slot = monSlots_[static_cast<size_t>(i)];
            slot.busIdx = i;
            slot.sourceBusIdx.store(i, std::memory_order_relaxed);
            slot.isHeadphoneMonitor = true;
            slot.owner = this;
            slot.ringData.assign(kRingCapacityFrames * 2u, 0.0f);
        }
        for (int i = 0; i < AudioOutputRouter::kChannelMonSlotCount; ++i) {
            auto &slot = channelMonSlots_[static_cast<size_t>(i)];
            slot.busIdx = 0;
            slot.sourceBusIdx.store(0, std::memory_order_relaxed);
            slot.isHeadphoneMonitor = true;
            slot.isChannelMonitor = true;
            slot.auxSlotIdx = i;
            slot.owner = this;
            slot.ringData.assign(kRingCapacityFrames * 2u, 0.0f);
        }
        monSlotsInitialized = true;
    }

    template <typename Fn>
    void forEachSlot(Fn &&fn)
    {
        for (auto &s : busSlots_) fn(s);
        for (auto &s : auxSlots_) fn(s);
        for (auto &s : monSlots_) fn(s);
        for (auto &s : channelMonSlots_) fn(s);
    }

    void closeSlotStreamLocked(BusSlot &slot)
    {
        slot.active.store(false, std::memory_order_release);
        slot.workerStop.store(true, std::memory_order_release);
        if (slot.stopEvent) {
            SetEvent(slot.stopEvent);
        }
        if (slot.workerThread.joinable()) {
            slot.workerThread.join();
        }
        if (slot.stopEvent) {
            CloseHandle(slot.stopEvent);
            slot.stopEvent = nullptr;
        }
    }

    void closeAllSlots()
    {
        std::lock_guard<std::mutex> lock(slotsMutex_);
        forEachSlot([this](BusSlot &slot) {
            closeSlotStreamLocked(slot);
        });
    }

    void reopenAllConfiguredSlots()
    {
        std::lock_guard<std::mutex> lock(slotsMutex_);
        forEachSlot([this](BusSlot &slot) {
            if (!slot.desiredDeviceId.isEmpty()) {
                openSlotStreamLocked(slot);
            }
        });
    }

    void reopenInactiveConfiguredSlots()
    {
        if (!initialized || shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        std::lock_guard<std::mutex> lock(slotsMutex_);
        forEachSlot([this](BusSlot &slot) {
            if (slot.desiredDeviceId.isEmpty()) {
                return;
            }
            if (!slot.active.load(std::memory_order_acquire)) {
                openSlotStreamLocked(slot);
            }
        });
    }

    void openSlotStreamLocked(BusSlot &slot)
    {
        closeSlotStreamLocked(slot);
        if (shuttingDown.load(std::memory_order_acquire) || !initialized || slot.desiredDeviceId.isEmpty()) {
            return;
        }

        const bool useSystemDefault = (slot.desiredDeviceId == QLatin1String(AudioOutputRouter::kDefaultDeviceId));
        if (!useSystemDefault) {
            QMutexLocker lock(&cacheMutex);
            const bool known = std::any_of(
                cachedDevices.cbegin(),
                cachedDevices.cend(),
                [&](const AudioOutputDeviceInfo &d) { return d.id == slot.desiredDeviceId; });
            if (!known) {
                return;
            }
        }

        const uint32_t currentWrite = slot.writePos.load(std::memory_order_acquire);
        slot.readPos.store(currentWrite, std::memory_order_release);

        slot.workerStop.store(false, std::memory_order_release);
        slot.stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!slot.stopEvent) {
            return;
        }

        slot.active.store(true, std::memory_order_release);
        const QString devCopy = slot.desiredDeviceId;
        const uint32_t rateCopy = sanitizeSampleRate(sampleRate);
        slot.workerThread = std::thread(&Impl::slotWorkerLoop, this, &slot, devCopy, rateCopy);
    }

    void slotWorkerLoop(BusSlot *slot, const QString deviceId, const uint32_t targetRate)
    {
        ComInitScope com(COINIT_MULTITHREADED);

        IMMDeviceEnumerator *devEnum = nullptr;
        IMMDevice *device = nullptr;
        IAudioClient *audioClient = nullptr;
        IAudioRenderClient *renderClient = nullptr;
        HANDLE audioEvent = nullptr;
        HANDLE mmcssHandle = nullptr;
        bool invalidated = false;

        do {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devEnum))) ||
                !devEnum) {
                break;
            }

            if (deviceId == QLatin1String(AudioOutputRouter::kDefaultDeviceId)) {
                if (FAILED(devEnum->GetDefaultAudioEndpoint(eRender, eMultimedia, &device))) {
                    devEnum->GetDefaultAudioEndpoint(eRender, eConsole, &device);
                }
            } else {
                const std::wstring wideId = deviceId.toStdWString();
                devEnum->GetDevice(wideId.c_str(), &device);
            }
            if (!device) {
                break;
            }

            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void **>(&audioClient))) ||
                !audioClient) {
                break;
            }

            WAVEFORMATEXTENSIBLE wf{};
            wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            wf.Format.nChannels = 2;
            wf.Format.nSamplesPerSec = targetRate;
            wf.Format.wBitsPerSample = 32;
            wf.Format.nBlockAlign = static_cast<WORD>((wf.Format.nChannels * wf.Format.wBitsPerSample) / 8);
            wf.Format.nAvgBytesPerSec = wf.Format.nSamplesPerSec * wf.Format.nBlockAlign;
            wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            wf.Samples.wValidBitsPerSample = 32;
            wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

            constexpr REFERENCE_TIME kBufferDuration = 200000; // 20 ms
            const DWORD baseConvFlags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            bool eventDriven = true;

            HRESULT initHr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | baseConvFlags,
                kBufferDuration,
                0,
                &wf.Format,
                nullptr);

            if (FAILED(initHr)) {
                comRelease(audioClient);
                if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                            reinterpret_cast<void **>(&audioClient))) ||
                    !audioClient) {
                    break;
                }
                eventDriven = false;
                initHr = audioClient->Initialize(
                    AUDCLNT_SHAREMODE_SHARED,
                    baseConvFlags,
                    kBufferDuration,
                    0,
                    &wf.Format,
                    nullptr);
            }

            if (FAILED(initHr)) {
                blog(LOG_WARNING, "[InputSwitcher] WASAPI IAudioClient::Initialize failed for Bus %d (0x%08lx)",
                     slot->busIdx,
                     static_cast<unsigned long>(initHr));
                break;
            }

            UINT32 bufferFrames = 0;
            if (FAILED(audioClient->GetBufferSize(&bufferFrames)) || bufferFrames == 0) {
                break;
            }

            if (eventDriven) {
                audioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (!audioEvent || FAILED(audioClient->SetEventHandle(audioEvent))) {
                    break;
                }
            }

            if (FAILED(audioClient->GetService(IID_PPV_ARGS(&renderClient))) || !renderClient) {
                break;
            }

            // Preenche buffer inicial com silêncio antes de iniciar o stream
            BYTE *initBuf = nullptr;
            if (SUCCEEDED(renderClient->GetBuffer(bufferFrames, &initBuf))) {
                renderClient->ReleaseBuffer(bufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            }

            DWORD taskIndex = 0;
            mmcssHandle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

            // Descarta acúmulo inicial mantendo latência <= kTargetBufferedFrames
            const uint32_t wStart = slot->writePos.load(std::memory_order_acquire);
            const uint32_t rStart = slot->readPos.load(std::memory_order_acquire);
            if ((wStart - rStart) > kTargetBufferedFrames) {
                slot->readPos.store(wStart - kTargetBufferedFrames, std::memory_order_release);
            }

            if (FAILED(audioClient->Start())) {
                break;
            }

            while (!slot->workerStop.load(std::memory_order_acquire)) {
                if (eventDriven) {
                    HANDLE waitHandles[2] = {slot->stopEvent, audioEvent};
                    const DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 100);
                    if (waitRes == WAIT_OBJECT_0 || slot->workerStop.load(std::memory_order_acquire)) {
                        break;
                    }
                } else {
                    if (WaitForSingleObject(slot->stopEvent, 10) == WAIT_OBJECT_0) {
                        break;
                    }
                }

                UINT32 padding = 0;
                const HRESULT padHr = audioClient->GetCurrentPadding(&padding);
                if (padHr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    invalidated = true;
                    break;
                }
                if (FAILED(padHr)) {
                    break;
                }

                const UINT32 available = (bufferFrames > padding) ? (bufferFrames - padding) : 0;
                if (available == 0) {
                    continue;
                }

                BYTE *dstRaw = nullptr;
                const HRESULT bufHr = renderClient->GetBuffer(available, &dstRaw);
                if (bufHr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    invalidated = true;
                    break;
                }
                if (FAILED(bufHr) || !dstRaw) {
                    break;
                }

                const bool isMuted = slot->muted.load(std::memory_order_acquire);
                const uint32_t w = slot->writePos.load(std::memory_order_acquire);
                uint32_t r = slot->readPos.load(std::memory_order_acquire);
                uint32_t ringAvail = w - r;
                if (ringAvail > kMaxBufferedFrames) {
                    r = w - kTargetBufferedFrames;
                    ringAvail = w - r;
                }

                const uint32_t fromRing = std::min<uint32_t>(available, ringAvail);
                if (isMuted) {
                    if (fromRing > 0) {
                        slot->readPos.store(r + fromRing, std::memory_order_release);
                    }
                    renderClient->ReleaseBuffer(available, AUDCLNT_BUFFERFLAGS_SILENT);
                } else if (fromRing == 0) {
                    renderClient->ReleaseBuffer(available, AUDCLNT_BUFFERFLAGS_SILENT);
                } else {
                    auto *dst = reinterpret_cast<float *>(dstRaw);
                    for (uint32_t i = 0; i < fromRing; ++i) {
                        const uint32_t idx = (r + i) & kRingMask;
                        const size_t base = static_cast<size_t>(idx) * 2u;
                        dst[static_cast<size_t>(i) * 2u] = slot->ringData[base];
                        dst[static_cast<size_t>(i) * 2u + 1u] = slot->ringData[base + 1u];
                    }
                    if (available > fromRing) {
                        std::memset(dst + static_cast<size_t>(fromRing) * 2u, 0,
                                    static_cast<size_t>(available - fromRing) * sizeof(float) * 2u);
                    }
                    slot->readPos.store(r + fromRing, std::memory_order_release);
                    renderClient->ReleaseBuffer(available, 0);
                }
            }

            audioClient->Stop();
        } while (false);

        if (mmcssHandle) {
            AvRevertMmThreadCharacteristics(mmcssHandle);
            mmcssHandle = nullptr;
        }
        if (audioEvent) {
            CloseHandle(audioEvent);
            audioEvent = nullptr;
        }
        comRelease(renderClient);
        comRelease(audioClient);
        comRelease(device);
        comRelease(devEnum);

        slot->active.store(false, std::memory_order_release);
        if (invalidated && !slot->workerStop.load(std::memory_order_acquire)) {
            emitQueuedRoutingChanged();
            scheduleQueuedRefresh();
        }
    }
};

#else

struct AudioOutputRouter::Impl {
    explicit Impl(AudioOutputRouter *q) : parent(q) {}
    void initialize(uint32_t) {}
    void shutdown() {}
    void setSampleRate(uint32_t) {}
    void setBusDevice(int, const QString &) {}
    void setBusMuted(int, bool) {}
    void setAuxVideoAudioTarget(int, int, const QString &) {}
    void setBusHeadphoneMonitor(int, const QString &) {}
    void setChannelMonitorDevice(int, const QString &) {}
    void refreshDevices() {}
    QString busDevice(int) const { return {}; }

    AudioOutputRouter *parent = nullptr;
    struct DummySlot {
        std::atomic<bool> active{false};
        std::atomic<bool> muted{false};
        std::atomic<uint32_t> writePos{0};
        std::atomic<uint32_t> readPos{0};
        std::vector<float> ringData;
    };
    std::array<DummySlot, AudioOutputRouter::kBusCount> busSlots_{};
    std::array<DummySlot, AudioOutputRouter::kBusCount> monSlots_{};
    mutable QMutex cacheMutex;
    std::vector<AudioOutputDeviceInfo> cachedDevices;
};

#endif

AudioOutputRouter::AudioOutputRouter(QObject *parent)
    : QObject(parent),
      impl_(new Impl(this))
{
}

AudioOutputRouter::~AudioOutputRouter()
{
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

void AudioOutputRouter::initialize(uint32_t sampleRate)
{
    sampleRate_ = sanitizeSampleRate(sampleRate);
    if (impl_) {
        impl_->initialize(sampleRate_);
    }
}

void AudioOutputRouter::shutdown()
{
    if (impl_) {
        impl_->shutdown();
    }
}

void AudioOutputRouter::setSampleRate(uint32_t sampleRate)
{
    sampleRate_ = sanitizeSampleRate(sampleRate);
    if (impl_) {
        impl_->setSampleRate(sampleRate_);
    }
}

std::vector<AudioOutputDeviceInfo> AudioOutputRouter::availableDevices() const
{
    if (!impl_) {
        return {};
    }
    QMutexLocker lock(&impl_->cacheMutex);
    return impl_->cachedDevices;
}

QString AudioOutputRouter::deviceDisplayName(const QString &deviceId) const
{
    namespace i18n = obs_inputswitcher::i18n;
    if (deviceId.isEmpty()) {
        return i18n::tr("Common.Disabled");
    }
    if (deviceId == QLatin1String(kDefaultDeviceId)) {
        return i18n::tr("Common.SystemDefault");
    }
    if (!impl_) {
        return deviceId;
    }
    QMutexLocker lock(&impl_->cacheMutex);
    for (const auto &d : impl_->cachedDevices) {
        if (d.id == deviceId) {
            return d.description;
        }
    }
    return deviceId;
}

void AudioOutputRouter::refreshDevices()
{
    if (impl_) {
        impl_->refreshDevices();
    }
}

QString AudioOutputRouter::busDevice(int busIdx) const
{
    return impl_ ? impl_->busDevice(busIdx) : QString();
}

void AudioOutputRouter::setBusDevice(int busIdx, const QString &deviceId)
{
    if (impl_) {
        impl_->setBusDevice(busIdx, deviceId);
    }
}

void AudioOutputRouter::setBusMuted(int busIdx, bool muted)
{
    if (impl_) {
        impl_->setBusMuted(busIdx, muted);
    }
}

void AudioOutputRouter::setAuxVideoAudioTarget(int auxSlotIdx, int sourceBusIdx, const QString &deviceId)
{
    if (impl_) {
        impl_->setAuxVideoAudioTarget(auxSlotIdx, sourceBusIdx, deviceId);
    }
}

void AudioOutputRouter::clearAuxVideoAudioTarget(int auxSlotIdx)
{
    if (impl_) {
        impl_->setAuxVideoAudioTarget(auxSlotIdx, 0, QString());
    }
}

void AudioOutputRouter::setBusHeadphoneMonitor(int busIdx, const QString &deviceId)
{
    if (impl_) {
        impl_->setBusHeadphoneMonitor(busIdx, deviceId);
    }
}

void AudioOutputRouter::setChannelMonitorDevice(int slotIdx, const QString &deviceId)
{
    if (impl_) {
        impl_->setChannelMonitorDevice(slotIdx, deviceId);
    }
}

bool AudioOutputRouter::isBusActive(int busIdx) const
{
    if (!impl_ || busIdx < 0 || busIdx >= kBusCount) {
        return false;
    }
    return impl_->busSlots_[static_cast<size_t>(busIdx)].active.load(std::memory_order_acquire);
}

void AudioOutputRouter::pushBusAudio(int busIdx, const float *left, const float *right, uint32_t frames)
{
    if (!impl_ || busIdx < 0 || busIdx >= kBusCount || !left || frames == 0) {
        return;
    }
#if defined(__linux__) || defined(_WIN32)
    const float *rChan = right ? right : left;
    auto pushToRing = [left, rChan, frames](Impl::BusSlot &slot) {
        if (!slot.active.load(std::memory_order_acquire)) {
            return;
        }
        const uint32_t w = slot.writePos.load(std::memory_order_relaxed);
        const uint32_t r = slot.readPos.load(std::memory_order_acquire);
        const uint32_t used = w - r;
        const uint32_t freeFrames = (used < kRingCapacityFrames) ? (kRingCapacityFrames - used) : 0u;
        const uint32_t toWrite = std::min(frames, freeFrames);
        if (toWrite == 0) {
            return;
        }

        for (uint32_t i = 0; i < toWrite; ++i) {
            const uint32_t idx = (w + i) & kRingMask;
            const size_t base = static_cast<size_t>(idx) * 2u;
            slot.ringData[base] = sanitizePcmSample(left[i]);
            slot.ringData[base + 1u] = sanitizePcmSample(rChan[i]);
        }

        slot.writePos.store(w + toWrite, std::memory_order_release);
    };

    auto &primarySlot = impl_->busSlots_[static_cast<size_t>(busIdx)];
    pushToRing(primarySlot);

    if (!primarySlot.muted.load(std::memory_order_relaxed)) {
        for (auto &auxSlot : impl_->auxSlots_) {
            if (auxSlot.sourceBusIdx.load(std::memory_order_relaxed) == busIdx) {
                pushToRing(auxSlot);
            }
        }
    }
#else
    (void)right;
    (void)frames;
#endif
}

void AudioOutputRouter::pushBusMonitorAudio(int busIdx, const float *left, const float *right, uint32_t frames)
{
    if (!impl_ || busIdx < 0 || busIdx >= kBusCount || !left || frames == 0) {
        return;
    }
#if defined(__linux__) || defined(_WIN32)
    auto &monSlot = impl_->monSlots_[static_cast<size_t>(busIdx)];
    if (!monSlot.active.load(std::memory_order_acquire)) {
        return;
    }
    const float *rChan = right ? right : left;
    const uint32_t w = monSlot.writePos.load(std::memory_order_relaxed);
    const uint32_t r = monSlot.readPos.load(std::memory_order_acquire);
    const uint32_t used = w - r;
    const uint32_t freeFrames = (used < kRingCapacityFrames) ? (kRingCapacityFrames - used) : 0u;
    const uint32_t toWrite = std::min(frames, freeFrames);
    if (toWrite == 0) {
        return;
    }

    for (uint32_t i = 0; i < toWrite; ++i) {
        const uint32_t idx = (w + i) & kRingMask;
        const size_t base = static_cast<size_t>(idx) * 2u;
        monSlot.ringData[base] = sanitizePcmSample(left[i]);
        monSlot.ringData[base + 1u] = sanitizePcmSample(rChan[i]);
    }

    monSlot.writePos.store(w + toWrite, std::memory_order_release);
#else
    (void)right;
    (void)frames;
#endif
}

void AudioOutputRouter::pushChannelMonitorAudio(int slotIdx, const float *left, const float *right, uint32_t frames)
{
    if (!impl_ || slotIdx < 0 || slotIdx >= kChannelMonSlotCount || !left || frames == 0) {
        return;
    }
#if defined(__linux__) || defined(_WIN32)
    auto &slot = impl_->channelMonSlots_[static_cast<size_t>(slotIdx)];
    if (!slot.active.load(std::memory_order_acquire)) {
        return;
    }
    const float *rChan = right ? right : left;
    const uint32_t w = slot.writePos.load(std::memory_order_relaxed);
    const uint32_t r = slot.readPos.load(std::memory_order_acquire);
    const uint32_t used = w - r;
    const uint32_t freeFrames = (used < kRingCapacityFrames) ? (kRingCapacityFrames - used) : 0u;
    const uint32_t toWrite = std::min(frames, freeFrames);
    if (toWrite == 0) {
        return;
    }

    for (uint32_t i = 0; i < toWrite; ++i) {
        const uint32_t idx = (w + i) & kRingMask;
        const size_t base = static_cast<size_t>(idx) * 2u;
        slot.ringData[base] = sanitizePcmSample(left[i]);
        slot.ringData[base + 1u] = sanitizePcmSample(rChan[i]);
    }

    slot.writePos.store(w + toWrite, std::memory_order_release);
#else
    (void)right;
    (void)frames;
#endif
}
