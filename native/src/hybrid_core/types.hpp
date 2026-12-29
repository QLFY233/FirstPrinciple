#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

// Process exit codes shared across RenderLab CLI subcommands (see docs/hybrid/guides/renderlab-and-testing.md).
enum class ExitCode : int {
    Ok = 0,
    InvalidArgsOrScene = 2,
    BlockedCapability = 3,
    ShaderOrInterfaceMismatch = 4,
    VisualRegression = 5,
    PerfRegression = 6,
    DeviceOrInternalError = 7,
};

struct CapabilityCheck {
    std::string name;
    bool required = true;
    bool supported = false;
    std::string detail;
};

struct QueueFamilyReport {
    uint32_t index = 0;
    uint32_t queueCount = 0;
    uint32_t timestampValidBits = 0;
    bool graphics = false;
    bool compute = false;
    bool transfer = false;
};

struct MemoryHeapReport {
    uint32_t index = 0;
    uint64_t sizeBytes = 0;
    bool deviceLocal = false;
    bool budgetValid = false;
    uint64_t budgetBytes = 0;
    uint64_t usageBytes = 0;
};

// Raw feature/extension snapshot populated from Vulkan (or synthetic test inputs in L0 CPU tests).
struct DeviceCapabilityProbe {
    uint32_t apiVersion = 0;
    bool hasBufferDeviceAddress = false;
    bool hasTimelineSemaphore = false;
    bool hasScalarBlockLayout = false;
    bool hasDescriptorIndexing = false;
    bool hasDynamicRendering = false;
    bool hasSynchronization2 = false;
    bool hasAccelerationStructureExt = false;
    bool hasAccelerationStructureFeature = false;
    bool hasRayQueryExt = false;
    bool hasRayQueryFeature = false;
    bool hasDeferredHostOperationsExt = false;
    bool hasMemoryBudgetExt = false;
    float timestampPeriodNs = 0.0f;
    bool timestampComputeAndGraphics = false;
    std::vector<QueueFamilyReport> queueFamilies;
};

struct DeviceReport {
    uint32_t index = 0;
    std::string deviceName;
    std::string deviceType;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t apiVersionRaw = 0;
    std::string apiVersion;
    uint32_t driverVersionRaw = 0;
    std::string driverName;
    std::string driverInfo;
    std::string deviceUuid;
    bool luidValid = false;
    std::string deviceLuid;
    float timestampPeriodNs = 0.0f;
    bool timestampComputeAndGraphics = false;
    bool memoryBudgetExtensionSupported = false;
    uint64_t totalDeviceLocalBytes = 0;
    uint64_t totalDeviceLocalBudgetBytes = 0;
    uint64_t totalDeviceLocalUsageBytes = 0;
    std::vector<QueueFamilyReport> queueFamilies;
    std::vector<MemoryHeapReport> memoryHeaps;
    std::vector<CapabilityCheck> capabilities;
    bool hybridCapable = false;
    int selectedQueueFamilyIndex = -1;
    std::vector<std::string> missingRequired;
};

struct DoctorReport {
    std::string schema = "renderlab.doctor/1";
    std::string status = "BLOCKED";
    ExitCode exitCode = ExitCode::BlockedCapability;
    std::string blockedReason;
    bool loaderAvailable = false;
    std::string instanceApiVersion;
    int selectedDeviceIndex = -1;
    std::vector<DeviceReport> devices;
};

struct GpuTimingPass {
    std::string name;
    uint64_t startTicks = 0;
    uint64_t endTicks = 0;
    uint64_t deltaTicks = 0;
    double durationMs = 0.0;
};

struct GpuFrameTiming {
    uint32_t frameIndex = 0;
    float timestampPeriodNs = 0.0f;
    uint32_t timestampValidBits = 0;
    double cpuRecordSubmitWaitMs = 0.0;
    double totalGpuMs = 0.0;
    std::vector<GpuTimingPass> passes;
};

struct ImageStats {
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t totalPixels = 0;
    uint64_t nonZeroPixels = 0;
    uint64_t nanOrInfCount = 0;
    std::array<uint8_t, 3> minRgb = {0, 0, 0};
    std::array<uint8_t, 3> maxRgb = {0, 0, 0};
    std::array<double, 3> meanRgb = {0.0, 0.0, 0.0};
    std::array<uint8_t, 4> centerPixelRgba8 = {0, 0, 0, 0};
    std::string rgbaSha256;
};

struct OffscreenRenderConfig {
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t frames = 5;
    int deviceIndex = -1; // -1 = auto-select best hybrid-capable GPU
    std::string scene = "triangle";
    std::string shaderDir;
    bool requireHybridCapabilities = true;
};

struct OffscreenRenderResult {
    std::string status = "BLOCKED";
    ExitCode exitCode = ExitCode::BlockedCapability;
    std::string errorMessage;
    std::string requestedRenderer = "hybrid";
    std::string activeRenderer = "none";
    std::string fallbackReason;
    std::string scene;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frames = 0;
    bool hasSelectedDevice = false;
    DeviceReport selectedDevice;
    std::string vertShaderPath;
    std::string fragShaderPath;
    std::string vertShaderSha256;
    std::string fragShaderSha256;
    std::vector<uint8_t> rgba8Pixels;
    ImageStats imageStats;
    std::vector<GpuFrameTiming> timings;
};

} // namespace hybrid_core
