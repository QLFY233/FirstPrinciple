#include "hybrid_core/metrics.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>

namespace hybrid_core {

namespace {

constexpr uint32_t kVkApi12 = (1u << 22) | (2u << 12);
constexpr uint32_t kVkApi13 = (1u << 22) | (3u << 12);
constexpr uint32_t kVkApi14 = (1u << 22) | (4u << 12);

inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

int deviceTypePriority(const std::string &deviceType) {
    if (deviceType == "DISCRETE_GPU") return 4;
    if (deviceType == "INTEGRATED_GPU") return 3;
    if (deviceType == "VIRTUAL_GPU") return 2;
    if (deviceType == "CPU") return 1;
    return 0;
}

double computePercentile(std::vector<double> values, double fraction) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double idx = fraction * static_cast<double>(values.size() - 1);
    const size_t lo = static_cast<size_t>(std::floor(idx));
    const size_t hi = static_cast<size_t>(std::ceil(idx));
    const double t = idx - static_cast<double>(lo);
    return values[lo] * (1.0 - t) + values[hi] * t;
}

} // namespace

std::string formatVulkanVersion(uint32_t version) {
    const uint32_t major = (version >> 22) & 0x7Fu;
    const uint32_t minor = (version >> 12) & 0x3FFu;
    const uint32_t patch = version & 0xFFFu;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%u.%u.%u", major, minor, patch);
    return std::string(buf);
}

std::string formatHexBytes(const uint8_t *data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out[i * 2] = kHex[(data[i] >> 4) & 0xFu];
        out[i * 2 + 1] = kHex[data[i] & 0xFu];
    }
    return out;
}

std::string sha256Hex(const uint8_t *data, size_t size) {
    static constexpr std::array<uint32_t, 64> kRoundConstants = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    std::array<uint32_t, 8> state = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    auto compressBlock = [&](const uint8_t block[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   (static_cast<uint32_t>(block[i * 4 + 3]));
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];

        for (int i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = h + s1 + ch + kRoundConstants[i] + w[i];
            const uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = s0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    };

    size_t offset = 0;
    while (size - offset >= 64) {
        compressBlock(data + offset);
        offset += 64;
    }

    uint8_t tail[128] = {};
    const size_t rem = size - offset;
    if (rem > 0 && data != nullptr) {
        std::memcpy(tail, data + offset, rem);
    }
    tail[rem] = 0x80u;

    const size_t totalPadBytes = (rem < 56) ? 64 : 128;
    const uint64_t bitLen = static_cast<uint64_t>(size) * 8ull;
    for (int i = 0; i < 8; ++i) {
        tail[totalPadBytes - 1 - i] = static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu);
    }

    compressBlock(tail);
    if (totalPadBytes == 128) {
        compressBlock(tail + 64);
    }

    uint8_t digest[32];
    for (int i = 0; i < 8; ++i) {
        digest[i * 4] = static_cast<uint8_t>((state[i] >> 24) & 0xFFu);
        digest[i * 4 + 1] = static_cast<uint8_t>((state[i] >> 16) & 0xFFu);
        digest[i * 4 + 2] = static_cast<uint8_t>((state[i] >> 8) & 0xFFu);
        digest[i * 4 + 3] = static_cast<uint8_t>(state[i] & 0xFFu);
    }
    return formatHexBytes(digest, sizeof(digest));
}

bool ticksToMilliseconds(uint64_t startTicks,
                         uint64_t endTicks,
                         float timestampPeriodNs,
                         uint32_t timestampValidBits,
                         uint64_t &outDeltaTicks,
                         double &outDurationMs) {
    outDeltaTicks = 0;
    outDurationMs = 0.0;
    if (!(timestampPeriodNs > 0.0f) || !std::isfinite(timestampPeriodNs) || timestampValidBits == 0) {
        return false;
    }

    const uint64_t mask = (timestampValidBits >= 64)
                              ? std::numeric_limits<uint64_t>::max()
                              : ((1ull << timestampValidBits) - 1ull);
    const uint64_t startMasked = startTicks & mask;
    const uint64_t endMasked = endTicks & mask;
    const uint64_t delta = (endMasked - startMasked) & mask;

    outDeltaTicks = delta;
    outDurationMs = (static_cast<double>(delta) * static_cast<double>(timestampPeriodNs)) * 1e-6;
    return std::isfinite(outDurationMs);
}

