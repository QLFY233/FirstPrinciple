#pragma once

#include "hybrid_core/procedural_scene.hpp"
#include "hybrid_core/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

struct HybridRayCounts {
    uint32_t surfacePixels = 0;
    uint32_t dispatchedRays = 0;
    uint32_t occludedRays = 0;
    uint32_t litRays = 0;
};

struct AnalyticalDepthCheck {
    bool enabled = false;
    uint32_t sampleX = 0;
    uint32_t sampleY = 0;
    float expectedViewZ = 0.0f;
    float expectedDepthNdc = 0.0f;
    float actualDepthNdc = 0.0f;
    float absDepthError = 0.0f;
    uint32_t expectedMaterialId = 0;
    uint32_t actualMaterialId = 0;
    bool passed = false;
};

struct HybridRenderConfig {
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t frames = 5;
    int deviceIndex = -1;
    std::string scene = "room";
    std::string shaderDir;
    bool requireHybridCapabilities = true;
    HybridSceneParams params{};
};

struct HybridRenderResult {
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
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
    HybridSceneParams effectiveParams{};
    bool hasSelectedDevice = false;
    DeviceReport selectedDevice;

    std::string gbufferVertSha256;
    std::string gbufferFragSha256;
    std::string sunShadowCompSha256;

    std::vector<uint8_t> finalRgba8;
    std::vector<uint8_t> albedoRgba8;
    std::vector<uint8_t> normalPreviewRgba8;
    std::vector<uint8_t> sunVisibilityRgba8;
    std::vector<uint8_t> depthPreviewRgba8;
    std::vector<float> depthFloat32;
    std::vector<uint32_t> materialIds;

    ImageStats finalStats;
    ImageStats sunVisibilityStats;
    HybridRayCounts rayCounts;
    AnalyticalDepthCheck analyticalDepth;
    std::vector<GpuFrameTiming> timings;
};

// Executes M1b headless Vulkan Hybrid prototype:
// Shared geometry -> Raster G-buffer + BLAS/TLAS -> Hardware rayQueryEXT sun shadow -> layer readback.
HybridRenderResult renderHybridM1b(const HybridRenderConfig &config);

nlohmann::json toHybridRayCountsJson(const HybridRenderResult &result);
nlohmann::json toHybridTimingsJson(const HybridRenderResult &result);
nlohmann::json toHybridRunJson(const HybridRenderResult &result,
                               const std::string &finalPngSha256,
                               const std::string &sunVisPngSha256);

} // namespace hybrid_core
