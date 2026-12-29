#pragma once

#include "third_party/monocypher/monocypher-ed25519.h"

#include <QByteArray>
#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <array>
#include <climits>
#include <cstdint>
#include <cstring>

namespace obs_inputswitcher::license_gate {

// ============================================================================
// Quota constants — Reference limits for Free vs Pro capabilities
// ============================================================================
inline constexpr int kFreeDskSlots = 2;
inline constexpr int kProDskSlots = 4;

inline constexpr int kFreeMaxPlaylists = 1;
inline constexpr int kProMaxPlaylists = INT_MAX;

inline constexpr int kFreeAudioBusCount = 2; // M (0) + A (1)
inline constexpr int kProAudioBusCount = 6;  // M, A, B, C, D, E (0..5)
inline constexpr uint32_t kFreeAudioBusMask = 0x03u;
inline constexpr uint32_t kProAudioBusMask = 0x3Fu;

// Free: OBS Main Stream + 1 additional Multistream target = 2 total streams
inline constexpr int kFreeMultistreamTargets = 1;
inline constexpr int kProMultistreamTargets = 8;

// Free: 2 configurable video outputs (Windowed/Fullscreen) + Virtual Cam
inline constexpr int kFreeVideoOutputSlots = 2;
inline constexpr int kProVideoOutputSlots = 16;

// Free: up to 3 simple Trigger rules (no AND/OR conditionals)
inline constexpr int kFreeTriggerRules = 3;
inline constexpr int kProTriggerRules = INT_MAX;

// Trial window: 14 days offline, 1-hour clock rollback tolerance
inline constexpr int kTrialDays = 14;
inline constexpr int64_t kTrialDurationSec = static_cast<int64_t>(kTrialDays) * 86400;
inline constexpr int64_t kClockRollbackToleranceSec = 3600;

inline constexpr const char *kLicensePrefix = "ISPRO1-";

// ============================================================================
// Embedded Ed25519 Public Key (split + XOR masked, reconstructed on demand)
// ============================================================================
namespace detail {

inline constexpr std::array<uint8_t, 8> kPubPart0 = {0xA1, 0xDE, 0xAA, 0x10, 0x94, 0x27, 0x77, 0xA6};
inline constexpr std::array<uint8_t, 8> kPubPart1 = {0x83, 0xCB, 0xBA, 0xFB, 0xBA, 0x59, 0xC8, 0x9D};
inline constexpr std::array<uint8_t, 8> kPubPart2 = {0x29, 0x43, 0x01, 0x59, 0x52, 0x75, 0xE2, 0x52};
inline constexpr std::array<uint8_t, 8> kPubPart3 = {0xC3, 0x70, 0x08, 0x65, 0xE5, 0xAD, 0x1E, 0x2A};

inline constexpr std::array<uint8_t, 8> kMaskPart0 = {0x5A, 0xC3, 0x19, 0x8E, 0x42, 0xF1, 0x07, 0xB6};
inline constexpr std::array<uint8_t, 8> kMaskPart1 = {0x9D, 0x24, 0xE8, 0x61, 0x3F, 0x7A, 0xC5, 0x12};
inline constexpr std::array<uint8_t, 8> kMaskPart2 = {0xB3, 0x4E, 0x89, 0xD0, 0x15, 0x6C, 0xFA, 0x27};
inline constexpr std::array<uint8_t, 8> kMaskPart3 = {0x31, 0xA8, 0x56, 0x0D, 0xE4, 0x93, 0x7B, 0x4C};

// Offline revocation list: lowercase hex SHA-256 of "inputswitcher-revoke-v1:<order_id>"
// Add leaked PRO_PORTABLE order hashes here in future plugin releases.
inline constexpr const char *kRevokedOrderHashes[] = {
    nullptr,
};

inline std::array<uint8_t, 32> reconstructEmbeddedPublicKey() noexcept
{
    std::array<uint8_t, 32> pub{};
    for (size_t i = 0; i < 8; ++i) {
        pub[i] = static_cast<uint8_t>(kPubPart0[i] ^ kMaskPart0[i]);
        pub[8 + i] = static_cast<uint8_t>(kPubPart1[i] ^ kMaskPart1[i]);
        pub[16 + i] = static_cast<uint8_t>(kPubPart2[i] ^ kMaskPart2[i]);
        pub[24 + i] = static_cast<uint8_t>(kPubPart3[i] ^ kMaskPart3[i]);
    }
    return pub;
}

inline QByteArray computeTrialHmac(int64_t firstSeenUtc,
                                   int64_t lastSeenUtc,
                                   bool clockTampered,
                                   const QString &machineIdHex,
                                   const std::array<uint8_t, 32> &pubKey)
{
    QByteArray keyMaterial;
    keyMaterial.reserve(64 + machineIdHex.size());
    keyMaterial.append("IS-TRIAL-SEAL-V1:");
    keyMaterial.append(reinterpret_cast<const char *>(pubKey.data()), 16);
    keyMaterial.append(':');
    keyMaterial.append(machineIdHex.toUtf8());

    const QByteArray msg = QByteArray::number(static_cast<qlonglong>(firstSeenUtc)) + "|" +
                           QByteArray::number(static_cast<qlonglong>(lastSeenUtc)) + "|" +
                           (clockTampered ? "1" : "0") + "|" +
                           machineIdHex.toUtf8();

    uint8_t mac[64] = {};
    crypto_sha512_hmac(mac,
                       reinterpret_cast<const uint8_t *>(keyMaterial.constData()),
                       static_cast<size_t>(keyMaterial.size()),
                       reinterpret_cast<const uint8_t *>(msg.constData()),
                       static_cast<size_t>(msg.size()));
    return QByteArray(reinterpret_cast<const char *>(mac), 32);
}

inline bool constantTimeEqual(const QByteArray &a, const QByteArray &b) noexcept
{
    if (a.size() != b.size() || a.isEmpty()) {
        return false;
    }
    uint8_t diff = 0;
    for (int i = 0; i < a.size(); ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0;
}

inline QString normalizeHexMachineId(const QString &raw)
{
    QString out;
    out.reserve(16);
    for (const QChar ch : raw) {
        if ((ch >= QLatin1Char('0') && ch <= QLatin1Char('9')) ||
            (ch >= QLatin1Char('a') && ch <= QLatin1Char('f')) ||
            (ch >= QLatin1Char('A') && ch <= QLatin1Char('F'))) {
            out.append(ch.toLower());
        }
    }
    return out;
}

inline bool isOrderIdRevoked(const QString &orderId)
{
    const QByteArray input = QByteArray("inputswitcher-revoke-v1:") + orderId.trimmed().toUtf8();
    const QByteArray hexDigest = QCryptographicHash::hash(input, QCryptographicHash::Sha256).toHex();
    for (const char *entry : kRevokedOrderHashes) {
        if (!entry) {
            continue;
        }
        if (hexDigest.compare(entry, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

inline QByteArray base64UrlDecode(const QString &input)
{
    QByteArray b64 = input.toUtf8();
    b64.replace('-', '+');
    b64.replace('_', '/');
    while ((b64.size() % 4) != 0) {
        b64.append('=');
    }
    return QByteArray::fromBase64(b64, QByteArray::AbortOnBase64DecodingErrors);
}

} // namespace detail

enum class LicenseEdition : int {
    None = 0,
    ProSingle = 1,   // Bound to 1 Machine ID
    ProPortable = 2, // Machine-independent nominal license
};

enum class KeyVerifyError : int {
    Ok = 0,
    EmptyKey,
    InvalidFormat,
    InvalidSignature,
    InvalidPayload,
    UnsupportedVersion,
    UnsupportedEdition,
    MachineMismatch,
    Revoked,
};

struct ParsedLicenseKey {
    LicenseEdition edition = LicenseEdition::None;
    QString orderId;
    QString holderName;
    QString holderEmail;
    QString holderDoc; // Optional masked ID / organization for PRO_PORTABLE
    QString boundMachineId;
    int64_t issuedAtUtc = 0;
    QByteArray rawPayload;
    QByteArray rawSignature;
};

struct LicenseCapabilityProof {
    // Primary machine fingerprint (16 lowercase hex chars)
    QString machineIdHex;
    // All valid hardware anchor hashes for this computer (always includes machineIdHex)
    QStringList machineIdCandidates;

    // Signed Pro license material (present when a key is installed)
    QString rawLicenseKey;

    // Sealed 14-day Trial material
    int64_t trialFirstSeenUtc = 0;
    int64_t trialLastSeenUtc = 0;
    int64_t evaluatedNowUtc = 0;
    bool trialClockTampered = false;
    bool liveBroadcastGrace = false;
    QByteArray trialSealMac;

    // Optional public key override ONLY for standalone unit tests (empty = embedded key)
    std::array<uint8_t, 32> testPublicKeyOverride{};
    bool hasTestPublicKeyOverride = false;
};

// Used by LicenseManager / LicenseDialog for detailed activation error reporting.
// Individual modules perform their own independent crypto_ed25519_check & trial HMAC verification.
inline KeyVerifyError parseAndVerifyLicenseKey(const QString &keyInput,
                                               const QString &currentMachineIdHex,
                                               ParsedLicenseKey *outParsed = nullptr,
                                               const uint8_t *customPubKey = nullptr,
                                               const QStringList *candidateMachineIds = nullptr)
{
    QString cleaned;
    cleaned.reserve(keyInput.size());
    for (const QChar ch : keyInput) {
        if (!ch.isSpace()) {
            cleaned.append(ch);
        }
    }
    if (cleaned.isEmpty()) {
        return KeyVerifyError::EmptyKey;
    }

    const QString prefix = QString::fromLatin1(kLicensePrefix);
    if (!cleaned.startsWith(prefix, Qt::CaseInsensitive)) {
        return KeyVerifyError::InvalidFormat;
    }
    const QString body = cleaned.mid(prefix.size());
    const int dotPos = body.indexOf(QLatin1Char('.'));
    if (dotPos <= 0 || dotPos >= body.size() - 1 || body.indexOf(QLatin1Char('.'), dotPos + 1) >= 0) {
        return KeyVerifyError::InvalidFormat;
    }

    const QByteArray payloadBytes = detail::base64UrlDecode(body.left(dotPos));
    const QByteArray sigBytes = detail::base64UrlDecode(body.mid(dotPos + 1));
    if (payloadBytes.isEmpty() || sigBytes.size() != 64) {
        return KeyVerifyError::InvalidFormat;
    }

    const std::array<uint8_t, 32> embeddedPub = detail::reconstructEmbeddedPublicKey();
    const uint8_t *pubPtr = customPubKey ? customPubKey : embeddedPub.data();

    const int rc = crypto_ed25519_check(
        reinterpret_cast<const uint8_t *>(sigBytes.constData()),
        pubPtr,
        reinterpret_cast<const uint8_t *>(payloadBytes.constData()),
        static_cast<size_t>(payloadBytes.size()));
    if (rc != 0) {
        return KeyVerifyError::InvalidSignature;
    }

    QJsonParseError parseErr{};
    const QJsonDocument doc = QJsonDocument::fromJson(payloadBytes, &parseErr);
    if (parseErr.error != QJsonParseError::NoError || !doc.isObject()) {
        return KeyVerifyError::InvalidPayload;
    }
    const QJsonObject obj = doc.object();
    if (obj.value(QStringLiteral("v")).toInt(-1) != 1) {
        return KeyVerifyError::UnsupportedVersion;
    }

    const QString edStr = obj.value(QStringLiteral("ed")).toString();
    LicenseEdition edition = LicenseEdition::None;
    if (edStr == QLatin1String("PRO_SINGLE")) {
        edition = LicenseEdition::ProSingle;
    } else if (edStr == QLatin1String("PRO_PORTABLE")) {
        edition = LicenseEdition::ProPortable;
    } else {
        return KeyVerifyError::UnsupportedEdition;
    }

    const QString orderId = obj.value(QStringLiteral("id")).toString().trimmed();
    const QString holderName = obj.value(QStringLiteral("name")).toString().trimmed();
    const QString holderEmail = obj.value(QStringLiteral("email")).toString().trimmed();
    const QString holderDoc = obj.value(QStringLiteral("doc")).toString().trimmed();
    const int64_t issuedAtUtc = static_cast<int64_t>(obj.value(QStringLiteral("iat")).toDouble(0.0));

    if (orderId.isEmpty() || holderName.isEmpty() || holderEmail.isEmpty()) {
        return KeyVerifyError::InvalidPayload;
    }

    if (detail::isOrderIdRevoked(orderId)) {
        return KeyVerifyError::Revoked;
    }

    QString boundMid;
    if (edition == LicenseEdition::ProSingle) {
        boundMid = detail::normalizeHexMachineId(obj.value(QStringLiteral("mid")).toString());
        const QString localMid = detail::normalizeHexMachineId(currentMachineIdHex);
        bool matched = (boundMid.size() == 16 && localMid.size() == 16 && boundMid == localMid);
        if (!matched && boundMid.size() == 16 && candidateMachineIds) {
            for (const QString &cand : *candidateMachineIds) {
                if (detail::normalizeHexMachineId(cand) == boundMid) {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) {
            return KeyVerifyError::MachineMismatch;
        }
    }

    if (outParsed) {
        outParsed->edition = edition;
        outParsed->orderId = orderId;
        outParsed->holderName = holderName;
        outParsed->holderEmail = holderEmail;
        outParsed->holderDoc = holderDoc;
        outParsed->boundMachineId = boundMid;
        outParsed->issuedAtUtc = issuedAtUtc;
        outParsed->rawPayload = payloadBytes;
        outParsed->rawSignature = sigBytes;
    }
    return KeyVerifyError::Ok;
}

} // namespace obs_inputswitcher::license_gate
