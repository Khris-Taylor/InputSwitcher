#include "core/GpuMonitor.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <cwchar>
#include <map>
#include <string>
#define GPU_NVML_CALL __cdecl
#define GPU_PDH_CALL __stdcall
#else
#include <dlfcn.h>
#define GPU_NVML_CALL
#endif

#if defined(__linux__)
#include <QByteArray>
#include <QFile>
#endif

namespace {

template <typename Fn>
bool loadSymbol(void *lib, const char *name, Fn &out)
{
    if (!lib || !name) {
        return false;
    }
#if defined(_WIN32)
    FARPROC p = GetProcAddress(static_cast<HMODULE>(lib), name);
    if (!p) {
        return false;
    }
    out = reinterpret_cast<Fn>(p);
    return true;
#else
    void *p = dlsym(lib, name);
    if (!p) {
        return false;
    }
    static_assert(sizeof(Fn) == sizeof(void *), "Function pointer size mismatch");
    std::memcpy(&out, &p, sizeof(out));
    return true;
#endif
}

void closeLibrary(void *&lib)
{
    if (!lib) {
        return;
    }
#if defined(_WIN32)
    FreeLibrary(static_cast<HMODULE>(lib));
#else
    dlclose(lib);
#endif
    lib = nullptr;
}

struct NvmlUtilization {
    unsigned int gpu = 0;
    unsigned int memory = 0;
};

struct NvmlMemory {
    unsigned long long total = 0;
    unsigned long long free = 0;
    unsigned long long used = 0;
};

using NvmlInitFn = int(GPU_NVML_CALL *)();
using NvmlShutdownFn = int(GPU_NVML_CALL *)();
using NvmlDeviceGetCountFn = int(GPU_NVML_CALL *)(unsigned int *deviceCount);
using NvmlDeviceGetHandleByIndexFn = int(GPU_NVML_CALL *)(unsigned int index, void **device);
using NvmlDeviceGetNameFn = int(GPU_NVML_CALL *)(void *device, char *name, unsigned int length);
using NvmlDeviceGetUtilizationRatesFn = int(GPU_NVML_CALL *)(void *device, NvmlUtilization *utilization);
using NvmlDeviceGetEncoderUtilizationFn = int(GPU_NVML_CALL *)(void *device, unsigned int *utilization,
                                                                 unsigned int *samplingPeriodUs);
using NvmlDeviceGetMemoryInfoFn = int(GPU_NVML_CALL *)(void *device, NvmlMemory *memory);

#if defined(__linux__)
bool readUint64FromFile(const QString &path, uint64_t &out)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return false;
    }
    const QByteArray raw = file.readAll().trimmed();
    if (raw.isEmpty()) {
        return false;
    }
    bool ok = false;
    const qulonglong val = raw.toULongLong(&ok);
    if (!ok) {
        return false;
    }
    out = static_cast<uint64_t>(val);
    return true;
}

QString readTextFromFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return {};
    }
    return QString::fromUtf8(file.readAll()).trimmed();
}
#endif

#if defined(_WIN32)
constexpr DWORD kPdhFmtDouble = 0x00000200;
constexpr LONG kPdhStatusMoreData = static_cast<LONG>(0x800007D2L);

struct PdhFmtCounterValue {
    DWORD cStatus;
    union {
        LONG longValue;
        double doubleValue;
        LONGLONG largeValue;
        LPCSTR ansiStringValue;
        LPCWSTR wideStringValue;
    };
};

struct PdhFmtCounterValueItemW {
    LPWSTR szName;
    PdhFmtCounterValue fmtValue;
};

using PdhOpenQueryWFn = LONG(GPU_PDH_CALL *)(LPCWSTR dataSource, DWORD_PTR userData, void **query);
using PdhAddEnglishCounterWFn = LONG(GPU_PDH_CALL *)(void *query, LPCWSTR fullCounterPath,
                                                     DWORD_PTR userData, void **counter);
using PdhCollectQueryDataFn = LONG(GPU_PDH_CALL *)(void *query);
using PdhGetFormattedCounterArrayWFn = LONG(GPU_PDH_CALL *)(void *counter, DWORD format,
                                                            LPDWORD bufferSize, LPDWORD itemCount,
                                                            PdhFmtCounterValueItemW *itemBuffer);
using PdhCloseQueryFn = LONG(GPU_PDH_CALL *)(void *query);
#endif

} // namespace

