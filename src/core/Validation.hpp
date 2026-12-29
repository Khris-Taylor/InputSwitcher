#pragma once

#include <QByteArray>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QString>

#include <obs.hpp>

#include <algorithm>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#if defined(_WIN32)
#include <sys/stat.h>
#include <sys/types.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace obs_inputswitcher {
inline namespace validation {

inline constexpr size_t kMaxSceneCollectionJsonBytes = 2u * 1024u * 1024u;
inline constexpr size_t kMaxOutputSettingsJsonBytes = 64u * 1024u;
inline constexpr size_t kMaxLayoutStateBytes = 256u * 1024u;
inline constexpr int kMaxDisplayNameLength = 128;
inline constexpr int kMaxPlaylistItems = 2000;
inline constexpr int kMaxCollectionItems = 4096;
inline constexpr int kMaxTriggerDelayMs = 3600 * 1000;
inline constexpr int kMaxTriggerTimeParamMs = 24 * 3600 * 1000;

template <std::floating_point T>
[[nodiscard]] inline T safeFiniteClamp(T value, T lo, T hi, T fallback) noexcept
{
    if (!std::isfinite(lo) || !std::isfinite(hi)) {
        return std::isfinite(fallback) ? fallback : static_cast<T>(0);
    }
    if (lo > hi) {
        std::swap(lo, hi);
    }
    if (!std::isfinite(value)) {
        if (!std::isfinite(fallback)) {
            return lo;
        }
        return std::clamp(fallback, lo, hi);
    }
    return std::clamp(value, lo, hi);
}

[[nodiscard]] inline float sanitizeAudioSample(float sample) noexcept
{
    if (!std::isfinite(sample)) {
        return 0.0f;
    }
    return std::clamp(sample, -1.0f, 1.0f);
}

[[nodiscard]] inline int safeClampInt64ToInt(int64_t value, int minVal, int maxVal) noexcept
{
    if (minVal > maxVal) {
        std::swap(minVal, maxVal);
    }
    const int64_t lo = static_cast<int64_t>(minVal);
    const int64_t hi = static_cast<int64_t>(maxVal);
    if (value < lo) {
        return minVal;
    }
    if (value > hi) {
        return maxVal;
    }
    return static_cast<int>(value);
}

[[nodiscard]] inline size_t safeClampCount(size_t count, size_t maxCount) noexcept
{
    return std::min(count, maxCount);
}

[[nodiscard]] inline size_t safeClampSignedCount(int64_t count, size_t maxCount) noexcept
{
    if (count <= 0) {
        return 0;
    }
    return std::min(static_cast<size_t>(count), maxCount);
}

template <typename EnumT>
    requires std::is_enum_v<EnumT>
[[nodiscard]] constexpr bool isValidEnumValue(int64_t raw, EnumT minEnum, EnumT maxEnum) noexcept
{
    const int64_t lo = static_cast<int64_t>(minEnum);
    const int64_t hi = static_cast<int64_t>(maxEnum);
    return (lo <= hi) ? (raw >= lo && raw <= hi) : (raw >= hi && raw <= lo);
}

template <typename EnumT>
    requires std::is_enum_v<EnumT>
[[nodiscard]] constexpr EnumT safeEnumFromInt(int64_t raw, EnumT minEnum, EnumT maxEnum, EnumT fallback) noexcept
{
    if (!isValidEnumValue(raw, minEnum, maxEnum)) {
        return fallback;
    }
    return static_cast<EnumT>(raw);
}

[[nodiscard]] inline QString sanitizeDisplayName(const QString &raw, int maxLen = kMaxDisplayNameLength)
{
    QString out;
    out.reserve(raw.size());
    for (const QChar ch : raw) {
        const ushort code = ch.unicode();
        if (code < 0x20u || code == 0x7Fu || (code >= 0x80u && code <= 0x9Fu) ||
            code == 0x2028u || code == 0x2029u ||
            (code >= 0x202Au && code <= 0x202Eu) ||
            (code >= 0x2066u && code <= 0x2069u)) {
            if (code == '\t' || code == '\r' || code == '\n') {
                out.append(QLatin1Char(' '));
            }
            continue;
        }
        out.append(ch);
    }
    out = out.trimmed();
    if (maxLen > 0 && out.size() > maxLen) {
        out.truncate(maxLen);
        out = out.trimmed();
    }
    return out;
}

[[nodiscard]] inline bool isValidHexColor(const QString &hex) noexcept
{
    if (hex.size() != 7 || hex.at(0) != QLatin1Char('#')) {
        return false;
    }
    for (int i = 1; i < 7; ++i) {
        const ushort c = hex.at(i).unicode();
        const bool isHex = (c >= '0' && c <= '9') ||
                           (c >= 'a' && c <= 'f') ||
                           (c >= 'A' && c <= 'F');
        if (!isHex) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline OBSDataAutoRelease parseObsJsonBounded(
    const QByteArray &raw,
    size_t maxBytes = kMaxSceneCollectionJsonBytes,
    QString *reasonOut = nullptr)
{
    if (raw.isEmpty()) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("empty JSON payload");
        }
        return {};
    }
    if (static_cast<size_t>(raw.size()) > maxBytes) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("JSON payload exceeds %1-byte limit")
                             .arg(static_cast<qulonglong>(maxBytes));
        }
        return {};
    }
    if (raw.indexOf('\0') >= 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("JSON payload contains embedded NUL byte");
        }
        return {};
    }

    OBSDataAutoRelease parsed = obs_data_create_from_json(raw.constData());
    if (!parsed && reasonOut) {
        *reasonOut = QStringLiteral("malformed JSON payload");
    }
    return parsed;
}

