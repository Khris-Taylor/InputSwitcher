#include "core/MidiController.hpp"

#include "core/I18n.hpp"
#include "core/LicenseGate.hpp"
#include "core/LicenseManager.hpp"
#include "core/SafeCallback.hpp"

#include <QMetaObject>
#include <QPointer>
#include <QSettings>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>
#include <util/base.h>

#ifdef HAS_ALSA_MIDI
#include <alsa/asoundlib.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#elif defined(HAS_WINMM_MIDI)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <condition_variable>
#include <memory>
#include <vector>
#endif

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "InputSwitcher";
constexpr const char *kKeyDefaultInputPort = "midi/defaultInputPort";
constexpr const char *kKeyDefaultOutputPort = "midi/defaultOutputPort";

bool checkMidiControllerEntitlement(const obs_inputswitcher::license_gate::LicenseCapabilityProof &proof)
{
    namespace lg = obs_inputswitcher::license_gate;
    std::array<uint8_t, 32> pub{};
    if (proof.hasTestPublicKeyOverride) {
        pub = proof.testPublicKeyOverride;
    } else {
        for (size_t i = 0; i < 8; ++i) {
            pub[8 + i] = static_cast<uint8_t>(lg::detail::kPubPart1[i] ^ lg::detail::kMaskPart1[i]);
            pub[16 + i] = static_cast<uint8_t>(lg::detail::kPubPart2[i] ^ lg::detail::kMaskPart2[i]);
            pub[i] = static_cast<uint8_t>(lg::detail::kPubPart0[i] ^ lg::detail::kMaskPart0[i]);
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

QString ledCacheKey(const QString &portId, MidiMessageType type, int channel, int number)
{
    return QStringLiteral("%1|%2|%3|%4")
        .arg(portId)
        .arg(static_cast<int>(type))
        .arg(channel)
        .arg(number);
}

#ifdef HAS_ALSA_MIDI
quint32 packSeqAddr(int client, int port)
{
    return (static_cast<quint32>(client & 0xFFFF) << 16) | static_cast<quint32>(port & 0xFFFF);
}
#endif

#if defined(HAS_ALSA_MIDI) || defined(HAS_WINMM_MIDI)
QString ccStateKey(const QString &portId, int channel, int number)
{
    return QStringLiteral("%1|%2|%3").arg(portId).arg(channel).arg(number);
}
#endif

#ifdef HAS_WINMM_MIDI
struct WinMmRxPacket {
    QString portId;
    DWORD rawMsg = 0;
};

struct WinMmInSlot {
    HMIDIIN handle = nullptr;
    UINT deviceId = 0;
    QString portId;
    std::mutex *rxMutex = nullptr;
    std::condition_variable *rxCv = nullptr;
    std::vector<WinMmRxPacket> *rxQueue = nullptr;
};

struct WinMmOutSlot {
    HMIDIOUT handle = nullptr;
    UINT deviceId = 0;
    QString portId;
};

void CALLBACK winMmInCallback(HMIDIIN hMidiIn,
                              UINT wMsg,
                              DWORD_PTR dwInstance,
                              DWORD_PTR dwParam1,
                              DWORD_PTR dwParam2)
{
    (void)hMidiIn;
    (void)dwParam2;
    if (wMsg != MIM_DATA) {
        return;
    }
    auto *slot = reinterpret_cast<WinMmInSlot *>(dwInstance);
    if (!slot || !slot->rxMutex || !slot->rxCv || !slot->rxQueue) {
        return;
    }
    const DWORD raw = static_cast<DWORD>(dwParam1);
    const DWORD statusHi = raw & 0xF0u;
    if (statusHi != 0x80u && statusHi != 0x90u && statusHi != 0xB0u && statusHi != 0xE0u) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(*slot->rxMutex);
        slot->rxQueue->push_back(WinMmRxPacket{slot->portId, raw});
    }
    slot->rxCv->notify_one();
}

std::vector<QString> currentInputSignature()
{
    const UINT count = midiInGetNumDevs();
    std::vector<QString> sig;
    sig.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        MIDIINCAPSW caps{};
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            sig.push_back(QString::fromWCharArray(caps.szPname).trimmed());
        } else {
            sig.push_back(QStringLiteral("IN#%1").arg(i));
        }
    }
    return sig;
}

std::vector<QString> currentOutputSignature()
{
    const UINT count = midiOutGetNumDevs();
    std::vector<QString> sig;
    sig.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            if (caps.wTechnology == MOD_SWSYNTH) {
                continue;
            }
            sig.push_back(QString::fromWCharArray(caps.szPname).trimmed());
        } else {
            sig.push_back(QStringLiteral("OUT#%1").arg(i));
        }
    }
    return sig;
}
#endif

} // namespace

#ifdef HAS_WINMM_MIDI
struct MidiController::WinMmContext {
    std::vector<std::unique_ptr<WinMmInSlot>> inSlots;
    std::vector<WinMmOutSlot> outSlots;
    std::vector<QString> lastInSig;
    std::vector<QString> lastOutSig;
    std::mutex rxMutex;
    std::condition_variable rxCv;
    std::vector<WinMmRxPacket> rxQueue;
};
#endif