void evaluateDeviceCapabilities(const DeviceCapabilityProbe &probe, DeviceReport &report) {
    report.capabilities.clear();
    report.missingRequired.clear();
    report.selectedQueueFamilyIndex = -1;

    int bestQueueIdx = -1;
    uint32_t bestTimestampBits = 0;
    for (const auto &qf : probe.queueFamilies) {
        if (qf.graphics && qf.compute && qf.queueCount > 0) {
            if (bestQueueIdx < 0 || (bestTimestampBits == 0 && qf.timestampValidBits > 0)) {
                bestQueueIdx = static_cast<int>(qf.index);
                bestTimestampBits = qf.timestampValidBits;
            }
        }
    }
    report.selectedQueueFamilyIndex = bestQueueIdx;

    auto addCheck = [&](const char *name, bool required, bool supported, const std::string &detail) {
        report.capabilities.push_back(CapabilityCheck{name, required, supported, detail});
        if (required && !supported) {
            report.missingRequired.emplace_back(name);
        }
    };

    addCheck("vulkan_1_2", true, probe.apiVersion >= kVkApi12,
             "device API " + formatVulkanVersion(probe.apiVersion));
    addCheck("graphics_compute_queue", true, bestQueueIdx >= 0,
             bestQueueIdx >= 0 ? ("queue family " + std::to_string(bestQueueIdx)) : "no combined graphics+compute queue");
    addCheck("gpu_timestamps", true,
             bestQueueIdx >= 0 && bestTimestampBits > 0 && probe.timestampPeriodNs > 0.0f,
             "timestampValidBits=" + std::to_string(bestTimestampBits) +
                 ", timestampPeriodNs=" + std::to_string(probe.timestampPeriodNs));
    addCheck("buffer_device_address", true, probe.hasBufferDeviceAddress,
             probe.hasBufferDeviceAddress ? "VkPhysicalDeviceVulkan12Features.bufferDeviceAddress=true"
                                          : "missing bufferDeviceAddress");
    addCheck("timeline_semaphore", true, probe.hasTimelineSemaphore,
             probe.hasTimelineSemaphore ? "VkPhysicalDeviceVulkan12Features.timelineSemaphore=true"
                                        : "missing timelineSemaphore");
    addCheck("deferred_host_operations", true, probe.hasDeferredHostOperationsExt,
             probe.hasDeferredHostOperationsExt ? "VK_KHR_deferred_host_operations" : "extension missing");
    addCheck("acceleration_structure", true,
             probe.hasAccelerationStructureExt && probe.hasAccelerationStructureFeature,
             (probe.hasAccelerationStructureExt && probe.hasAccelerationStructureFeature)
                 ? "VK_KHR_acceleration_structure feature=true"
                 : "extension or feature missing");
    addCheck("ray_query", true, probe.hasRayQueryExt && probe.hasRayQueryFeature,
             (probe.hasRayQueryExt && probe.hasRayQueryFeature)
                 ? "VK_KHR_ray_query feature=true"
                 : "extension or feature missing");

    // Informative / M2+ capabilities.
    addCheck("vulkan_1_3", false, probe.apiVersion >= kVkApi13,
             "device API " + formatVulkanVersion(probe.apiVersion));
    addCheck("vulkan_1_4", false, probe.apiVersion >= kVkApi14,
             "device API " + formatVulkanVersion(probe.apiVersion));
    addCheck("dynamic_rendering", false, probe.hasDynamicRendering,
             probe.hasDynamicRendering ? "supported" : "not reported");
    addCheck("synchronization2", false, probe.hasSynchronization2,
             probe.hasSynchronization2 ? "supported" : "not reported");
    addCheck("scalar_block_layout", false, probe.hasScalarBlockLayout,
             probe.hasScalarBlockLayout ? "supported" : "not reported");
    addCheck("descriptor_indexing", false, probe.hasDescriptorIndexing,
             probe.hasDescriptorIndexing ? "supported" : "not reported");
    addCheck("memory_budget", false, probe.hasMemoryBudgetExt,
             probe.hasMemoryBudgetExt ? "VK_EXT_memory_budget" : "extension unavailable");

    report.hybridCapable = report.missingRequired.empty();
}

