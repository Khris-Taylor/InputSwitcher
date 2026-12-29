#include "core/LicenseManager.hpp"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTimer>
#include <QUuid>

#ifndef INPUTSWITCHER_LICENSE_STANDALONE_TEST
#include <obs-frontend-api.h>
#include <obs-module.h>
#include <util/platform.h>
#endif

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <winioctl.h>
#elif defined(__linux__)
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

namespace lg = obs_inputswitcher::license_gate;

namespace {

constexpr const char *kSettingsOrg = "InputSwitcher";
constexpr const char *kSettingsApp = "License";
constexpr const char *kKeyLicenseString = "licenseKey";
constexpr const char *kKeyTrialAnchor = "trialAnchor";
constexpr const char *kKeyFallbackMid = "fallbackMid";
constexpr int kHeartbeatIntervalMs = 15 * 60 * 1000; // 15 minutes

std::atomic<LicenseManager *> s_instance{nullptr};

QString readTrimmedTextFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return QString::fromUtf8(file.readAll()).trimmed();
}

#ifdef _WIN32
QString readWindowsMachineGuid()
{
    wchar_t buf[256] = {};
    DWORD bufBytes = sizeof(buf);
    const LONG rc = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Cryptography",
        L"MachineGuid",
        RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
        nullptr,
        buf,
        &bufBytes);
    if (rc == ERROR_SUCCESS && bufBytes >= sizeof(wchar_t)) {
        return QString::fromWCharArray(buf).trimmed();
    }
    return {};
}
#endif

QByteArray hashMachineIdSeed(const QString &seed)
{
    const QByteArray salted = QByteArray("inputswitcher-mid-v1:") + seed.trimmed().toUtf8();
    return QCryptographicHash::hash(salted, QCryptographicHash::Sha256).toHex().left(16);
}

bool isValidHardwareSerial(const QString &raw)
{
    const QString trimmed = raw.trimmed();
    if (trimmed.isEmpty()) {
        return false;
    }

    const QString lower = trimmed.toLower();
    static const char *const kPlaceholders[] = {
        "default string",
        "to be filled by o.e.m.",
        "to be filled by oem",
        "not specified",
        "not applicable",
        "none",
        "n/a",
        "invalid",
        "system serial number",
        "chassis serial number",
        "base board serial number",
        "bsn12345678901234567",
        "mb-1234567890",
        "123456789",
        "0123456789",
        "unknown",
        "empty",
        "oem",
        "serial",
        "xxxxxxxx",
    };
    for (const char *ph : kPlaceholders) {
        if (lower == QLatin1String(ph)) {
            return false;
        }
    }

    QString alnum;
    alnum.reserve(trimmed.size());
    for (const QChar ch : trimmed) {
        if (ch.isLetterOrNumber() && ch.unicode() < 128) {
            alnum.append(ch.toUpper());
        }
    }
    if (alnum.size() < 6) {
        return false;
    }

    bool allSame = true;
    const QChar first = alnum.at(0);
    for (int i = 1; i < alnum.size(); ++i) {
        if (alnum.at(i) != first) {
            allSame = false;
            break;
        }
    }
    return !allSame;
}

QString normalizeDiskSerial(const QString &raw)
{
    if (!isValidHardwareSerial(raw)) {
        return {};
    }
    QString alnum;
    alnum.reserve(raw.size());
    for (const QChar ch : raw.trimmed()) {
        if (ch.isLetterOrNumber() && ch.unicode() < 128) {
            alnum.append(ch.toUpper());
        }
    }
    return alnum;
}