MidiController::MidiController(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<MidiMessage>("MidiMessage");
    loadPreferences();
}

MidiController::~MidiController()
{
    shutdown();
}

void MidiController::loadPreferences()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    std::lock_guard<std::mutex> lock(stateMutex_);
    defaultInputPort_ = settings.value(QString::fromLatin1(kKeyDefaultInputPort)).toString();
    defaultOutputPort_ = settings.value(QString::fromLatin1(kKeyDefaultOutputPort)).toString();
}

void MidiController::savePreferences() const
{
    QString inPort;
    QString outPort;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        inPort = defaultInputPort_;
        outPort = defaultOutputPort_;
    }
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kKeyDefaultInputPort), inPort);
    settings.setValue(QString::fromLatin1(kKeyDefaultOutputPort), outPort);
}

bool MidiController::isBackendAvailable() const
{
#ifdef HAS_ALSA_MIDI
    std::lock_guard<std::mutex> lock(seqMutex_);
    return seqHandle_ != nullptr;
#elif defined(HAS_WINMM_MIDI)
    std::lock_guard<std::mutex> lock(seqMutex_);
    return winMmState_ != nullptr;
#else
    return false;
#endif
}

QString MidiController::formatMidiBinding(MidiMessageType type, int channel, int number)
{
    const int ch = std::clamp(channel, 1, 16);
    const int num = std::clamp(number, 0, 127);
    if (type == MidiMessageType::PitchBend) {
        return QStringLiteral("CH%1 \u2022 PB").arg(ch);
    }
    if (type == MidiMessageType::ControlChange) {
        return QStringLiteral("CH%1 \u2022 CC%2").arg(ch).arg(num);
    }
    return QStringLiteral("CH%1 \u2022 N%2").arg(ch).arg(num);
}

void MidiController::initialize()
{
    if (initialized_ || shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    initialized_ = true;

#ifdef HAS_ALSA_MIDI
    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        snd_seq_t *seq = nullptr;
        const int openRc = snd_seq_open(&seq, "default", SND_SEQ_OPEN_DUPLEX, SND_SEQ_NONBLOCK);
        if (openRc < 0 || !seq) {
            blog(LOG_WARNING,
                 "[InputSwitcher] ALSA MIDI sequencer unavailable (%d: %s)",
                 openRc,
                 snd_strerror(openRc));
            return;
        }

        snd_seq_set_client_name(seq, "InputSwitcher MIDI");
        const int clientId = snd_seq_client_id(seq);
        const int portId = snd_seq_create_simple_port(
            seq,
            "Control",
            SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ |
                SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
            SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
        if (portId < 0) {
            blog(LOG_WARNING,
                 "[InputSwitcher] Failed to create ALSA MIDI port (%d: %s)",
                 portId,
                 snd_strerror(portId));
            snd_seq_close(seq);
            return;
        }

        // Subscribe to ALSA sequencer hotplug announcements
        snd_seq_connect_from(seq, portId, SND_SEQ_CLIENT_SYSTEM, SND_SEQ_PORT_SYSTEM_ANNOUNCE);

        if (pipe(wakeupPipe_) == 0) {
            for (int fd : wakeupPipe_) {
                const int flags = fcntl(fd, F_GETFL, 0);
                if (flags >= 0) {
                    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
                }
                const int fdFlags = fcntl(fd, F_GETFD, 0);
                if (fdFlags >= 0) {
                    fcntl(fd, F_SETFD, fdFlags | FD_CLOEXEC);
                }
            }
        } else {
            wakeupPipe_[0] = -1;
            wakeupPipe_[1] = -1;
        }

        seqHandle_ = seq;
        ownClientId_ = clientId;
        ownPortId_ = portId;
        refreshPortsLocked();

        running_.store(true, std::memory_order_release);
        workerThread_ = std::thread(&MidiController::workerLoop, this);

        blog(LOG_INFO,
             "[InputSwitcher] ALSA MIDI sequencer ready (client %d:%d, %zu inputs, %zu outputs)",
             ownClientId_,
             ownPortId_,
             inputPorts_.size(),
             outputPorts_.size());
    }
    emit devicesChanged();
#elif defined(HAS_WINMM_MIDI)
    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        if (!winMmState_) {
            winMmState_ = new WinMmContext();
        }
        refreshPortsLocked();

        running_.store(true, std::memory_order_release);
        workerThread_ = std::thread(&MidiController::workerLoop, this);

        blog(LOG_INFO,
             "[InputSwitcher] Windows WinMM MIDI ready (%zu inputs, %zu outputs)",
             inputPorts_.size(),
             outputPorts_.size());
    }
    emit devicesChanged();
#endif
}

