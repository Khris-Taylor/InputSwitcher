#pragma once

#include "core/LicenseGate.hpp"

#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>

class QTimer;

enum class LicenseStatusKind : int {
    Trial = 0,
    Free = 1,
    ProSingle = 2,
    ProPortable = 3,
    TrialClockTampered = 4,
};

struct LicenseStatusInfo {
    LicenseStatusKind status = LicenseStatusKind::Free;
    obs_inputswitcher::license_gate::LicenseEdition edition =
        obs_inputswitcher::license_gate::LicenseEdition::None;
    int trialDaysRemaining = 0;
    int64_t trialEndUtc = 0;
    bool liveGraceActive = false;
    QString machineIdRaw;     // 16 lowercase hex chars
    QString machineIdDisplay; // XXXX-XXXX-XXXX-XXXX
    QString orderId;
    QString holderName;
    QString holderEmail;
    QString holderDoc;
};

class LicenseManager : public QObject {
    Q_OBJECT

public:
    explicit LicenseManager(QObject *parent = nullptr);
    ~LicenseManager() override;

    static LicenseManager *instance();
    static obs_inputswitcher::license_gate::LicenseCapabilityProof currentGlobalProof();
    static QString formatMachineIdDisplay(const QString &rawHex);
    static QString computeSystemMachineIdRaw();
    static QStringList computeSystemMachineIdCandidates();

    void setBroadcastActiveCallback(std::function<bool()> callback);
    void initialize();
    void shutdown();

    LicenseStatusInfo statusInfo() const;
    obs_inputswitcher::license_gate::LicenseCapabilityProof capabilityProof() const;
    QString machineIdRaw() const;
    QStringList machineIdCandidates() const;
    QString machineIdDisplay() const;
    QString installedLicenseKey() const;

    bool activateLicenseKey(const QString &rawKey,
                            obs_inputswitcher::license_gate::KeyVerifyError *errOut = nullptr);
    void deactivateLicense();
    void refreshState();

    // Test-only hooks (no-op in normal runtime unless explicitly called by unit tests)
    void setTestOverrides(const QString &settingsFilePath,
                          const QString &mirrorAnchorPath,
                          const QString &machineIdOverride,
                          std::function<int64_t()> clockOverride,
                          const uint8_t *customPubKey = nullptr);
    void setTestMachineIdCandidates(const QStringList &candidates);

signals:
    void licenseStateChanged();

private:
    struct TrialAnchor {
        int64_t firstSeenUtc = 0;
        int64_t lastSeenUtc = 0;
        bool clockTampered = false;
        bool valid = false;
    };

    int64_t nowUtcSeconds() const;
    QString resolveMirrorAnchorPath() const;
    QString encodeAnchorBlob(const TrialAnchor &anchor) const;
    TrialAnchor decodeAnchorBlob(const QString &blob) const;
    void loadOrInitializeTrialAnchor();
    void persistTrialAnchor(const TrialAnchor &anchor) const;
    void loadStoredLicenseKey();
    void persistStoredLicenseKey(const QString &key) const;
    bool checkBroadcastActive() const;
    void rebuildCachedStateLocked();

    mutable std::mutex mutex_;
    std::function<bool()> broadcastActiveCb_;
    std::function<int64_t()> clockOverride_;
    QString testSettingsPath_;
    QString testMirrorPath_;
    std::array<uint8_t, 32> testPubKey_{};
    bool hasTestPubKey_ = false;

    QString machineIdRaw_;
    QStringList machineIdCandidates_;
    QString storedLicenseKey_;
    TrialAnchor trialAnchor_{};
    bool liveGraceActive_ = false;

    LicenseStatusInfo cachedInfo_{};
    obs_inputswitcher::license_gate::LicenseCapabilityProof cachedProof_{};

    QTimer *heartbeatTimer_ = nullptr;
    bool initialized_ = false;
    std::atomic<bool> shutDown_{false};
};