struct GpuMonitor::NvmlApi {
    NvmlInitFn init = nullptr;
    NvmlShutdownFn shutdown = nullptr;
    NvmlDeviceGetCountFn getCount = nullptr;
    NvmlDeviceGetHandleByIndexFn getHandle = nullptr;
    NvmlDeviceGetNameFn getName = nullptr;
    NvmlDeviceGetUtilizationRatesFn getUtil = nullptr;
    NvmlDeviceGetEncoderUtilizationFn getEnc = nullptr;
    NvmlDeviceGetMemoryInfoFn getMem = nullptr;
};

#if defined(_WIN32)
struct GpuMonitor::PdhApi {
    PdhOpenQueryWFn openQuery = nullptr;
    PdhAddEnglishCounterWFn addEnglishCounter = nullptr;
    PdhCollectQueryDataFn collectQueryData = nullptr;
    PdhGetFormattedCounterArrayWFn getFormattedCounterArray = nullptr;
    PdhCloseQueryFn closeQuery = nullptr;
};
#endif

GpuMonitor::GpuMonitor() = default;

GpuMonitor::~GpuMonitor()
{
    shutdown();
}

void GpuMonitor::initialize()
{
    if (initialized_) {
        return;
    }
    initialized_ = true;

    if (initNvml()) {
        backend_ = Backend::Nvml;
        return;
    }

#if defined(__linux__)
    if (initLinuxSysfs()) {
        backend_ = Backend::LinuxSysfs;
        return;
    }
#elif defined(_WIN32)
    if (initWindowsPdh()) {
        backend_ = Backend::WindowsPdh;
        return;
    }
#endif

    backend_ = Backend::None;
}

void GpuMonitor::shutdown()
{
    shutdownNvml();
#if defined(_WIN32)
    shutdownWindowsPdh();
#elif defined(__linux__)
    sysfsBusyPath_.clear();
    sysfsVramUsedPath_.clear();
    sysfsVramTotalPath_.clear();
#endif
    gpuName_.clear();
    backend_ = Backend::None;
    initialized_ = false;
}

GpuTelemetrySample GpuMonitor::sample()
{
    if (!initialized_) {
        initialize();
    }

    switch (backend_) {
    case Backend::Nvml:
        return sampleNvml();
#if defined(__linux__)
    case Backend::LinuxSysfs:
        return sampleLinuxSysfs();
#elif defined(_WIN32)
    case Backend::WindowsPdh:
        return sampleWindowsPdh();
#endif
    case Backend::None:
    default:
        return {};
    }
}

bool GpuMonitor::initNvml()
{
#if defined(_WIN32)
    nvmlLib_ = static_cast<void *>(LoadLibraryA("nvml.dll"));
#else
    nvmlLib_ = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!nvmlLib_) {
        nvmlLib_ = dlopen("libnvidia-ml.so", RTLD_LAZY | RTLD_LOCAL);
    }
#endif
    if (!nvmlLib_) {
        return false;
    }

    auto api = std::make_unique<NvmlApi>();
    const bool hasInit = loadSymbol(nvmlLib_, "nvmlInit_v2", api->init) ||
                         loadSymbol(nvmlLib_, "nvmlInit", api->init);
    const bool hasShutdown = loadSymbol(nvmlLib_, "nvmlShutdown", api->shutdown);
    const bool hasHandle = loadSymbol(nvmlLib_, "nvmlDeviceGetHandleByIndex_v2", api->getHandle) ||
                           loadSymbol(nvmlLib_, "nvmlDeviceGetHandleByIndex", api->getHandle);
    const bool hasUtil = loadSymbol(nvmlLib_, "nvmlDeviceGetUtilizationRates", api->getUtil);

    if (!hasInit || !hasShutdown || !hasHandle || !hasUtil) {
        closeLibrary(nvmlLib_);
        return false;
    }

    if (!loadSymbol(nvmlLib_, "nvmlDeviceGetCount_v2", api->getCount)) {
        loadSymbol(nvmlLib_, "nvmlDeviceGetCount", api->getCount);
    }
    loadSymbol(nvmlLib_, "nvmlDeviceGetName", api->getName);
    loadSymbol(nvmlLib_, "nvmlDeviceGetEncoderUtilization", api->getEnc);
    loadSymbol(nvmlLib_, "nvmlDeviceGetMemoryInfo", api->getMem);

    nvml_ = std::move(api);

    if (nvml_->init() != 0) {
        shutdownNvml();
        return false;
    }
    nvmlInited_ = true;

    if (nvml_->getCount) {
        unsigned int count = 0;
        if (nvml_->getCount(&count) != 0 || count == 0) {
            shutdownNvml();
            return false;
        }
    }

    void *device = nullptr;
    if (nvml_->getHandle(0, &device) != 0 || !device) {
        shutdownNvml();
        return false;
    }
    nvmlDevice_ = device;

    if (nvml_->getName) {
        char buf[128] = {};
        if (nvml_->getName(nvmlDevice_, buf, sizeof(buf) - 1) == 0) {
            buf[sizeof(buf) - 1] = '\0';
            gpuName_ = QString::fromUtf8(buf).trimmed();
        }
    }

    return true;
}