void MidiController::shutdown()
{
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    shutDown_.store(true, std::memory_order_release);

    turnOffAllManagedLeds();

#ifdef HAS_ALSA_MIDI
    running_.store(false, std::memory_order_release);
    wakeWorker();
    if (workerThread_.joinable()) {
        workerThread_.join();
    }

    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        if (seqHandle_) {
            snd_seq_close(static_cast<snd_seq_t *>(seqHandle_));
            seqHandle_ = nullptr;
        }
        ownClientId_ = -1;
        ownPortId_ = -1;
        for (int &fd : wakeupPipe_) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
            }
        }
    }
#elif defined(HAS_WINMM_MIDI)
    running_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        if (winMmState_) {
            std::lock_guard<std::mutex> rxLock(winMmState_->rxMutex);
            winMmState_->rxCv.notify_all();
        }
    }
    if (workerThread_.joinable()) {
        workerThread_.join();
    }

    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        if (winMmState_) {
            closeHandlesLocked();
            delete winMmState_;
            winMmState_ = nullptr;
        }
    }
#endif

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        inputPorts_.clear();
        outputPorts_.clear();
        lastSentValues_.clear();
        managedLedTargets_.clear();
    }
    initialized_ = false;
}

void MidiController::refreshPorts()
{
#ifdef HAS_ALSA_MIDI
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    bool hasSeq = false;
    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        if (seqHandle_) {
            refreshPortsLocked();
            hasSeq = true;
        }
    }
    clearFeedbackCache();
    if (hasSeq) {
        emit devicesChanged();
    }
#elif defined(HAS_WINMM_MIDI)
    if (shutDown_.load(std::memory_order_acquire)) {
        return;
    }
    bool hasBackend = false;
    {
        std::lock_guard<std::mutex> lock(seqMutex_);
        if (winMmState_) {
            refreshPortsLocked();
            hasBackend = true;
        }
    }
    clearFeedbackCache();
    if (hasBackend) {
        emit devicesChanged();
    }
#endif
}

std::vector<MidiPortInfo> MidiController::inputPorts() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return inputPorts_;
}

std::vector<MidiPortInfo> MidiController::outputPorts() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return outputPorts_;
}

QString MidiController::defaultInputPort() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return defaultInputPort_;
}

void MidiController::setDefaultInputPort(const QString &portId)
{
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (defaultInputPort_ == portId) {
            return;
        }
        defaultInputPort_ = portId;
    }
    savePreferences();
    emit devicesChanged();
}

QString MidiController::defaultOutputPort() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return defaultOutputPort_;
}

void MidiController::setDefaultOutputPort(const QString &portId)
{
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (defaultOutputPort_ == portId) {
            return;
        }
        defaultOutputPort_ = portId;
    }
    savePreferences();
    clearFeedbackCache();
    emit devicesChanged();
}

int MidiController::connectedInputCount() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return static_cast<int>(inputPorts_.size());
}

int MidiController::connectedOutputCount() const
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    return static_cast<int>(outputPorts_.size());
}

void MidiController::clearFeedbackCache()
{
    std::lock_guard<std::mutex> lock(stateMutex_);
    lastSentValues_.clear();
}

bool MidiController::isMidiAllowedByLicense() const
{
    return checkMidiControllerEntitlement(LicenseManager::currentGlobalProof());
}

void MidiController::sendFeedback(const QString &portId,
                                  MidiMessageType type,
                                  int channel,
                                  int number,
                                  int value,
                                  bool force,
                                  bool trackForShutdown)
{
    if (!isMidiAllowedByLicense()) {
        return;
    }
#if defined(HAS_ALSA_MIDI) || defined(HAS_WINMM_MIDI)
    const int ch = std::clamp(channel, 1, 16);
    const int num = (type == MidiMessageType::PitchBend) ? 0 : std::clamp(number, 0, 127);
    const int maxVal = (type == MidiMessageType::PitchBend) ? 16383 : 127;
    const int val = std::clamp(value, 0, maxVal);
    const QString key = ledCacheKey(portId, type, ch, num);

    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        if (trackForShutdown) {
            managedLedTargets_.insert(key, LedTarget{portId, type, ch, num});
        }
        if (!force) {
            const auto it = lastSentValues_.constFind(key);
            if (it != lastSentValues_.cend() && it.value() == val) {
                return;
            }
        }
    }

    std::lock_guard<std::mutex> seqLock(seqMutex_);
#ifdef HAS_ALSA_MIDI
    if (!seqHandle_ || ownPortId_ < 0) {
        return;
    }
#else
    if (!winMmState_) {
        return;
    }
#endif
    if (sendMidiEventLocked(portId, type, ch, num, val)) {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        lastSentValues_.insert(key, val);
    }
#else
    Q_UNUSED(portId);
    Q_UNUSED(type);
    Q_UNUSED(channel);
    Q_UNUSED(number);
    Q_UNUSED(value);
    Q_UNUSED(force);
    Q_UNUSED(trackForShutdown);
#endif
}

