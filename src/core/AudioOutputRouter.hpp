#pragma once

#include <QMutex>
#include <QObject>
#include <QString>

#include <cstdint>
#include <vector>

struct AudioOutputDeviceInfo {
    QString id;
    QString description;
};

class AudioOutputRouter : public QObject {
    Q_OBJECT

public:
    static constexpr int kBusCount = 6;
    static constexpr int kAuxVideoSlotCount = 16;
    static constexpr int kChannelMonSlotCount = 4;
    static constexpr const char *kDefaultDeviceId = "__default__";

    explicit AudioOutputRouter(QObject *parent = nullptr);
    ~AudioOutputRouter() override;

    void initialize(uint32_t sampleRate);
    void shutdown();
    void setSampleRate(uint32_t sampleRate);
    uint32_t sampleRate() const { return sampleRate_; }

    std::vector<AudioOutputDeviceInfo> availableDevices() const;
    QString deviceDisplayName(const QString &deviceId) const;
    void refreshDevices();

    QString busDevice(int busIdx) const;
    void setBusDevice(int busIdx, const QString &deviceId);
    void setBusMuted(int busIdx, bool muted);
    bool isBusActive(int busIdx) const;

    // Espelhamento simultâneo e independente de áudio de um Bus para Saídas de Vídeo (ex.: TV HDMI)
    void setAuxVideoAudioTarget(int auxSlotIdx, int sourceBusIdx, const QString &deviceId);
    void clearAuxVideoAudioTarget(int auxSlotIdx);

    // Monitoramento de Bus diretamente nos fones (Solo = AFL pós-fader | MON = PFL pré-fader)
    void setBusHeadphoneMonitor(int busIdx, const QString &deviceId);

    // Monitoramento direto de canal (Solo / Monitor pré-Bus nos fones, baixa latência)
    void setChannelMonitorDevice(int slotIdx, const QString &deviceId);

    // Chamado diretamente pela thread de áudio do OBS (lock-free, sem alocação)
    void pushBusAudio(int busIdx, const float *left, const float *right, uint32_t frames);
    void pushBusMonitorAudio(int busIdx, const float *left, const float *right, uint32_t frames);
    void pushChannelMonitorAudio(int slotIdx, const float *left, const float *right, uint32_t frames);

signals:
    void devicesChanged();
    void routingStateChanged();

private:
    struct Impl;
    Impl *impl_ = nullptr;
    uint32_t sampleRate_ = 48000;
};