void finalizeDoctorReport(DoctorReport &report, int requestedDeviceIndex) {
    report.selectedDeviceIndex = -1;

    if (!report.loaderAvailable) {
        report.status = "BLOCKED";
        report.exitCode = ExitCode::BlockedCapability;
        if (report.blockedReason.empty()) {
            report.blockedReason = "Vulkan loader (vulkan-1.dll / libvulkan) is unavailable on this machine.";
        }
        return;
    }

    if (report.devices.empty()) {
        report.status = "BLOCKED";
        report.exitCode = ExitCode::BlockedCapability;
        report.blockedReason = "No Vulkan physical devices were enumerated.";
        return;
    }

    if (requestedDeviceIndex >= 0) {
        if (static_cast<size_t>(requestedDeviceIndex) >= report.devices.size()) {
            report.status = "BLOCKED";
            report.exitCode = ExitCode::InvalidArgsOrScene;
            report.blockedReason = "Requested --device index " + std::to_string(requestedDeviceIndex) +
                                   " is out of range (found " + std::to_string(report.devices.size()) + " devices).";
            return;
        }
        const auto &dev = report.devices[static_cast<size_t>(requestedDeviceIndex)];
        if (!dev.hybridCapable) {
            report.status = "BLOCKED";
            report.exitCode = ExitCode::BlockedCapability;
            std::ostringstream oss;
            oss << "Requested device [" << requestedDeviceIndex << "] '" << dev.deviceName
                << "' lacks required Hybrid Vulkan capabilities: ";
            for (size_t i = 0; i < dev.missingRequired.size(); ++i) {
                if (i > 0) oss << ", ";
                oss << dev.missingRequired[i];
            }
            report.blockedReason = oss.str();
            return;
        }
        report.selectedDeviceIndex = requestedDeviceIndex;
        report.status = "OK";
        report.exitCode = ExitCode::Ok;
        report.blockedReason.clear();
        return;
    }

    int bestIdx = -1;
    int bestPrio = -1;
    uint64_t bestVram = 0;
    for (size_t i = 0; i < report.devices.size(); ++i) {
        const auto &dev = report.devices[i];
        if (!dev.hybridCapable) continue;
        const int prio = deviceTypePriority(dev.deviceType);
        if (bestIdx < 0 || prio > bestPrio || (prio == bestPrio && dev.totalDeviceLocalBytes > bestVram)) {
            bestIdx = static_cast<int>(i);
            bestPrio = prio;
            bestVram = dev.totalDeviceLocalBytes;
        }
    }

    if (bestIdx < 0) {
        report.status = "BLOCKED";
        report.exitCode = ExitCode::BlockedCapability;
        std::ostringstream oss;
        oss << "No enumerated Vulkan device satisfies all required Hybrid capabilities (found "
            << report.devices.size() << " device(s); device 0 missing: ";
        const auto &firstMissing = report.devices[0].missingRequired;
        for (size_t i = 0; i < firstMissing.size(); ++i) {
            if (i > 0) oss << ", ";
            oss << firstMissing[i];
        }
        oss << ").";
        report.blockedReason = oss.str();
        return;
    }

    report.selectedDeviceIndex = bestIdx;
    report.status = "OK";
    report.exitCode = ExitCode::Ok;
    report.blockedReason.clear();
}

ImageStats computeRgba8ImageStats(uint32_t width, uint32_t height, const uint8_t *rgba8) {
    ImageStats stats{};
    stats.width = width;
    stats.height = height;
    stats.totalPixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (stats.totalPixels == 0 || rgba8 == nullptr) {
        stats.rgbaSha256 = sha256Hex(nullptr, 0);
        return stats;
    }

    stats.minRgb = {255, 255, 255};
    stats.maxRgb = {0, 0, 0};
    double sum[3] = {0.0, 0.0, 0.0};

    for (uint64_t i = 0; i < stats.totalPixels; ++i) {
        const uint8_t r = rgba8[i * 4 + 0];
        const uint8_t g = rgba8[i * 4 + 1];
        const uint8_t b = rgba8[i * 4 + 2];
        if (r != 0 || g != 0 || b != 0) {
            ++stats.nonZeroPixels;
        }
        stats.minRgb[0] = std::min(stats.minRgb[0], r);
        stats.minRgb[1] = std::min(stats.minRgb[1], g);
        stats.minRgb[2] = std::min(stats.minRgb[2], b);
        stats.maxRgb[0] = std::max(stats.maxRgb[0], r);
        stats.maxRgb[1] = std::max(stats.maxRgb[1], g);
        stats.maxRgb[2] = std::max(stats.maxRgb[2], b);
        sum[0] += static_cast<double>(r);
        sum[1] += static_cast<double>(g);
        sum[2] += static_cast<double>(b);
    }

    for (int c = 0; c < 3; ++c) {
        stats.meanRgb[c] = sum[c] / static_cast<double>(stats.totalPixels);
    }

    const uint64_t cx = width / 2;
    const uint64_t cy = height / 2;
    const uint64_t centerOffset = (cy * width + cx) * 4;
    stats.centerPixelRgba8 = {
        rgba8[centerOffset + 0],
        rgba8[centerOffset + 1],
        rgba8[centerOffset + 2],
        rgba8[centerOffset + 3],
    };

    stats.rgbaSha256 = sha256Hex(rgba8, static_cast<size_t>(stats.totalPixels * 4));
    return stats;
}