void MidiController::sendContinuousFeedback(const QString &portId,
                                            MidiMessageType type,
                                            int channel,
                                            int number,
                                            float normalizedValue,
                                            bool force)
{
    if (type != MidiMessageType::ControlChange && type != MidiMessageType::PitchBend) {
        return;
    }
    const float clamped = std::isfinite(normalizedValue) ? std::clamp(normalizedValue, 0.0f, 1.0f) : 0.0f;
    const int rawVal = (type == MidiMessageType::PitchBend)
        ? static_cast<int>(std::lround(clamped * 16383.0f))
        : static_cast<int>(std::lround(clamped * 127.0f));
    const int num = (type == MidiMessageType::PitchBend) ? 0 : number;
    sendFeedback(portId, type, channel, num, rawVal, force, false);
}

void MidiController::turnOffAllManagedLeds()
{
#if defined(HAS_ALSA_MIDI) || defined(HAS_WINMM_MIDI)
    std::vector<LedTarget> targets;
    {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        if (managedLedTargets_.isEmpty()) {
            return;
        }
        targets.reserve(static_cast<size_t>(managedLedTargets_.size()));
        for (auto it = managedLedTargets_.cbegin(); it != managedLedTargets_.cend(); ++it) {
            targets.push_back(it.value());
        }
        lastSentValues_.clear();
    }

    std::lock_guard<std::mutex> seqLock(seqMutex_);
#ifdef HAS_ALSA_MIDI
    if (!seqHandle_ || ownPortId_ < 0) {
        return;
    }
#else
    if (!winMmState_) {
        return;
    }
#endif
    for (size_t i = 0; i < targets.size(); ++i) {
        if (i > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(1500));
        }
        const LedTarget &t = targets[i];
        sendMidiEventLocked(t.portId, t.type, t.channel, t.number, 0);
    }
#endif
}

#ifdef HAS_ALSA_MIDI
void MidiController::wakeWorker()
{
    if (wakeupPipe_[1] >= 0) {
        const char byte = 1;
        const ssize_t rc = write(wakeupPipe_[1], &byte, 1);
        Q_UNUSED(rc);
    }
}

void MidiController::refreshPortsLocked()
{
    auto *seq = static_cast<snd_seq_t *>(seqHandle_);
    if (!seq || ownPortId_ < 0) {
        return;
    }

    std::vector<MidiPortInfo> inputs;
    std::vector<MidiPortInfo> outputs;
    QHash<quint32, QString> addrMap;

    snd_seq_client_info_t *cinfo = nullptr;
    snd_seq_port_info_t *pinfo = nullptr;
    snd_seq_client_info_alloca(&cinfo);
    snd_seq_port_info_alloca(&pinfo);

    snd_seq_client_info_set_client(cinfo, -1);
    while (snd_seq_query_next_client(seq, cinfo) >= 0) {
        const int client = snd_seq_client_info_get_client(cinfo);
        if (client == SND_SEQ_CLIENT_SYSTEM || client == ownClientId_) {
            continue;
        }

        const char *rawClientName = snd_seq_client_info_get_name(cinfo);
        const QString clientName = (rawClientName && *rawClientName)
            ? QString::fromUtf8(rawClientName).trimmed()
            : QStringLiteral("Client %1").arg(client);

        snd_seq_port_info_set_client(pinfo, client);
        snd_seq_port_info_set_port(pinfo, -1);
        while (snd_seq_query_next_port(seq, pinfo) >= 0) {
            const int port = snd_seq_port_info_get_port(pinfo);
            const unsigned int caps = snd_seq_port_info_get_capability(pinfo);
            const unsigned int type = snd_seq_port_info_get_type(pinfo);
            if ((caps & SND_SEQ_PORT_CAP_NO_EXPORT) != 0 ||
                (type & SND_SEQ_PORT_TYPE_MIDI_GENERIC) == 0) {
                continue;
            }

            const char *rawPortName = snd_seq_port_info_get_name(pinfo);
            const QString portName = (rawPortName && *rawPortName)
                ? QString::fromUtf8(rawPortName).trimmed()
                : QStringLiteral("Port %1").arg(port);

            const bool canRead =
                (caps & (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ)) ==
                (SND_SEQ_PORT_CAP_READ | SND_SEQ_PORT_CAP_SUBS_READ);
            const bool canWrite =
                (caps & (SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE)) ==
                (SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE);
            if (!canRead && !canWrite) {
                continue;
            }

            const QString id = (portName.compare(clientName, Qt::CaseInsensitive) == 0)
                ? clientName
                : QStringLiteral("%1: %2").arg(clientName, portName);

            MidiPortInfo info;
            info.id = id;
            info.displayName = id;
            info.clientId = client;
            info.portId = port;
            info.canRead = canRead;
            info.canWrite = canWrite;

            addrMap.insert(packSeqAddr(client, port), id);

            if (canRead) {
                snd_seq_connect_from(seq, ownPortId_, client, port);
                inputs.push_back(info);
            }
            if (canWrite) {
                snd_seq_connect_to(seq, ownPortId_, client, port);
                outputs.push_back(info);
            }
        }
    }

    auto byName = [](const MidiPortInfo &a, const MidiPortInfo &b) {
        return a.displayName.localeAwareCompare(b.displayName) < 0;
    };
    std::sort(inputs.begin(), inputs.end(), byName);
    std::sort(outputs.begin(), outputs.end(), byName);

    std::lock_guard<std::mutex> stateLock(stateMutex_);
    inputPorts_ = std::move(inputs);
    outputPorts_ = std::move(outputs);
    addrToPortId_ = std::move(addrMap);
}