QString formatValidMac(const uint8_t mac[6])
{
    bool allZero = true;
    bool allFf = true;
    for (int i = 0; i < 6; ++i) {
        if (mac[i] != 0x00u) {
            allZero = false;
        }
        if (mac[i] != 0xFFu) {
            allFf = false;
        }
    }
    // Reject all-zero, broadcast (FF:..:FF), and multicast (LSB of first octet = 1).
    // Allow locally-administered bit (0x02) since real onboard PCI NICs sometimes carry it.
    if (allZero || allFf || (mac[0] & 0x01u) != 0) {
        return {};
    }
    return QString::asprintf("%02x:%02x:%02x:%02x:%02x:%02x",
                             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

bool parseMacText(const QString &text, uint8_t outMac[6])
{
    const QStringList parts = text.trimmed().split(QLatin1Char(':'));
    if (parts.size() != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) {
        bool ok = false;
        const uint val = parts.at(i).toUInt(&ok, 16);
        if (!ok || val > 0xFFu) {
            return false;
        }
        outMac[i] = static_cast<uint8_t>(val);
    }
    return true;
}

#ifdef _WIN32
bool isValidSmbiosUuid(const uint8_t uuid[16], QString *outCanonical)
{
    bool allSame = true;
    for (int i = 1; i < 16; ++i) {
        if (uuid[i] != uuid[0]) {
            allSame = false;
            break;
        }
    }
    if (allSame) {
        return false;
    }

    // SMBIOS 2.6+ encodes the first three fields little-endian, last 8 bytes big-endian.
    const uint32_t d1 = static_cast<uint32_t>(uuid[0]) |
                        (static_cast<uint32_t>(uuid[1]) << 8) |
                        (static_cast<uint32_t>(uuid[2]) << 16) |
                        (static_cast<uint32_t>(uuid[3]) << 24);
    const uint16_t d2 = static_cast<uint16_t>(uuid[4]) |
                        (static_cast<uint16_t>(uuid[5]) << 8);
    const uint16_t d3 = static_cast<uint16_t>(uuid[6]) |
                        (static_cast<uint16_t>(uuid[7]) << 8);

    const QString canonical = QString::asprintf(
        "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        d1, d2, d3,
        uuid[8], uuid[9],
        uuid[10], uuid[11], uuid[12], uuid[13], uuid[14], uuid[15]);

    static const char *const kDummyUuids[] = {
        "03000200-0400-0500-0006-000700080009",
        "00020003-0004-0005-0006-000700080009",
        "11111111-1111-1111-1111-111111111111",
        "01020304-0506-0708-090a-0b0c0d0e0f10",
    };
    for (const char *du : kDummyUuids) {
        if (canonical == QLatin1String(du)) {
            return false;
        }
    }
    if (canonical.startsWith(QLatin1String("deadbeef-")) ||
        canonical.startsWith(QLatin1String("12345678-"))) {
        return false;
    }

    if (outCanonical) {
        *outCanonical = canonical;
    }
    return true;
}

QString extractSmbiosString(const uint8_t *strArea, size_t strAreaLen, uint8_t oneBasedIndex)
{
    if (oneBasedIndex == 0 || !strArea || strAreaLen == 0) {
        return {};
    }
    size_t pos = 0;
    uint8_t curIdx = 1;
    while (pos < strAreaLen) {
        if (strArea[pos] == 0) {
            break;
        }
        size_t end = pos;
        while (end < strAreaLen && strArea[end] != 0) {
            ++end;
        }
        if (curIdx == oneBasedIndex) {
            return QString::fromLatin1(reinterpret_cast<const char *>(strArea + pos),
                                       static_cast<int>(end - pos));
        }
        pos = end + 1;
        ++curIdx;
    }
    return {};
}

QString probeWindowsSmbiosSeed()
{
    constexpr DWORD kRsmb = 0x52534D42u; // 'RSMB'
    const UINT required = GetSystemFirmwareTable(kRsmb, 0, nullptr, 0);
    if (required < 12 || required > 16u * 1024u * 1024u) {
        return {};
    }
    std::vector<uint8_t> buf(required, 0);
    const UINT got = GetSystemFirmwareTable(kRsmb, 0, buf.data(), required);
    if (got < 12 || got > required) {
        return {};
    }

    // RawSMBIOSData header: 4 bytes metadata + DWORD Length at offset 4.
    uint32_t tableLen = 0;
    std::memcpy(&tableLen, buf.data() + 4, sizeof(tableLen));
    const size_t avail = static_cast<size_t>(got) - 8;
    const size_t dataLen = std::min<size_t>(tableLen, avail);
    const uint8_t *data = buf.data() + 8;

    QString type1Uuid;
    QString type2Serial;

    size_t pos = 0;
    while (pos + 4 <= dataLen) {
        const uint8_t type = data[pos];
        const uint8_t structLen = data[pos + 1];
        if (structLen < 4 || pos + structLen > dataLen) {
            break;
        }

        // Unformatted string section starts after structLen and ends at double NUL.
        const size_t strStart = pos + structLen;
        size_t nextPos = dataLen;
        for (size_t cur = strStart; cur + 1 < dataLen; ++cur) {
            if (data[cur] == 0 && data[cur + 1] == 0) {
                nextPos = cur + 2;
                break;
            }
        }
        const size_t strAreaLen = (nextPos >= strStart + 2) ? (nextPos - strStart - 2) : 0;

        if (type == 1 && structLen >= 0x18 && type1Uuid.isEmpty()) {
            QString cand;
            if (isValidSmbiosUuid(data + pos + 8, &cand)) {
                type1Uuid = cand;
            }
        } else if (type == 2 && structLen >= 8 && type2Serial.isEmpty()) {
            const uint8_t serialStrIdx = data[pos + 7];
            const QString rawSerial = extractSmbiosString(data + strStart, strAreaLen, serialStrIdx);
            const QString norm = normalizeDiskSerial(rawSerial);
            if (!norm.isEmpty()) {
                type2Serial = norm;
            }
        } else if (type == 127) {
            break;
        }

        if (nextPos <= pos) {
            break;
        }
        pos = nextPos;
    }

    if (!type1Uuid.isEmpty()) {
        return QStringLiteral("hw-smbios:") + type1Uuid;
    }
    if (!type2Serial.isEmpty()) {
        return QStringLiteral("hw-smbios-board:") + type2Serial;
    }
    return {};
}

QString formatGuidBracedUpper(const GUID &g)
{
    return QString::asprintf(
        "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        static_cast<unsigned long>(g.Data1),
        static_cast<unsigned int>(g.Data2),
        static_cast<unsigned int>(g.Data3),
        g.Data4[0], g.Data4[1],
        g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
}

bool isPciNetworkAdapterGuid(const GUID &guid)
{
    const QString keyPath = QStringLiteral(
        "SYSTEM\\CurrentControlSet\\Control\\Network\\{4D36E972-E325-11CE-BFC1-08002BE10318}\\%1\\Connection")
                                .arg(formatGuidBracedUpper(guid));
    const std::wstring wPath = keyPath.toStdWString();
    wchar_t buf[512] = {};
    DWORD bufBytes = sizeof(buf);
    const LONG rc = RegGetValueW(
        HKEY_LOCAL_MACHINE,
        wPath.c_str(),
        L"PnpInstanceID",
        RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY,
        nullptr,
        buf,
        &bufBytes);
    if (rc != ERROR_SUCCESS || bufBytes < sizeof(wchar_t)) {
        return false;
    }
    const QString pnpId = QString::fromWCharArray(buf).trimmed();
    return pnpId.startsWith(QLatin1String("PCI\\"), Qt::CaseInsensitive);
}

QString probeWindowsPciMacSeed()
{
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table) {
        return {};
    }

    QStringList ethMacs;
    QStringList wifiMacs;

    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const MIB_IF_ROW2 &row = table->Table[i];
        if (!row.InterfaceAndOperStatusFlags.HardwareInterface) {
            continue;
        }
        if (row.TunnelType != TUNNEL_TYPE_NONE || row.PhysicalAddressLength != 6) {
            continue;
        }
        if (row.Type != IF_TYPE_ETHERNET_CSMACD && row.Type != IF_TYPE_IEEE80211) {
            continue;
        }
        if (!isPciNetworkAdapterGuid(row.InterfaceGuid)) {
            continue;
        }

        uint8_t addr[6] = {};
        std::memcpy(addr, row.PermanentPhysicalAddress, 6);
        QString macStr = formatValidMac(addr);
        if (macStr.isEmpty()) {
            std::memcpy(addr, row.PhysicalAddress, 6);
            macStr = formatValidMac(addr);
        }
        if (macStr.isEmpty()) {
            continue;
        }

        const bool isWifi =
            (row.Type == IF_TYPE_IEEE80211) ||
            (row.PhysicalMediumType == NdisPhysicalMediumNative802_11) ||
            (row.PhysicalMediumType == NdisPhysicalMediumWirelessLan);
        if (isWifi) {
            wifiMacs.append(macStr);
        } else {
            ethMacs.append(macStr);
        }
    }

    FreeMibTable(table);

    if (!ethMacs.isEmpty()) {
        ethMacs.sort();
        return QStringLiteral("hw-mac:") + ethMacs.first();
    }
    if (!wifiMacs.isEmpty()) {
        wifiMacs.sort();
        return QStringLiteral("hw-mac:") + wifiMacs.first();
    }
    return {};
}

QString probeWindowsInternalDiskSeed()
{
    QStringList nvmeSerials;
    QStringList otherSerials;

    for (int idx = 0; idx < 8; ++idx) {
        const QString devPath = QStringLiteral("\\\\.\\PhysicalDrive%1").arg(idx);
        const std::wstring wPath = devPath.toStdWString();
        HANDLE h = CreateFileW(
            wPath.c_str(),
            0,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            continue;
        }

        STORAGE_PROPERTY_QUERY query{};
        query.PropertyId = StorageDeviceProperty;
        query.QueryType = PropertyStandardQuery;

        std::vector<uint8_t> outBuf(4096, 0);
        DWORD bytesReturned = 0;
        const BOOL ok = DeviceIoControl(
            h,
            IOCTL_STORAGE_QUERY_PROPERTY,
            &query,
            sizeof(query),
            outBuf.data(),
            static_cast<DWORD>(outBuf.size()),
            &bytesReturned,
            nullptr);
        CloseHandle(h);

        if (!ok || bytesReturned < sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            continue;
        }

        const auto *desc = reinterpret_cast<const STORAGE_DEVICE_DESCRIPTOR *>(outBuf.data());
        if (desc->RemovableMedia) {
            continue;
        }

        const bool internalBus =
            (desc->BusType == BusTypeNvme) ||
            (desc->BusType == BusTypeSata) ||
            (desc->BusType == BusTypeSas) ||
            (desc->BusType == BusTypeAta) ||
            (desc->BusType == BusTypeScsi) ||
            (desc->BusType == BusTypeRAID);
        if (!internalBus) {
            continue;
        }

        if (desc->SerialNumberOffset < sizeof(STORAGE_DEVICE_DESCRIPTOR) ||
            desc->SerialNumberOffset >= bytesReturned) {
            continue;
        }

        const char *ptr = reinterpret_cast<const char *>(outBuf.data() + desc->SerialNumberOffset);
        const size_t maxLen = bytesReturned - desc->SerialNumberOffset;
        size_t len = 0;
        while (len < maxLen && ptr[len] != '\0') {
            ++len;
        }
        const QString norm = normalizeDiskSerial(QString::fromLatin1(ptr, static_cast<int>(len)));
        if (norm.isEmpty()) {
            continue;
        }

        if (desc->BusType == BusTypeNvme) {
            nvmeSerials.append(norm);
        } else {
            otherSerials.append(norm);
        }
    }

    if (!nvmeSerials.isEmpty()) {
        nvmeSerials.sort();
        return QStringLiteral("hw-disk:") + nvmeSerials.first();
    }
    if (!otherSerials.isEmpty()) {
        otherSerials.sort();
        return QStringLiteral("hw-disk:") + otherSerials.first();
    }
    return {};
}
#elif defined(__linux__)
QString probeLinuxPciMacSeed()
{
    QDir netDir(QStringLiteral("/sys/class/net"));
    const QStringList ifaces = netDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    if (ifaces.isEmpty()) {
        return {};
    }

    const int sockFd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    QStringList ethMacs;
    QStringList wifiMacs;

    for (const QString &iface : ifaces) {
        const QString ifacePath = netDir.filePath(iface);
        const QString devPath = ifacePath + QLatin1String("/device");
        if (!QFileInfo::exists(devPath)) {
            continue;
        }
        const QString subsys = QFileInfo(devPath + QLatin1String("/subsystem")).canonicalFilePath();
        if (!subsys.endsWith(QLatin1String("/pci"))) {
            continue;
        }
        if (readTrimmedTextFile(ifacePath + QLatin1String("/type")) != QLatin1String("1")) {
            continue;
        }

        QString macStr;
        if (sockFd >= 0) {
            alignas(struct ethtool_perm_addr)
                uint8_t buf[sizeof(struct ethtool_perm_addr) + 32] = {};
            auto *epa = reinterpret_cast<struct ethtool_perm_addr *>(buf);
            epa->cmd = ETHTOOL_GPERMADDR;
            epa->size = 32;

            struct ifreq ifr{};
            const QByteArray ifBytes = iface.toLatin1();
            const size_t copyLen = std::min<size_t>(static_cast<size_t>(ifBytes.size()), IFNAMSIZ - 1);
            std::memcpy(ifr.ifr_name, ifBytes.constData(), copyLen);
            ifr.ifr_data = reinterpret_cast<char *>(buf);

            if (::ioctl(sockFd, SIOCETHTOOL, &ifr) == 0 && epa->size >= 6) {
                macStr = formatValidMac(buf + sizeof(struct ethtool_perm_addr));
            }
        }

        if (macStr.isEmpty()) {
            uint8_t rawMac[6] = {};
            if (parseMacText(readTrimmedTextFile(ifacePath + QLatin1String("/address")), rawMac)) {
                macStr = formatValidMac(rawMac);
            }
        }
        if (macStr.isEmpty()) {
            continue;
        }

        const bool isWifi =
            QFileInfo::exists(ifacePath + QLatin1String("/wireless")) ||
            readTrimmedTextFile(ifacePath + QLatin1String("/uevent")).contains(QLatin1String("DEVTYPE=wlan"));
        if (isWifi) {
            wifiMacs.append(macStr);
        } else {
            ethMacs.append(macStr);
        }
    }

    if (sockFd >= 0) {
        ::close(sockFd);
    }

    if (!ethMacs.isEmpty()) {
        ethMacs.sort();
        return QStringLiteral("hw-mac:") + ethMacs.first();
    }
    if (!wifiMacs.isEmpty()) {
        wifiMacs.sort();
        return QStringLiteral("hw-mac:") + wifiMacs.first();
    }
    return {};
}

QString probeLinuxInternalDiskSeed()
{
    QDir blockDir(QStringLiteral("/sys/block"));

    // 1) Prioritize NVMe internal drives
    QStringList nvmeSerials;
    const QStringList nvmeDevs = blockDir.entryList({QStringLiteral("nvme*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &dev : nvmeDevs) {
        const QString devPath = blockDir.filePath(dev);
        if (readTrimmedTextFile(devPath + QLatin1String("/removable")) != QLatin1String("0")) {
            continue;
        }
        const QString norm = normalizeDiskSerial(readTrimmedTextFile(devPath + QLatin1String("/device/serial")));
        if (!norm.isEmpty()) {
            nvmeSerials.append(norm);
        }
    }
    if (!nvmeSerials.isEmpty()) {
        nvmeSerials.sort();
        return QStringLiteral("hw-disk:") + nvmeSerials.first();
    }

    // 2) Prioritize SATA/ATA serials exposed via /dev/disk/by-id/ata-*
    QStringList sataSerials;
    QDir byIdDir(QStringLiteral("/dev/disk/by-id"));
    const QStringList byIdLinks = byIdDir.entryList({QStringLiteral("ata-*")}, QDir::AllEntries | QDir::NoDotAndDotDot);
    for (const QString &entry : byIdLinks) {
        if (!entry.startsWith(QLatin1String("ata-")) || entry.contains(QLatin1String("-part"))) {
            continue;
        }
        const int usPos = entry.lastIndexOf(QLatin1Char('_'));
        if (usPos <= 4 || usPos + 1 >= entry.size()) {
            continue;
        }
        const QString norm = normalizeDiskSerial(entry.mid(usPos + 1));
        if (!norm.isEmpty()) {
            sataSerials.append(norm);
        }
    }
    if (!sataSerials.isEmpty()) {
        sataSerials.sort();
        return QStringLiteral("hw-disk:") + sataSerials.first();
    }

    // 3) Fallback to non-USB internal sd*/vd* block devices (serial or wwid)
    QStringList otherSerials;
    const QStringList otherDevs = blockDir.entryList({QStringLiteral("sd*"), QStringLiteral("vd*")},
                                                      QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &dev : otherDevs) {
        const QString devPath = blockDir.filePath(dev);
        if (readTrimmedTextFile(devPath + QLatin1String("/removable")) != QLatin1String("0")) {
            continue;
        }
        const QString canonDev = QFileInfo(devPath + QLatin1String("/device")).canonicalFilePath();
        if (canonDev.contains(QLatin1String("/usb"), Qt::CaseInsensitive)) {
            continue;
        }
        QString norm = normalizeDiskSerial(readTrimmedTextFile(devPath + QLatin1String("/device/serial")));
        if (norm.isEmpty()) {
            norm = normalizeDiskSerial(readTrimmedTextFile(devPath + QLatin1String("/device/wwid")));
        }
        if (!norm.isEmpty()) {
            otherSerials.append(norm);
        }
    }
    if (!otherSerials.isEmpty()) {
        otherSerials.sort();
        return QStringLiteral("hw-disk:") + otherSerials.first();
    }
    return {};
}
#endif

QString computeOsFallbackMachineIdRaw()
{
    QString osId;
#ifdef _WIN32
    osId = readWindowsMachineGuid();
#else
    osId = readTrimmedTextFile(QStringLiteral("/etc/machine-id"));
    if (osId.isEmpty()) {
        osId = readTrimmedTextFile(QStringLiteral("/var/lib/dbus/machine-id"));
    }
#endif
    if (osId.isEmpty()) {
        const QByteArray qtId = QSysInfo::machineUniqueId();
        if (!qtId.isEmpty()) {
            osId = QString::fromUtf8(qtId).trimmed();
        }
    }
    if (osId.isEmpty()) {
        QSettings fallback(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
        osId = fallback.value(QString::fromLatin1(kKeyFallbackMid)).toString().trimmed();
        if (osId.isEmpty()) {
            osId = QUuid::createUuid().toString(QUuid::WithoutBraces);
            fallback.setValue(QString::fromLatin1(kKeyFallbackMid), osId);
            fallback.sync();
        }
    }
    return QString::fromLatin1(hashMachineIdSeed(osId));
}

std::unique_ptr<QSettings> openLicenseSettings(const QString &testSettingsPath)
{
    if (!testSettingsPath.isEmpty()) {
        return std::make_unique<QSettings>(testSettingsPath, QSettings::IniFormat);
    }
    return std::make_unique<QSettings>(QString::fromLatin1(kSettingsOrg),
                                       QString::fromLatin1(kSettingsApp));
}

} // namespace

LicenseManager::LicenseManager(QObject *parent)
    : QObject(parent)
{
    if (!s_instance.load(std::memory_order_acquire)) {
        s_instance.store(this, std::memory_order_release);
    }
}

LicenseManager::~LicenseManager()
{
    shutdown();
    LicenseManager *expected = this;
    s_instance.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

LicenseManager *LicenseManager::instance()
{
    return s_instance.load(std::memory_order_acquire);
}

lg::LicenseCapabilityProof LicenseManager::currentGlobalProof()
{
    if (LicenseManager *mgr = instance()) {
        return mgr->capabilityProof();
    }
    // Fail-closed (Free limits) if no LicenseManager is instantiated
    return lg::LicenseCapabilityProof{};
}

QString LicenseManager::formatMachineIdDisplay(const QString &rawHex)
{
    const QString norm = lg::detail::normalizeHexMachineId(rawHex).toUpper();
    if (norm.size() != 16) {
        return norm;
    }
    return QStringLiteral("%1-%2-%3-%4")
        .arg(norm.mid(0, 4), norm.mid(4, 4), norm.mid(8, 4), norm.mid(12, 4));
}

QStringList LicenseManager::computeSystemMachineIdCandidates()
{
    QStringList candidates;
    auto addSeed = [&candidates](const QString &seed) {
        if (seed.isEmpty()) {
            return;
        }
        const QString h = QString::fromLatin1(hashMachineIdSeed(seed));
        if (h.size() == 16 && !candidates.contains(h)) {
            candidates.append(h);
        }
    };

#ifdef _WIN32
    addSeed(probeWindowsSmbiosSeed());
    addSeed(probeWindowsPciMacSeed());
    addSeed(probeWindowsInternalDiskSeed());
#elif defined(__linux__)
    addSeed(probeLinuxPciMacSeed());
    addSeed(probeLinuxInternalDiskSeed());
#endif

    if (candidates.isEmpty()) {
        const QString osFallback = computeOsFallbackMachineIdRaw();
        if (osFallback.size() == 16) {
            candidates.append(osFallback);
        }
    }
    return candidates;
}

QString LicenseManager::computeSystemMachineIdRaw()
{
    const QStringList candidates = computeSystemMachineIdCandidates();
    return candidates.isEmpty() ? QString() : candidates.first();
}

void LicenseManager::setBroadcastActiveCallback(std::function<bool()> callback)
{
    std::lock_guard<std::mutex> lock(mutex_);
    broadcastActiveCb_ = std::move(callback);
}

void LicenseManager::setTestOverrides(const QString &settingsFilePath,
                                      const QString &mirrorAnchorPath,
                                      const QString &machineIdOverride,
                                      std::function<int64_t()> clockOverride,
                                      const uint8_t *customPubKey)
{
    std::lock_guard<std::mutex> lock(mutex_);
    testSettingsPath_ = settingsFilePath;
    testMirrorPath_ = mirrorAnchorPath;
    if (!machineIdOverride.isEmpty()) {
        machineIdRaw_ = lg::detail::normalizeHexMachineId(machineIdOverride);
        machineIdCandidates_ = {machineIdRaw_};
    }
    clockOverride_ = std::move(clockOverride);
    if (customPubKey) {
        std::memcpy(testPubKey_.data(), customPubKey, 32);
        hasTestPubKey_ = true;
    } else {
        hasTestPubKey_ = false;
    }
}

void LicenseManager::setTestMachineIdCandidates(const QStringList &candidates)
{
    std::lock_guard<std::mutex> lock(mutex_);
    machineIdCandidates_.clear();
    if (machineIdRaw_.size() == 16) {
        machineIdCandidates_.append(machineIdRaw_);
    }
    for (const QString &cand : candidates) {
        const QString norm = lg::detail::normalizeHexMachineId(cand);
        if (norm.size() == 16 && !machineIdCandidates_.contains(norm)) {
            machineIdCandidates_.append(norm);
        }
    }
    if (initialized_) {
        rebuildCachedStateLocked();
    }
}

void LicenseManager::initialize()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (initialized_) {
            return;
        }
        initialized_ = true;
        shutDown_.store(false, std::memory_order_release);

        if (machineIdRaw_.size() != 16) {
            machineIdCandidates_ = computeSystemMachineIdCandidates();
            machineIdRaw_ = machineIdCandidates_.isEmpty() ? QString() : machineIdCandidates_.first();
        } else if (machineIdCandidates_.isEmpty()) {
            machineIdCandidates_ = {machineIdRaw_};
        }

        loadStoredLicenseKey();
        loadOrInitializeTrialAnchor();
        rebuildCachedStateLocked();
    }

    if (!heartbeatTimer_) {
        heartbeatTimer_ = new QTimer(this);
        heartbeatTimer_->setInterval(kHeartbeatIntervalMs);
        connect(heartbeatTimer_, &QTimer::timeout, this, &LicenseManager::refreshState);
        heartbeatTimer_->start();
    }

    emit licenseStateChanged();
}

void LicenseManager::shutdown()
{
    if (shutDown_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (heartbeatTimer_) {
        heartbeatTimer_->stop();
        heartbeatTimer_->deleteLater();
        heartbeatTimer_ = nullptr;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_ && trialAnchor_.valid) {
        const int64_t now = nowUtcSeconds();
        if (now > trialAnchor_.lastSeenUtc) {
            trialAnchor_.lastSeenUtc = now;
            persistTrialAnchor(trialAnchor_);
        }
    }
}

LicenseStatusInfo LicenseManager::statusInfo() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cachedInfo_;
}

lg::LicenseCapabilityProof LicenseManager::capabilityProof() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return cachedProof_;
}

QString LicenseManager::machineIdRaw() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return machineIdRaw_;
}

