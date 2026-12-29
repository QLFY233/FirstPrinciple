#pragma once

#include "hybrid_core/types.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

std::string formatVulkanVersion(uint32_t version);
std::string formatHexBytes(const uint8_t *data, size_t len);
std::string sha256Hex(const uint8_t *data, size_t size);

// Converts two Vulkan GPU timestamp ticks to milliseconds using the queue's valid bit width and timestampPeriod (ns/tick).
// Returns false if timestampPeriodNs <= 0 or timestampValidBits == 0.
bool ticksToMilliseconds(uint64_t startTicks,
                         uint64_t endTicks,
                         float timestampPeriodNs,
                         uint32_t timestampValidBits,
                         uint64_t &outDeltaTicks,
                         double &outDurationMs);

// Evaluates required and optional Hybrid capabilities for a single device snapshot.
void evaluateDeviceCapabilities(const DeviceCapabilityProbe &probe, DeviceReport &report);

// Finalizes a DoctorReport by selecting the requested (or best) hybrid-capable device without silent fallback.
void finalizeDoctorReport(DoctorReport &report, int requestedDeviceIndex = -1);

// Computes deterministic summary statistics and SHA-256 over tightly packed RGBA8 pixels.
ImageStats computeRgba8ImageStats(uint32_t width, uint32_t height, const uint8_t *rgba8);

nlohmann::json toJson(const DeviceReport &device);
nlohmann::json toJson(const DoctorReport &report);
nlohmann::json toGpuTimingsJson(const OffscreenRenderResult &result);
nlohmann::json toRunJson(const OffscreenRenderResult &result,
                         const std::string &colorPngPath,
                         const std::string &colorPngSha256,
                         const std::string &timingsJsonPath);

} // namespace hybrid_core