bool MidiController::findOutputAddressLocked(const QString &portId, int &clientOut, int &portOut) const
{
    std::lock_guard<std::mutex> stateLock(stateMutex_);
    for (const MidiPortInfo &p : outputPorts_) {
        if (p.id == portId) {
            clientOut = p.clientId;
            portOut = p.portId;
            return true;
        }
    }
    return false;
}

bool MidiController::sendMidiEventLocked(const QString &portId,
                                         MidiMessageType type,
                                         int channel,
                                         int number,
                                         int value)
{
    auto *seq = static_cast<snd_seq_t *>(seqHandle_);
    if (!seq || ownPortId_ < 0) {
        return false;
    }

    QString resolvedPort = portId;
    if (resolvedPort.isEmpty()) {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        resolvedPort = defaultOutputPort_;
    }

    snd_seq_event_t ev;
    snd_seq_ev_clear(&ev);
    snd_seq_ev_set_source(&ev, static_cast<unsigned char>(ownPortId_));
    snd_seq_ev_set_direct(&ev);

    if (!resolvedPort.isEmpty()) {
        int dstClient = -1;
        int dstPort = -1;
        if (!findOutputAddressLocked(resolvedPort, dstClient, dstPort)) {
            return false;
        }
        snd_seq_ev_set_dest(&ev, static_cast<unsigned char>(dstClient), static_cast<unsigned char>(dstPort));
    } else {
        snd_seq_ev_set_subs(&ev);
    }

    const auto ch0 = static_cast<unsigned char>(std::clamp(channel, 1, 16) - 1);
    const auto num7 = static_cast<unsigned char>(std::clamp(number, 0, 127));

    if (type == MidiMessageType::PitchBend) {
        const int pbSigned = std::clamp(value, 0, 16383) - 8192;
        snd_seq_ev_set_pitchbend(&ev, ch0, pbSigned);
    } else if (type == MidiMessageType::ControlChange) {
        const auto val7 = static_cast<unsigned char>(std::clamp(value, 0, 127));
        snd_seq_ev_set_controller(&ev, ch0, num7, val7);
    } else {
        const auto val7 = static_cast<unsigned char>(std::clamp(value, 0, 127));
        snd_seq_ev_set_noteon(&ev, ch0, num7, val7);
    }

    const int rc = snd_seq_event_output_direct(seq, &ev);
    return rc >= 0;
}