QStringList LicenseManager::machineIdCandidates() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return machineIdCandidates_;
}

QString LicenseManager::machineIdDisplay() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return formatMachineIdDisplay(machineIdRaw_);
}

QString LicenseManager::installedLicenseKey() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return storedLicenseKey_;
}

bool LicenseManager::activateLicenseKey(const QString &rawKey, lg::KeyVerifyError *errOut)
{
    lg::KeyVerifyError verifyErr = lg::KeyVerifyError::InvalidFormat;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (machineIdRaw_.size() != 16) {
            machineIdCandidates_ = computeSystemMachineIdCandidates();
            machineIdRaw_ = machineIdCandidates_.isEmpty() ? QString() : machineIdCandidates_.first();
        } else if (machineIdCandidates_.isEmpty()) {
            machineIdCandidates_ = {machineIdRaw_};
        }
        const uint8_t *pubPtr = hasTestPubKey_ ? testPubKey_.data() : nullptr;
        verifyErr = lg::parseAndVerifyLicenseKey(
            rawKey, machineIdRaw_, nullptr, pubPtr, &machineIdCandidates_);
        if (verifyErr != lg::KeyVerifyError::Ok) {
            if (errOut) {
                *errOut = verifyErr;
            }
            return false;
        }
        storedLicenseKey_ = rawKey.trimmed();
        persistStoredLicenseKey(storedLicenseKey_);
        rebuildCachedStateLocked();
    }
    if (errOut) {
        *errOut = lg::KeyVerifyError::Ok;
    }
    emit licenseStateChanged();
    return true;
}