[[nodiscard]] inline QJsonDocument parseQtJsonBounded(
    const QByteArray &raw,
    size_t maxBytes = kMaxSceneCollectionJsonBytes,
    QJsonParseError *errorOut = nullptr,
    QString *reasonOut = nullptr)
{
    if (errorOut) {
        errorOut->offset = 0;
        errorOut->error = QJsonParseError::NoError;
    }
    if (raw.isEmpty()) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("empty JSON payload");
        }
        return {};
    }
    if (static_cast<size_t>(raw.size()) > maxBytes) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("JSON payload exceeds %1-byte limit")
                             .arg(static_cast<qulonglong>(maxBytes));
        }
        return {};
    }
    if (raw.indexOf('\0') >= 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("JSON payload contains embedded NUL byte");
        }
        return {};
    }

    QJsonParseError localErr{};
    QJsonDocument doc = QJsonDocument::fromJson(raw, &localErr);
    if (errorOut) {
        *errorOut = localErr;
    }
    if (localErr.error != QJsonParseError::NoError) {
        if (reasonOut) {
            *reasonOut = localErr.errorString();
        }
        return {};
    }
    return doc;
}

[[nodiscard]] inline QByteArray decodeBase64Bounded(
    const QString &base64Text,
    size_t maxDecodedBytes = kMaxLayoutStateBytes)
{
    if (base64Text.isEmpty() || maxDecodedBytes == 0) {
        return {};
    }
    const size_t maxEncodedBytes = ((maxDecodedBytes + 2u) / 3u) * 4u + 16u;
    const QByteArray rawAscii = base64Text.toLatin1();
    if (static_cast<size_t>(rawAscii.size()) > maxEncodedBytes) {
        return {};
    }
    const QByteArray decoded = QByteArray::fromBase64(rawAscii);
    if (static_cast<size_t>(decoded.size()) > maxDecodedBytes) {
        return {};
    }
    return decoded;
}

[[nodiscard]] inline bool isSafeRegularMediaFile(const QString &path, QString *reasonOut = nullptr)
{
    if (path.isEmpty()) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("empty file path");
        }
        return false;
    }
    if (path.contains(QChar(0))) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("file path contains NUL character");
        }
        return false;
    }

#if defined(_WIN32)
    if (path.startsWith(QStringLiteral("\\\\.\\")) || path.startsWith(QStringLiteral("//./"))) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("device namespace path is not allowed");
        }
        return false;
    }
    const std::wstring widePath = path.toStdWString();
    struct _stat64 st {};
    if (::_wstat64(widePath.c_str(), &st) != 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("file does not exist or cannot be accessed");
        }
        return false;
    }
    if ((st.st_mode & _S_IFMT) != _S_IFREG) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("path is not a regular file");
        }
        return false;
    }
    const QFileInfo fi(path);
    if (!fi.isReadable()) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("file is not readable");
        }
        return false;
    }
    return true;
#else
    const QByteArray encoded = QFile::encodeName(path);
    if (encoded.isEmpty() || encoded.indexOf('\0') >= 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("invalid encoded file path");
        }
        return false;
    }

    struct stat st {};
    if (::stat(encoded.constData(), &st) != 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("file does not exist or cannot be accessed");
        }
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("path is not a regular file");
        }
        return false;
    }

    const QString canonical = QFileInfo(path).canonicalFilePath();
    if (canonical.isEmpty()) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("unable to resolve canonical file path");
        }
        return false;
    }
    if (canonical == QStringLiteral("/proc") || canonical.startsWith(QStringLiteral("/proc/")) ||
        canonical == QStringLiteral("/sys") || canonical.startsWith(QStringLiteral("/sys/")) ||
        canonical == QStringLiteral("/dev") || canonical.startsWith(QStringLiteral("/dev/"))) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("pseudo-filesystem or device path is not allowed");
        }
        return false;
    }
    if (::access(encoded.constData(), R_OK) != 0) {
        if (reasonOut) {
            *reasonOut = QStringLiteral("file is not readable");
        }
        return false;
    }
    return true;
#endif
}

class ObsDataItemGuard {
public:
    explicit ObsDataItemGuard(obs_data_item_t *item = nullptr) noexcept : item_(item) {}
    ~ObsDataItemGuard() noexcept { release(); }

    ObsDataItemGuard(const ObsDataItemGuard &) = delete;
    ObsDataItemGuard &operator=(const ObsDataItemGuard &) = delete;

    ObsDataItemGuard(ObsDataItemGuard &&other) noexcept : item_(other.item_)
    {
        other.item_ = nullptr;
    }

    ObsDataItemGuard &operator=(ObsDataItemGuard &&other) noexcept
    {
        if (this != &other) {
            release();
            item_ = other.item_;
            other.item_ = nullptr;
        }
        return *this;
    }

    [[nodiscard]] obs_data_item_t *get() const noexcept { return item_; }
    [[nodiscard]] explicit operator bool() const noexcept { return item_ != nullptr; }

    bool next() noexcept
    {
        if (!item_) {
            return false;
        }
        obs_data_item_next(&item_);
        return item_ != nullptr;
    }

    void release() noexcept
    {
        if (item_) {
            obs_data_item_release(&item_);
            item_ = nullptr;
        }
    }

private:
    obs_data_item_t *item_ = nullptr;
};

[[nodiscard]] inline QString hashCollectionKeySha256(const QString &collectionName)
{
    const QByteArray digest = QCryptographicHash::hash(
        collectionName.toUtf8(),
        QCryptographicHash::Sha256);
    return QString::fromLatin1(digest.toHex());
}

} // namespace validation
} // namespace obs_inputswitcher