void MidiController::workerLoop()
{
    while (running_.load(std::memory_order_acquire)) {
        std::vector<struct pollfd> pfds;
        int alsaFdCount = 0;

        {
            std::lock_guard<std::mutex> lock(seqMutex_);
            auto *seq = static_cast<snd_seq_t *>(seqHandle_);
            if (!seq) {
                break;
            }
            alsaFdCount = snd_seq_poll_descriptors_count(seq, POLLIN);
            pfds.resize(static_cast<size_t>(std::max(0, alsaFdCount)) + 1);
            pfds[0].fd = wakeupPipe_[0];
            pfds[0].events = POLLIN;
            pfds[0].revents = 0;
            if (alsaFdCount > 0) {
                snd_seq_poll_descriptors(seq, pfds.data() + 1, static_cast<unsigned int>(alsaFdCount), POLLIN);
            }
        }

        const int pollRc = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 500);
        if (!running_.load(std::memory_order_acquire)) {
            break;
        }
        if (pollRc < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (pfds[0].fd >= 0 && (pfds[0].revents & POLLIN) != 0) {
            char buf[32];
            while (read(pfds[0].fd, buf, sizeof(buf)) > 0) {
            }
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
        }

        bool hotplugDirty = false;
        std::vector<MidiMessage> incoming;

        {
            std::lock_guard<std::mutex> lock(seqMutex_);
            auto *seq = static_cast<snd_seq_t *>(seqHandle_);
            if (!seq) {
                break;
            }

            snd_seq_event_t *ev = nullptr;
            while (snd_seq_event_input(seq, &ev) > 0 && ev) {
                if (ev->type == SND_SEQ_EVENT_CLIENT_START ||
                    ev->type == SND_SEQ_EVENT_CLIENT_EXIT ||
                    ev->type == SND_SEQ_EVENT_PORT_START ||
                    ev->type == SND_SEQ_EVENT_PORT_EXIT) {
                    hotplugDirty = true;
                    continue;
                }

                if (ev->type != SND_SEQ_EVENT_NOTEON &&
                    ev->type != SND_SEQ_EVENT_NOTEOFF &&
                    ev->type != SND_SEQ_EVENT_CONTROLLER &&
                    ev->type != SND_SEQ_EVENT_PITCHBEND) {
                    continue;
                }

                QString portId;
                {
                    std::lock_guard<std::mutex> stateLock(stateMutex_);
                    const quint32 addrKey = packSeqAddr(ev->source.client, ev->source.port);
                    portId = addrToPortId_.value(addrKey);
                    if (portId.isEmpty()) {
                        portId = QStringLiteral("MIDI %1:%2").arg(ev->source.client).arg(ev->source.port);
                    }
                    if (!defaultInputPort_.isEmpty() && defaultInputPort_ != portId) {
                        continue;
                    }
                }

                MidiMessage msg;
                msg.portId = portId;

                if (ev->type == SND_SEQ_EVENT_PITCHBEND) {
                    msg.type = MidiMessageType::PitchBend;
                    msg.channel = std::clamp(static_cast<int>(ev->data.control.channel) + 1, 1, 16);
                    msg.number = 0;
                    msg.value = std::clamp(ev->data.control.value + 8192, 0, 16383);
                    msg.normalizedValue = static_cast<float>(msg.value) / 16383.0f;
                    msg.pressed = false;
                    msg.released = false;
                } else if (ev->type == SND_SEQ_EVENT_CONTROLLER) {
                    msg.type = MidiMessageType::ControlChange;
                    msg.channel = std::clamp(static_cast<int>(ev->data.control.channel) + 1, 1, 16);
                    msg.number = std::clamp(static_cast<int>(ev->data.control.param), 0, 127);
                    msg.value = std::clamp(static_cast<int>(ev->data.control.value), 0, 127);
                    msg.normalizedValue = static_cast<float>(msg.value) / 127.0f;
                    const QString cKey = ccStateKey(portId, msg.channel, msg.number);
                    const int prevVal = lastCcValues_.value(cKey, 0);
                    lastCcValues_.insert(cKey, msg.value);
                    msg.pressed = (msg.value >= 64 && prevVal < 64);
                    msg.released = (msg.value < 64 && prevVal >= 64);
                } else {
                    msg.type = MidiMessageType::Note;
                    msg.channel = std::clamp(static_cast<int>(ev->data.note.channel) + 1, 1, 16);
                    msg.number = std::clamp(static_cast<int>(ev->data.note.note), 0, 127);
                    msg.value = (ev->type == SND_SEQ_EVENT_NOTEOFF)
                        ? 0
                        : std::clamp(static_cast<int>(ev->data.note.velocity), 0, 127);
                    msg.normalizedValue = static_cast<float>(msg.value) / 127.0f;
                    msg.pressed = (ev->type == SND_SEQ_EVENT_NOTEON && msg.value > 0);
                    msg.released = (ev->type == SND_SEQ_EVENT_NOTEOFF ||
                                    (ev->type == SND_SEQ_EVENT_NOTEON && msg.value == 0));
                }

                incoming.push_back(std::move(msg));
            }
        }

        if (hotplugDirty || !incoming.empty()) {
            QPointer<MidiController> guard(this);
            QMetaObject::invokeMethod(
                this,
                [guard, hotplugDirty, msgs = std::move(incoming)]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (hotplugDirty) {
                        guard->refreshPorts();
                    }
                    if (!guard->isMidiAllowedByLicense()) {
                        return;
                    }
                    for (const MidiMessage &m : msgs) {
                        emit guard->midiInputReceived(m);
                        const QString summary = QStringLiteral("%1 (v%2) — %3")
                            .arg(MidiController::formatMidiBinding(m.type, m.channel, m.number))
                            .arg(m.value)
                            .arg(m.portId);
                        emit guard->midiActivity(summary);
                    }
                },
                Qt::QueuedConnection);
        }
    }
}
#elif defined(HAS_WINMM_MIDI)

void MidiController::closeHandlesLocked()
{
    if (!winMmState_) {
        return;
    }
    for (auto &slot : winMmState_->inSlots) {
        if (slot && slot->handle) {
            midiInStop(slot->handle);
            midiInReset(slot->handle);
            midiInClose(slot->handle);
            slot->handle = nullptr;
        }
    }
    winMmState_->inSlots.clear();

    for (auto &slot : winMmState_->outSlots) {
        if (slot.handle) {
            midiOutReset(slot.handle);
            midiOutClose(slot.handle);
            slot.handle = nullptr;
        }
    }
    winMmState_->outSlots.clear();
}