void LicenseManager::deactivateLicense()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        storedLicenseKey_.clear();
        persistStoredLicenseKey(QString());
        rebuildCachedStateLocked();
    }
    emit licenseStateChanged();
}

void LicenseManager::refreshState()
{
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!initialized_ || shutDown_.load(std::memory_order_acquire)) {
            return;
        }
        const LicenseStatusKind prevStatus = cachedInfo_.status;
        const int prevDays = cachedInfo_.trialDaysRemaining;
        const bool prevGrace = cachedInfo_.liveGraceActive;

        const int64_t now = nowUtcSeconds();
        if (trialAnchor_.valid) {
            if ((now + lg::kClockRollbackToleranceSec) < trialAnchor_.lastSeenUtc) {
                trialAnchor_.clockTampered = true;
                persistTrialAnchor(trialAnchor_);
            } else if (now > trialAnchor_.lastSeenUtc) {
                if (trialAnchor_.clockTampered && now >= trialAnchor_.lastSeenUtc) {
                    trialAnchor_.clockTampered = false;
                }
                trialAnchor_.lastSeenUtc = now;
                persistTrialAnchor(trialAnchor_);
            }
        }
        rebuildCachedStateLocked();
        changed = (cachedInfo_.status != prevStatus) ||
                  (cachedInfo_.trialDaysRemaining != prevDays) ||
                  (cachedInfo_.liveGraceActive != prevGrace);
    }
    if (changed) {
        emit licenseStateChanged();
    }
}