nlohmann::json toJson(const DeviceReport &device) {
    nlohmann::json qfs = nlohmann::json::array();
    for (const auto &qf : device.queueFamilies) {
        qfs.push_back({
            {"index", qf.index},
            {"queueCount", qf.queueCount},
            {"timestampValidBits", qf.timestampValidBits},
            {"graphics", qf.graphics},
            {"compute", qf.compute},
            {"transfer", qf.transfer},
        });
    }

    nlohmann::json heaps = nlohmann::json::array();
    for (const auto &heap : device.memoryHeaps) {
        heaps.push_back({
            {"index", heap.index},
            {"sizeBytes", heap.sizeBytes},
            {"deviceLocal", heap.deviceLocal},
            {"budgetValid", heap.budgetValid},
            {"budgetBytes", heap.budgetBytes},
            {"usageBytes", heap.usageBytes},
        });
    }

    nlohmann::json caps = nlohmann::json::array();
    for (const auto &cap : device.capabilities) {
        caps.push_back({
            {"name", cap.name},
            {"required", cap.required},
            {"supported", cap.supported},
            {"detail", cap.detail},
        });
    }

    return {
        {"index", device.index},
        {"deviceName", device.deviceName},
        {"deviceType", device.deviceType},
        {"vendorId", device.vendorId},
        {"deviceId", device.deviceId},
        {"apiVersionRaw", device.apiVersionRaw},
        {"apiVersion", device.apiVersion},
        {"driverVersionRaw", device.driverVersionRaw},
        {"driverName", device.driverName},
        {"driverInfo", device.driverInfo},
        {"deviceUuid", device.deviceUuid},
        {"luidValid", device.luidValid},
        {"deviceLuid", device.deviceLuid},
        {"timestampPeriodNs", device.timestampPeriodNs},
        {"timestampComputeAndGraphics", device.timestampComputeAndGraphics},
        {"memoryBudgetExtensionSupported", device.memoryBudgetExtensionSupported},
        {"totalDeviceLocalBytes", device.totalDeviceLocalBytes},
        {"totalDeviceLocalBudgetBytes", device.totalDeviceLocalBudgetBytes},
        {"totalDeviceLocalUsageBytes", device.totalDeviceLocalUsageBytes},
        {"selectedQueueFamilyIndex", device.selectedQueueFamilyIndex},
        {"hybridCapable", device.hybridCapable},
        {"missingRequired", device.missingRequired},
        {"queueFamilies", qfs},
        {"memoryHeaps", heaps},
        {"capabilities", caps},
    };
}

nlohmann::json toJson(const DoctorReport &report) {
    nlohmann::json devices = nlohmann::json::array();
    for (const auto &dev : report.devices) {
        devices.push_back(toJson(dev));
    }

    return {
        {"schema", report.schema},
        {"status", report.status},
        {"exitCode", static_cast<int>(report.exitCode)},
        {"blockedReason", report.blockedReason},
        {"loaderAvailable", report.loaderAvailable},
        {"instanceApiVersion", report.instanceApiVersion},
        {"selectedDeviceIndex", report.selectedDeviceIndex},
        {"deviceCount", report.devices.size()},
        {"devices", devices},
    };
}

