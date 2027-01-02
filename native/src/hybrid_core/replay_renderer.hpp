#pragma once

#include "hybrid_core/local_light_contract.hpp"
#include "hybrid_core/m1b_renderer.hpp"
#include "hybrid_core/procedural_scene.hpp"
#include "hybrid_core/rlscene.hpp"
#include "hybrid_core/types.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

struct ReplayProbeStats {
    uint32_t traced = 0;
    uint32_t relocated = 0;
    uint32_t disabled = 0;
    uint32_t reused = 0;
    uint32_t environmentReused = 0;
};

struct ReplayFrameSummary {
    uint32_t frameIndex = 0;
    uint32_t activeSections = 0;
    uint64_t triangleCount = 0;
    HybridRayCounts rayCounts{};
    HybridLocalLightStats localLightStats{};
    double asBuildMs = 0.0;
    double gbufferMs = 0.0;
    double clusterMarkMs = 0.0;
    double lightClusterMs = 0.0;
    double ddgiUpdateMs = 0.0;
    double ddgiResolveMs = 0.0;
    bool ddgiReset = false;
    bool ddgiEnvironmentReset = false;
    ReplayProbeStats probeStats{};
    double sunRayQueryMs = 0.0;
    double readbackMs = 0.0;
    double totalGpuMs = 0.0;
    double cpuRecordSubmitWaitMs = 0.0;
    bool dumped = false;
};

struct ReplayConfig {
    std::string sceneDir;
    std::string outDir;
    std::string shaderDir;
    int deviceIndex = -1;
    bool hasFrameRange = false;
    uint32_t frameStart = 0;
    uint32_t frameEnd = 0;
    std::vector<uint32_t> dumpFrames; // empty -> defaults to last rendered frame
    uint32_t widthOverride = 0;       // 0 -> use scene frame width
    uint32_t heightOverride = 0;      // 0 -> use scene frame height
    bool requireHybridCapabilities = true;
    bool ddgi = false;
    bool ddgiFeedback = false;
    bool hasProbePixel = false;
    uint32_t probeX = 0;
    uint32_t probeY = 0;
    bool dumpLinearLocal = false;
    HybridSceneParams params{};
};

struct ReplayResult {
    std::string status = "BLOCKED";
    ExitCode exitCode = ExitCode::BlockedCapability;
    std::string errorMessage;
    std::string requestedRenderer = "hybrid";
    std::string activeRenderer = "none";
    std::string fallbackReason;
    std::string sceneId;
    std::string sceneDir;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameStart = 0;
    uint32_t frameEnd = 0;
    uint32_t framesRendered = 0;
    uint32_t eventsApplied = 0;
    uint32_t blasBuildsTotal = 0;
    uint32_t lastDumpedFrame = 0;
    bool hasLastDumpedFrame = false;
    std::string lastFinalPngSha256;
    std::string lastSunVisPngSha256;

    HybridSceneParams effectiveParams{};
    bool hasSelectedDevice = false;
    DeviceReport selectedDevice;

    std::string gbufferVertSha256;
    std::string gbufferFragSha256;
    std::string sunShadowCompSha256;
    std::string localGameCompSha256;
    std::string localRefCompSha256;
    std::string visCacheCommitSha256;
    std::string clusterMarkCompSha256;
    std::string lightClusterCompSha256;
    bool ddgi = false;
    bool ddgiFeedback = false;
    bool dumpLinearLocal = false;
    bool probeEnabled = false;
    uint32_t probeX = 0;
    uint32_t probeY = 0;
    std::string ddgiUpdateSha256;
    std::string ddgiResolveSha256;

    std::vector<uint32_t> dumpedFrames;
    std::vector<ReplayFrameSummary> frameSummaries;
    std::vector<GpuFrameTiming> timings;
};

// Executes M1c headless Vulkan replay of a `.rlscene` v1 directory:
// Loads & validates scene -> uploads textures -> builds per-section BLAS -> applies per-frame
// events.jsonl patches -> builds camera-relative TLAS -> rasterizes G-buffer -> traces Ray Query
// sun shadows -> dumps requested frames & writes frames.csv / gpu-timings.json / ray-counts.json / run.json.
ReplayResult replayRlScene(const ReplayConfig &config);

nlohmann::json toReplayTimingsJson(const ReplayResult &result);
nlohmann::json toReplayRayCountsJson(const ReplayResult &result);
nlohmann::json toReplayRunJson(const ReplayResult &result);

} // namespace hybrid_core
