#pragma once

#include <QHash>
#include <QMetaType>
#include <QObject>
#include <QString>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

enum class MidiMessageType : int {
    Note = 0,
    ControlChange = 1,
    PitchBend = 2,
};

struct MidiPortInfo {
    QString id;          // Persistent key "<clientName>:<portName>"
    QString displayName; // Human-readable label
    int clientId = -1;
    int portId = -1;
    bool canRead = false;  // Device -> InputSwitcher
    bool canWrite = false; // InputSwitcher -> Device (LED feedback)
};

struct MidiMessage {
    QString portId;
    MidiMessageType type = MidiMessageType::Note;
    int channel = 1; // 1..16
    int number = 0;  // 0..127 (0 for PitchBend)
    int value = 0;   // 0..127 (Note/CC) or 0..16383 (PitchBend)
    float normalizedValue = 0.0f; // 0.0f..1.0f
    bool pressed = false;
    bool released = false;

    bool isContinuous() const
    {
        return type == MidiMessageType::ControlChange || type == MidiMessageType::PitchBend;
    }
};

Q_DECLARE_METATYPE(MidiMessage)

class MidiController : public QObject {
    Q_OBJECT

public:
    explicit MidiController(QObject *parent = nullptr);
    ~MidiController() override;

    void initialize();
    void shutdown();

    bool isBackendAvailable() const;
    bool isMidiAllowedByLicense() const;

    void refreshPorts();
    std::vector<MidiPortInfo> inputPorts() const;
    std::vector<MidiPortInfo> outputPorts() const;

    QString defaultInputPort() const;
    void setDefaultInputPort(const QString &portId);

    QString defaultOutputPort() const;
    void setDefaultOutputPort(const QString &portId);

    int connectedInputCount() const;
    int connectedOutputCount() const;

    void sendFeedback(const QString &portId,
                      MidiMessageType type,
                      int channel,
                      int number,
                      int value,
                      bool force = false,
                      bool trackForShutdown = true);
    void sendContinuousFeedback(const QString &portId,
                                MidiMessageType type,
                                int channel,
                                int number,
                                float normalizedValue,
                                bool force = false);
    void clearFeedbackCache();
    void turnOffAllManagedLeds();

    static QString formatMidiBinding(MidiMessageType type, int channel, int number);

signals:
    void devicesChanged();
    void midiInputReceived(const MidiMessage &message);
    void midiActivity(const QString &summary);

private:
    struct LedTarget {
        QString portId;
        MidiMessageType type = MidiMessageType::Note;
        int channel = 1;
        int number = 0;
    };

    void loadPreferences();
    void savePreferences() const;

#ifdef HAS_ALSA_MIDI
    void refreshPortsLocked();
    void workerLoop();
    void wakeWorker();
    bool findOutputAddressLocked(const QString &portId, int &clientOut, int &portOut) const;
    bool sendMidiEventLocked(const QString &portId,
                             MidiMessageType type,
                             int channel,
                             int number,
                             int value);

    void *seqHandle_ = nullptr; // snd_seq_t *
    int ownClientId_ = -1;
    int ownPortId_ = -1;
    int wakeupPipe_[2] = {-1, -1};
    std::thread workerThread_;
    std::atomic<bool> running_{false};
    QHash<quint32, QString> addrToPortId_;
    QHash<QString, int> lastCcValues_;
#elif defined(HAS_WINMM_MIDI)
    struct WinMmContext;
    void refreshPortsLocked();
    void closeHandlesLocked();
    void workerLoop();
    bool sendMidiEventLocked(const QString &portId,
                             MidiMessageType type,
                             int channel,
                             int number,
                             int value);

    WinMmContext *winMmState_ = nullptr;
    std::thread workerThread_;
    std::atomic<bool> running_{false};
    QHash<QString, int> lastCcValues_;
#endif

    mutable std::mutex seqMutex_;
    mutable std::mutex stateMutex_;

    std::vector<MidiPortInfo> inputPorts_;
    std::vector<MidiPortInfo> outputPorts_;
    QString defaultInputPort_;
    QString defaultOutputPort_;

    QHash<QString, int> lastSentValues_;
    QHash<QString, LedTarget> managedLedTargets_;

    bool initialized_ = false;
    std::atomic<bool> shutDown_{false};
};