void MidiController::refreshPortsLocked()
{
    if (!winMmState_) {
        return;
    }
    closeHandlesLocked();

    std::vector<MidiPortInfo> inputs;
    std::vector<MidiPortInfo> outputs;

    const UINT inCount = midiInGetNumDevs();
    QHash<QString, int> seenInNames;
    winMmState_->lastInSig.clear();
    for (UINT i = 0; i < inCount; ++i) {
        MIDIINCAPSW caps{};
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) {
            continue;
        }
        QString baseName = QString::fromWCharArray(caps.szPname).trimmed();
        if (baseName.isEmpty()) {
            baseName = QStringLiteral("MIDI Input %1").arg(i);
        }
        winMmState_->lastInSig.push_back(baseName);

        const int dup = seenInNames.value(baseName, 0);
        seenInNames.insert(baseName, dup + 1);
        const QString portId = (dup == 0) ? baseName : QStringLiteral("%1 (%2)").arg(baseName).arg(dup + 1);

        auto slot = std::make_unique<WinMmInSlot>();
        slot->deviceId = i;
        slot->portId = portId;
        slot->rxMutex = &winMmState_->rxMutex;
        slot->rxCv = &winMmState_->rxCv;
        slot->rxQueue = &winMmState_->rxQueue;

        HMIDIIN hIn = nullptr;
        const MMRESULT rc = midiInOpen(
            &hIn,
            i,
            reinterpret_cast<DWORD_PTR>(&winMmInCallback),
            reinterpret_cast<DWORD_PTR>(slot.get()),
            CALLBACK_FUNCTION);
        if (rc == MMSYSERR_NOERROR && hIn) {
            slot->handle = hIn;
            midiInStart(hIn);
            winMmState_->inSlots.push_back(std::move(slot));

            MidiPortInfo info;
            info.id = portId;
            info.displayName = portId;
            info.clientId = 0;
            info.portId = static_cast<int>(i);
            info.canRead = true;
            info.canWrite = false;
            inputs.push_back(std::move(info));
        } else {
            blog(LOG_WARNING, "[InputSwitcher] WinMM midiInOpen(%u '%s') failed (%u)",
                 i, portId.toUtf8().constData(), static_cast<unsigned>(rc));
        }
    }

    const UINT outCount = midiOutGetNumDevs();
    QHash<QString, int> seenOutNames;
    winMmState_->lastOutSig.clear();
    for (UINT i = 0; i < outCount; ++i) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) != MMSYSERR_NOERROR) {
            continue;
        }
        if (caps.wTechnology == MOD_SWSYNTH) {
            continue;
        }
        QString baseName = QString::fromWCharArray(caps.szPname).trimmed();
        if (baseName.isEmpty()) {
            baseName = QStringLiteral("MIDI Output %1").arg(i);
        }
        winMmState_->lastOutSig.push_back(baseName);

        const int dup = seenOutNames.value(baseName, 0);
        seenOutNames.insert(baseName, dup + 1);
        const QString portId = (dup == 0) ? baseName : QStringLiteral("%1 (%2)").arg(baseName).arg(dup + 1);

        HMIDIOUT hOut = nullptr;
        const MMRESULT rc = midiOutOpen(&hOut, i, 0, 0, CALLBACK_NULL);
        if (rc == MMSYSERR_NOERROR && hOut) {
            winMmState_->outSlots.push_back(WinMmOutSlot{hOut, i, portId});

            MidiPortInfo info;
            info.id = portId;
            info.displayName = portId;
            info.clientId = 0;
            info.portId = static_cast<int>(i);
            info.canRead = false;
            info.canWrite = true;
            outputs.push_back(std::move(info));
        } else {
            blog(LOG_WARNING, "[InputSwitcher] WinMM midiOutOpen(%u '%s') failed (%u)",
                 i, portId.toUtf8().constData(), static_cast<unsigned>(rc));
        }
    }

    auto byName = [](const MidiPortInfo &a, const MidiPortInfo &b) {
        return a.displayName.localeAwareCompare(b.displayName) < 0;
    };
    std::sort(inputs.begin(), inputs.end(), byName);
    std::sort(outputs.begin(), outputs.end(), byName);

    std::lock_guard<std::mutex> stateLock(stateMutex_);
    inputPorts_ = std::move(inputs);
    outputPorts_ = std::move(outputs);
}

bool MidiController::sendMidiEventLocked(const QString &portId,
                                         MidiMessageType type,
                                         int channel,
                                         int number,
                                         int value)
{
    if (!winMmState_) {
        return false;
    }

    QString resolvedPort = portId;
    if (resolvedPort.isEmpty()) {
        std::lock_guard<std::mutex> stateLock(stateMutex_);
        resolvedPort = defaultOutputPort_;
    }

    const DWORD ch0 = static_cast<DWORD>(std::clamp(channel, 1, 16) - 1);
    const DWORD num7 = static_cast<DWORD>(std::clamp(number, 0, 127));
    DWORD shortMsg = 0;

    if (type == MidiMessageType::PitchBend) {
        const DWORD val14 = static_cast<DWORD>(std::clamp(value, 0, 16383));
        const DWORD lsb = val14 & 0x7Fu;
        const DWORD msb = (val14 >> 7) & 0x7Fu;
        shortMsg = (0xE0u | ch0) | (lsb << 8) | (msb << 16);
    } else if (type == MidiMessageType::ControlChange) {
        const DWORD val7 = static_cast<DWORD>(std::clamp(value, 0, 127));
        shortMsg = (0xB0u | ch0) | (num7 << 8) | (val7 << 16);
    } else {
        const DWORD val7 = static_cast<DWORD>(std::clamp(value, 0, 127));
        shortMsg = (0x90u | ch0) | (num7 << 8) | (val7 << 16);
    }

    bool sentAny = false;
    for (const auto &slot : winMmState_->outSlots) {
        if (!slot.handle) {
            continue;
        }
        if (resolvedPort.isEmpty() || slot.portId == resolvedPort) {
            if (midiOutShortMsg(slot.handle, shortMsg) == MMSYSERR_NOERROR) {
                sentAny = true;
            }
            if (!resolvedPort.isEmpty()) {
                break;
            }
        }
    }
    return sentAny;
}