GpuTelemetrySample GpuMonitor::sampleNvml()
{
    GpuTelemetrySample out;
    if (!nvml_ || !nvmlInited_ || !nvmlDevice_ || !nvml_->getUtil) {
        return out;
    }

    NvmlUtilization util;
    if (nvml_->getUtil(nvmlDevice_, &util) != 0) {
        return out;
    }

    out.available = true;
    out.gpuUtilPct = std::clamp<int>(static_cast<int>(util.gpu), 0, 100);
    out.gpuName = gpuName_;

    if (nvml_->getEnc) {
        unsigned int enc = 0;
        unsigned int periodUs = 0;
        if (nvml_->getEnc(nvmlDevice_, &enc, &periodUs) == 0) {
            out.encUtilPct = std::clamp<int>(static_cast<int>(enc), 0, 100);
        }
    }

    if (nvml_->getMem) {
        NvmlMemory mem;
        if (nvml_->getMem(nvmlDevice_, &mem) == 0 && mem.total > 0) {
            constexpr unsigned long long kBytesPerMb = 1024ULL * 1024ULL;
            out.vramUsedMb = static_cast<uint64_t>(mem.used / kBytesPerMb);
            out.vramTotalMb = static_cast<uint64_t>(mem.total / kBytesPerMb);
        }
    }

    return out;
}

void GpuMonitor::shutdownNvml()
{
    if (nvmlInited_ && nvml_ && nvml_->shutdown) {
        nvml_->shutdown();
    }
    nvmlInited_ = false;
    nvmlDevice_ = nullptr;
    nvml_.reset();
    closeLibrary(nvmlLib_);
}

#if defined(__linux__)
bool GpuMonitor::initLinuxSysfs()
{
    for (int i = 0; i < 8; ++i) {
        const QString devDir = QStringLiteral("/sys/class/drm/card%1/device").arg(i);
        const QString busyPath = devDir + QStringLiteral("/gpu_busy_percent");
        uint64_t testVal = 0;
        if (!readUint64FromFile(busyPath, testVal)) {
            continue;
        }

        sysfsBusyPath_ = busyPath;
        const QString usedPath = devDir + QStringLiteral("/mem_info_vram_used");
        const QString totalPath = devDir + QStringLiteral("/mem_info_vram_total");
        uint64_t totalVal = 0;
        if (readUint64FromFile(totalPath, totalVal) && totalVal > 0 &&
            readUint64FromFile(usedPath, testVal)) {
            sysfsVramUsedPath_ = usedPath;
            sysfsVramTotalPath_ = totalPath;
        }

        const QString prodName = readTextFromFile(devDir + QStringLiteral("/product_name"));
        if (!prodName.isEmpty()) {
            gpuName_ = prodName;
        } else {
            const QString vendor = readTextFromFile(devDir + QStringLiteral("/vendor")).toLower();
            if (vendor == QStringLiteral("0x1002")) {
                gpuName_ = QStringLiteral("AMD GPU");
            } else if (vendor == QStringLiteral("0x8086")) {
                gpuName_ = QStringLiteral("Intel GPU");
            } else if (vendor == QStringLiteral("0x10de")) {
                gpuName_ = QStringLiteral("NVIDIA GPU");
            }
        }
        return true;
    }
    return false;
}

