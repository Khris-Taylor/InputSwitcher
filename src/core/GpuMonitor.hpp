#pragma once

#include <QString>
#include <cstdint>
#include <memory>

struct GpuTelemetrySample {
    bool available = false;
    int gpuUtilPct = -1;       // 0..100, or -1 if unavailable
    int encUtilPct = -1;       // 0..100 (NVENC / Windows VideoEncode), or -1 if unavailable
    uint64_t vramUsedMb = 0;   // MB used (0 if unavailable)
    uint64_t vramTotalMb = 0;  // MB total (0 if unavailable)
    QString gpuName;           // Optional model name (e.g. "NVIDIA GeForce RTX 3060")
};

class GpuMonitor {
public:
    GpuMonitor();
    ~GpuMonitor();

    GpuMonitor(const GpuMonitor &) = delete;
    GpuMonitor &operator=(const GpuMonitor &) = delete;

    void initialize();
    void shutdown();
    GpuTelemetrySample sample();

private:
    enum class Backend {
        None,
        Nvml,
        LinuxSysfs,
        WindowsPdh,
    };

    struct NvmlApi;

    bool initNvml();
    GpuTelemetrySample sampleNvml();
    void shutdownNvml();

#if defined(__linux__)
    bool initLinuxSysfs();
    GpuTelemetrySample sampleLinuxSysfs();
#elif defined(_WIN32)
    struct PdhApi;
    bool initWindowsPdh();
    GpuTelemetrySample sampleWindowsPdh();
    void shutdownWindowsPdh();
#endif

    Backend backend_ = Backend::None;
    bool initialized_ = false;
    QString gpuName_;

    void *nvmlLib_ = nullptr;
    void *nvmlDevice_ = nullptr;
    bool nvmlInited_ = false;
    std::unique_ptr<NvmlApi> nvml_;

#if defined(__linux__)
    QString sysfsBusyPath_;
    QString sysfsVramUsedPath_;
    QString sysfsVramTotalPath_;
#elif defined(_WIN32)
    void *pdhLib_ = nullptr;
    void *pdhQuery_ = nullptr;
    void *pdhCounter_ = nullptr;
    bool pdhPrimed_ = false;
    std::unique_ptr<PdhApi> pdh_;
#endif
};