int64_t LicenseManager::nowUtcSeconds() const
{
    if (clockOverride_) {
        return clockOverride_();
    }
    return static_cast<int64_t>(QDateTime::currentSecsSinceEpoch());
}

QString LicenseManager::resolveMirrorAnchorPath() const
{
    if (!testMirrorPath_.isEmpty()) {
        return testMirrorPath_;
    }
#ifndef INPUTSWITCHER_LICENSE_STANDALONE_TEST
    if (char *cfgPath = obs_module_config_path(".is_tstate")) {
        const QString result = QString::fromUtf8(cfgPath);
        bfree(cfgPath);
        if (!result.isEmpty()) {
            return result;
        }
    }
#endif
    const QString appCfg = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    return QDir(appCfg).filePath(QStringLiteral("InputSwitcher/.is_tstate"));
}

QString LicenseManager::encodeAnchorBlob(const TrialAnchor &anchor) const
{
    const std::array<uint8_t, 32> pubKey =
        hasTestPubKey_ ? testPubKey_ : lg::detail::reconstructEmbeddedPublicKey();
    const QByteArray mac = lg::detail::computeTrialHmac(
        anchor.firstSeenUtc,
        anchor.lastSeenUtc,
        anchor.clockTampered,
        machineIdRaw_,
        pubKey);

    QJsonObject obj;
    obj.insert(QStringLiteral("v"), 1);
    obj.insert(QStringLiteral("f"), static_cast<double>(anchor.firstSeenUtc));
    obj.insert(QStringLiteral("l"), static_cast<double>(anchor.lastSeenUtc));
    obj.insert(QStringLiteral("t"), anchor.clockTampered ? 1 : 0);
    obj.insert(QStringLiteral("m"), QString::fromLatin1(mac.toHex()));
    return QString::fromUtf8(QJsonDocument(obj).toJson(QJsonDocument::Compact));
}