void MidiController::workerLoop()
{
    auto lastHotplugCheck = std::chrono::steady_clock::now();

    while (running_.load(std::memory_order_acquire)) {
        std::vector<WinMmRxPacket> batch;
        {
            WinMmContext *ctx = nullptr;
            {
                std::lock_guard<std::mutex> seqLock(seqMutex_);
                ctx = winMmState_;
            }
            if (!ctx) {
                break;
            }
            std::unique_lock<std::mutex> rxLock(ctx->rxMutex);
            ctx->rxCv.wait_for(rxLock, std::chrono::milliseconds(500), [&]() {
                return !running_.load(std::memory_order_acquire) || !ctx->rxQueue.empty();
            });
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            batch.swap(ctx->rxQueue);
        }

        bool hotplugDirty = false;
        const auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastHotplugCheck).count() >= 2000) {
            lastHotplugCheck = now;
            const auto nextIn = currentInputSignature();
            const auto nextOut = currentOutputSignature();
            std::lock_guard<std::mutex> seqLock(seqMutex_);
            if (winMmState_ &&
                (nextIn != winMmState_->lastInSig || nextOut != winMmState_->lastOutSig)) {
                hotplugDirty = true;
            }
        }

        std::vector<MidiMessage> incoming;
        if (!batch.empty()) {
            QString defIn;
            {
                std::lock_guard<std::mutex> stateLock(stateMutex_);
                defIn = defaultInputPort_;
            }

            incoming.reserve(batch.size());
            for (const auto &pkt : batch) {
                if (!defIn.isEmpty() && defIn != pkt.portId) {
                    continue;
                }
                const DWORD raw = pkt.rawMsg;
                const DWORD statusHi = raw & 0xF0u;
                const int ch = std::clamp(static_cast<int>(raw & 0x0Fu) + 1, 1, 16);
                const int d1 = static_cast<int>((raw >> 8) & 0x7Fu);
                const int d2 = static_cast<int>((raw >> 16) & 0x7Fu);

                MidiMessage msg;
                msg.portId = pkt.portId;
                if (statusHi == 0xE0u) {
                    msg.type = MidiMessageType::PitchBend;
                    msg.channel = ch;
                    msg.number = 0;
                    msg.value = std::clamp((d2 << 7) | d1, 0, 16383);
                    msg.normalizedValue = static_cast<float>(msg.value) / 16383.0f;
                    msg.pressed = false;
                    msg.released = false;
                } else if (statusHi == 0xB0u) {
                    msg.type = MidiMessageType::ControlChange;
                    msg.channel = ch;
                    msg.number = d1;
                    msg.value = d2;
                    msg.normalizedValue = static_cast<float>(msg.value) / 127.0f;
                    const QString cKey = ccStateKey(pkt.portId, msg.channel, msg.number);
                    const int prevVal = lastCcValues_.value(cKey, 0);
                    lastCcValues_.insert(cKey, msg.value);
                    msg.pressed = (msg.value >= 64 && prevVal < 64);
                    msg.released = (msg.value < 64 && prevVal >= 64);
                } else if (statusHi == 0x90u || statusHi == 0x80u) {
                    msg.type = MidiMessageType::Note;
                    msg.channel = ch;
                    msg.number = d1;
                    msg.value = (statusHi == 0x80u) ? 0 : d2;
                    msg.normalizedValue = static_cast<float>(msg.value) / 127.0f;
                    msg.pressed = (statusHi == 0x90u && msg.value > 0);
                    msg.released = (statusHi == 0x80u || (statusHi == 0x90u && msg.value == 0));
                } else {
                    continue;
                }

                incoming.push_back(std::move(msg));
            }
        }

        if (hotplugDirty || !incoming.empty()) {
            QPointer<MidiController> guard(this);
            QMetaObject::invokeMethod(
                this,
                [guard, hotplugDirty, msgs = std::move(incoming)]() {
                    if (!guard || guard->shutDown_.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (hotplugDirty) {
                        guard->refreshPorts();
                    }
                    if (!guard->isMidiAllowedByLicense()) {
                        return;
                    }
                    for (const MidiMessage &m : msgs) {
                        emit guard->midiInputReceived(m);
                        const QString summary = QStringLiteral("%1 (v%2) — %3")
                            .arg(MidiController::formatMidiBinding(m.type, m.channel, m.number))
                            .arg(m.value)
                            .arg(m.portId);
                        emit guard->midiActivity(summary);
                    }
                },
                Qt::QueuedConnection);
        }
    }
}
#endif