GpuTelemetrySample GpuMonitor::sampleLinuxSysfs()
{
    GpuTelemetrySample out;
    if (sysfsBusyPath_.isEmpty()) {
        return out;
    }

    uint64_t busy = 0;
    if (!readUint64FromFile(sysfsBusyPath_, busy)) {
        return out;
    }

    out.available = true;
    out.gpuUtilPct = std::clamp<int>(static_cast<int>(busy), 0, 100);
    out.gpuName = gpuName_;

    if (!sysfsVramUsedPath_.isEmpty() && !sysfsVramTotalPath_.isEmpty()) {
        uint64_t usedBytes = 0;
        uint64_t totalBytes = 0;
        if (readUint64FromFile(sysfsVramUsedPath_, usedBytes) &&
            readUint64FromFile(sysfsVramTotalPath_, totalBytes) && totalBytes > 0) {
            constexpr uint64_t kBytesPerMb = 1024ULL * 1024ULL;
            out.vramUsedMb = usedBytes / kBytesPerMb;
            out.vramTotalMb = totalBytes / kBytesPerMb;
        }
    }

    return out;
}
#elif defined(_WIN32)
bool GpuMonitor::initWindowsPdh()
{
    pdhLib_ = static_cast<void *>(LoadLibraryA("pdh.dll"));
    if (!pdhLib_) {
        return false;
    }

    auto api = std::make_unique<PdhApi>();
    if (!loadSymbol(pdhLib_, "PdhOpenQueryW", api->openQuery) ||
        !loadSymbol(pdhLib_, "PdhAddEnglishCounterW", api->addEnglishCounter) ||
        !loadSymbol(pdhLib_, "PdhCollectQueryData", api->collectQueryData) ||
        !loadSymbol(pdhLib_, "PdhGetFormattedCounterArrayW", api->getFormattedCounterArray) ||
        !loadSymbol(pdhLib_, "PdhCloseQuery", api->closeQuery)) {
        closeLibrary(pdhLib_);
        return false;
    }

    pdh_ = std::move(api);

    if (pdh_->openQuery(nullptr, 0, &pdhQuery_) != 0 || !pdhQuery_) {
        shutdownWindowsPdh();
        return false;
    }

    if (pdh_->addEnglishCounter(pdhQuery_, L"\\GPU Engine(*)\\Utilization Percentage", 0, &pdhCounter_) != 0 ||
        !pdhCounter_) {
        shutdownWindowsPdh();
        return false;
    }

    if (pdh_->collectQueryData(pdhQuery_) != 0) {
        shutdownWindowsPdh();
        return false;
    }

    pdhPrimed_ = true;
    return true;
}

GpuTelemetrySample GpuMonitor::sampleWindowsPdh()
{
    GpuTelemetrySample out;
    if (!pdh_ || !pdhQuery_ || !pdhCounter_ || !pdhPrimed_) {
        return out;
    }

    if (pdh_->collectQueryData(pdhQuery_) != 0) {
        return out;
    }

    DWORD bufSize = 0;
    DWORD itemCount = 0;
    LONG status = pdh_->getFormattedCounterArray(pdhCounter_, kPdhFmtDouble, &bufSize, &itemCount, nullptr);
    if (status != kPdhStatusMoreData || bufSize == 0) {
        return out;
    }

    std::vector<uint8_t> buffer(bufSize);
    auto *items = reinterpret_cast<PdhFmtCounterValueItemW *>(buffer.data());
    status = pdh_->getFormattedCounterArray(pdhCounter_, kPdhFmtDouble, &bufSize, &itemCount, items);
    if (status != 0 || itemCount == 0) {
        return out;
    }

    std::map<std::wstring, double> engineTotals;
    bool hasEncodeEngine = false;
    double encodeTotal = 0.0;

    for (DWORD i = 0; i < itemCount; ++i) {
        const PdhFmtCounterValueItemW &item = items[i];
        if (!item.szName || item.fmtValue.cStatus != 0) {
            continue;
        }
        const double val = item.fmtValue.doubleValue;
        if (val < 0.0 || !std::isfinite(val)) {
            continue;
        }

        const wchar_t *engPos = std::wcsstr(item.szName, L"engtype_");
        if (!engPos) {
            continue;
        }
        const std::wstring engName(engPos + 8);
        engineTotals[engName] += val;

        if (engName.rfind(L"VideoEncode", 0) == 0) {
            hasEncodeEngine = true;
            encodeTotal += val;
        }
    }

    if (engineTotals.empty()) {
        return out;
    }

    double maxEngine = 0.0;
    for (const auto &kv : engineTotals) {
        if (kv.second > maxEngine) {
            maxEngine = kv.second;
        }
    }

    out.available = true;
    out.gpuUtilPct = std::clamp<int>(static_cast<int>(std::lround(maxEngine)), 0, 100);
    if (hasEncodeEngine) {
        out.encUtilPct = std::clamp<int>(static_cast<int>(std::lround(encodeTotal)), 0, 100);
    }
    return out;
}

void GpuMonitor::shutdownWindowsPdh()
{
    if (pdh_ && pdhQuery_ && pdh_->closeQuery) {
        pdh_->closeQuery(pdhQuery_);
    }
    pdhQuery_ = nullptr;
    pdhCounter_ = nullptr;
    pdhPrimed_ = false;
    pdh_.reset();
    closeLibrary(pdhLib_);
}
#endif