nlohmann::json toGpuTimingsJson(const OffscreenRenderResult &result) {
    nlohmann::json framesJson = nlohmann::json::array();
    std::vector<double> gpuTotals;
    std::vector<double> cpuTotals;

    for (const auto &ft : result.timings) {
        nlohmann::json passesJson = nlohmann::json::array();
        for (const auto &p : ft.passes) {
            passesJson.push_back({
                {"name", p.name},
                {"startTicks", p.startTicks},
                {"endTicks", p.endTicks},
                {"deltaTicks", p.deltaTicks},
                {"durationMs", p.durationMs},
            });
        }
        framesJson.push_back({
            {"frameIndex", ft.frameIndex},
            {"timestampPeriodNs", ft.timestampPeriodNs},
            {"timestampValidBits", ft.timestampValidBits},
            {"cpuRecordSubmitWaitMs", ft.cpuRecordSubmitWaitMs},
            {"totalGpuMs", ft.totalGpuMs},
            {"passes", passesJson},
        });
        gpuTotals.push_back(ft.totalGpuMs);
        cpuTotals.push_back(ft.cpuRecordSubmitWaitMs);
    }

    auto summarize = [](const std::vector<double> &vals) -> nlohmann::json {
        if (vals.empty()) {
            return {{"count", 0}, {"minMs", 0.0}, {"p50Ms", 0.0}, {"p95Ms", 0.0}, {"maxMs", 0.0}, {"meanMs", 0.0}};
        }
        double minV = vals[0], maxV = vals[0], sum = 0.0;
        for (double v : vals) {
            minV = std::min(minV, v);
            maxV = std::max(maxV, v);
            sum += v;
        }
        return {
            {"count", vals.size()},
            {"minMs", minV},
            {"p50Ms", computePercentile(vals, 0.50)},
            {"p95Ms", computePercentile(vals, 0.95)},
            {"maxMs", maxV},
            {"meanMs", sum / static_cast<double>(vals.size())},
        };
    };

    return {
        {"schema", "renderlab.gpu-timings/1"},
        {"scene", result.scene},
        {"width", result.width},
        {"height", result.height},
        {"deviceName", result.hasSelectedDevice ? result.selectedDevice.deviceName : ""},
        {"driverInfo", result.hasSelectedDevice ? result.selectedDevice.driverInfo : ""},
        {"timestampPeriodNs", result.hasSelectedDevice ? result.selectedDevice.timestampPeriodNs : 0.0f},
        {"summary", {
            {"gpuTotalMs", summarize(gpuTotals)},
            {"cpuRecordSubmitWaitMs", summarize(cpuTotals)},
        }},
        {"frames", framesJson},
    };
}

nlohmann::json toRunJson(const OffscreenRenderResult &result,
                         const std::string &colorPngPath,
                         const std::string &colorPngSha256,
                         const std::string &timingsJsonPath) {
    nlohmann::json j = {
        {"schema", "renderlab.run/1"},
        {"status", result.status},
        {"exitCode", static_cast<int>(result.exitCode)},
        {"errorMessage", result.errorMessage},
        {"requestedRenderer", result.requestedRenderer},
        {"activeRenderer", result.activeRenderer},
        {"fallbackReason", result.fallbackReason},
        {"scene", result.scene},
        {"width", result.width},
        {"height", result.height},
        {"frames", result.frames},
        {"shaders", {
            {"vertexPath", result.vertShaderPath},
            {"vertexSha256", result.vertShaderSha256},
            {"fragmentPath", result.fragShaderPath},
            {"fragmentSha256", result.fragShaderSha256},
        }},
        {"imageStats", {
            {"width", result.imageStats.width},
            {"height", result.imageStats.height},
            {"totalPixels", result.imageStats.totalPixels},
            {"nonZeroPixels", result.imageStats.nonZeroPixels},
            {"nanOrInfCount", result.imageStats.nanOrInfCount},
            {"minRgb", result.imageStats.minRgb},
            {"maxRgb", result.imageStats.maxRgb},
            {"meanRgb", result.imageStats.meanRgb},
            {"centerPixelRgba8", result.imageStats.centerPixelRgba8},
            {"rgbaSha256", result.imageStats.rgbaSha256},
        }},
        {"outputs", {
            {"colorPng", colorPngPath},
            {"colorPngSha256", colorPngSha256},
            {"gpuTimingsJson", timingsJsonPath},
        }},
    };
    if (result.hasSelectedDevice) {
        j["device"] = toJson(result.selectedDevice);
    } else {
        j["device"] = nullptr;
    }
    return j;
}

} // namespace hybrid_core