LicenseManager::TrialAnchor LicenseManager::decodeAnchorBlob(const QString &blob) const
{
    TrialAnchor out;
    if (blob.trimmed().isEmpty()) {
        return out;
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(blob.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        return out;
    }
    const QJsonObject obj = doc.object();
    if (obj.value(QStringLiteral("v")).toInt(0) != 1) {
        return out;
    }
    const int64_t f = static_cast<int64_t>(obj.value(QStringLiteral("f")).toDouble(0.0));
    const int64_t l = static_cast<int64_t>(obj.value(QStringLiteral("l")).toDouble(0.0));
    const bool t = (obj.value(QStringLiteral("t")).toInt(0) != 0);
    const QByteArray storedMac = QByteArray::fromHex(obj.value(QStringLiteral("m")).toString().toLatin1());
    if (f <= 0 || l <= 0 || storedMac.size() != 32) {
        return out;
    }

    const std::array<uint8_t, 32> pubKey =
        hasTestPubKey_ ? testPubKey_ : lg::detail::reconstructEmbeddedPublicKey();
    const QByteArray expectedMac = lg::detail::computeTrialHmac(f, l, t, machineIdRaw_, pubKey);
    if (!lg::detail::constantTimeEqual(storedMac, expectedMac)) {
        return out;
    }

    out.firstSeenUtc = f;
    out.lastSeenUtc = l;
    out.clockTampered = t;
    out.valid = true;
    return out;
}

void LicenseManager::loadOrInitializeTrialAnchor()
{
    auto settings = openLicenseSettings(testSettingsPath_);
    const QString primaryBlob = settings->value(QString::fromLatin1(kKeyTrialAnchor)).toString();
    const QString mirrorPath = resolveMirrorAnchorPath();
    const QString mirrorBlob = readTrimmedTextFile(mirrorPath);

    const bool primaryPresent = !primaryBlob.trimmed().isEmpty();
    const bool mirrorPresent = !mirrorBlob.trimmed().isEmpty();

    const TrialAnchor primary = decodeAnchorBlob(primaryBlob);
    const TrialAnchor mirror = decodeAnchorBlob(mirrorBlob);
    const int64_t now = nowUtcSeconds();

    if (!primary.valid && !mirror.valid) {
        if (primaryPresent || mirrorPresent) {
            // Both anchors existed or were manually tampered/corrupted -> treat trial as expired
            trialAnchor_.firstSeenUtc = std::max<int64_t>(1, now - lg::kTrialDurationSec - 60);
            trialAnchor_.lastSeenUtc = now;
            trialAnchor_.clockTampered = false;
            trialAnchor_.valid = true;
        } else {
            // Genuine first run -> start 14-day Trial
            trialAnchor_.firstSeenUtc = now;
            trialAnchor_.lastSeenUtc = now;
            trialAnchor_.clockTampered = false;
            trialAnchor_.valid = true;
        }
        persistTrialAnchor(trialAnchor_);
        return;
    }

    if (primary.valid && mirror.valid) {
        trialAnchor_.firstSeenUtc = std::min(primary.firstSeenUtc, mirror.firstSeenUtc);
        trialAnchor_.lastSeenUtc = std::max(primary.lastSeenUtc, mirror.lastSeenUtc);
        trialAnchor_.clockTampered = primary.clockTampered || mirror.clockTampered;
        trialAnchor_.valid = true;
    } else if (primary.valid) {
        trialAnchor_ = primary;
    } else {
        trialAnchor_ = mirror;
    }

    if ((now + lg::kClockRollbackToleranceSec) < trialAnchor_.lastSeenUtc) {
        trialAnchor_.clockTampered = true;
    } else if (now >= trialAnchor_.lastSeenUtc) {
        trialAnchor_.clockTampered = false;
        trialAnchor_.lastSeenUtc = now;
    }

    persistTrialAnchor(trialAnchor_);
}

void LicenseManager::persistTrialAnchor(const TrialAnchor &anchor) const
{
    const QString encoded = encodeAnchorBlob(anchor);

    auto settings = openLicenseSettings(testSettingsPath_);
    settings->setValue(QString::fromLatin1(kKeyTrialAnchor), encoded);
    settings->sync();

    const QString mirrorPath = resolveMirrorAnchorPath();
    if (!mirrorPath.isEmpty()) {
        const QFileInfo fi(mirrorPath);
        QDir().mkpath(fi.absolutePath());
        QFile file(mirrorPath);
        if (file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
            file.write(encoded.toUtf8());
            file.flush();
        }
    }
}

void LicenseManager::loadStoredLicenseKey()
{
    auto settings = openLicenseSettings(testSettingsPath_);
    storedLicenseKey_ = settings->value(QString::fromLatin1(kKeyLicenseString)).toString().trimmed();
}

void LicenseManager::persistStoredLicenseKey(const QString &key) const
{
    auto settings = openLicenseSettings(testSettingsPath_);
    if (key.isEmpty()) {
        settings->remove(QString::fromLatin1(kKeyLicenseString));
    } else {
        settings->setValue(QString::fromLatin1(kKeyLicenseString), key);
    }
    settings->sync();
}

bool LicenseManager::checkBroadcastActive() const
{
    if (broadcastActiveCb_) {
        return broadcastActiveCb_();
    }
#ifndef INPUTSWITCHER_LICENSE_STANDALONE_TEST
    if (obs_frontend_streaming_active() || obs_frontend_recording_active()) {
        return true;
    }
#endif
    return false;
}

void LicenseManager::rebuildCachedStateLocked()
{
    const int64_t now = nowUtcSeconds();
    const std::array<uint8_t, 32> pubKey =
        hasTestPubKey_ ? testPubKey_ : lg::detail::reconstructEmbeddedPublicKey();

    const bool wasPreviouslyEntitledByTrial =
        (cachedInfo_.status == LicenseStatusKind::Trial);

    lg::LicenseCapabilityProof proof;
    proof.machineIdHex = machineIdRaw_;
    proof.machineIdCandidates = machineIdCandidates_;
    proof.rawLicenseKey = storedLicenseKey_;
    proof.trialFirstSeenUtc = trialAnchor_.firstSeenUtc;
    proof.trialLastSeenUtc = trialAnchor_.lastSeenUtc;
    proof.evaluatedNowUtc = now;
    proof.trialClockTampered = trialAnchor_.clockTampered;
    proof.hasTestPublicKeyOverride = hasTestPubKey_;
    if (hasTestPubKey_) {
        proof.testPublicKeyOverride = testPubKey_;
    }
    if (trialAnchor_.valid) {
        proof.trialSealMac = lg::detail::computeTrialHmac(
            trialAnchor_.firstSeenUtc,
            trialAnchor_.lastSeenUtc,
            trialAnchor_.clockTampered,
            machineIdRaw_,
            pubKey);
    }

    LicenseStatusInfo info;
    info.machineIdRaw = machineIdRaw_;
    info.machineIdDisplay = formatMachineIdDisplay(machineIdRaw_);

    // 1) Check installed Pro key first
    lg::ParsedLicenseKey parsed;
    const uint8_t *pubPtr = hasTestPubKey_ ? testPubKey_.data() : nullptr;
    if (!storedLicenseKey_.isEmpty() &&
        lg::parseAndVerifyLicenseKey(
            storedLicenseKey_, machineIdRaw_, &parsed, pubPtr, &machineIdCandidates_) ==
            lg::KeyVerifyError::Ok) {
        info.edition = parsed.edition;
        info.status = (parsed.edition == lg::LicenseEdition::ProSingle)
                          ? LicenseStatusKind::ProSingle
                          : LicenseStatusKind::ProPortable;
        info.orderId = parsed.orderId;
        info.holderName = parsed.holderName;
        info.holderEmail = parsed.holderEmail;
        info.holderDoc = parsed.holderDoc;
        liveGraceActive_ = false;
        proof.liveBroadcastGrace = false;
        cachedInfo_ = info;
        cachedProof_ = proof;
        return;
    }

    // 2) Evaluate 14-day offline Trial
    const int64_t trialEndUtc = trialAnchor_.firstSeenUtc + lg::kTrialDurationSec;
    info.trialEndUtc = trialEndUtc;

    const bool clockTampered =
        trialAnchor_.clockTampered ||
        (trialAnchor_.lastSeenUtc > 0 &&
         (now + lg::kClockRollbackToleranceSec) < trialAnchor_.lastSeenUtc);

    if (clockTampered) {
        liveGraceActive_ = false;
        info.status = LicenseStatusKind::TrialClockTampered;
        info.trialDaysRemaining = 0;
    } else if (trialAnchor_.valid && now < trialEndUtc) {
        const int64_t remSec = trialEndUtc - now;
        info.trialDaysRemaining = static_cast<int>((remSec + 86399) / 86400);
        info.status = LicenseStatusKind::Trial;
        liveGraceActive_ = false;
    } else {
        // Trial expired: check if we must preserve active live broadcast grace
        if ((wasPreviouslyEntitledByTrial || liveGraceActive_) && checkBroadcastActive()) {
            liveGraceActive_ = true;
            info.status = LicenseStatusKind::Trial;
            info.trialDaysRemaining = 0;
            info.liveGraceActive = true;
        } else {
            liveGraceActive_ = false;
            info.status = LicenseStatusKind::Free;
            info.trialDaysRemaining = 0;
        }
    }

    proof.liveBroadcastGrace = liveGraceActive_;
    cachedInfo_ = info;
    cachedProof_ = proof;
}
