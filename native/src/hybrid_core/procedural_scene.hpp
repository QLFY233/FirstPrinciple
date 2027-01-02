#pragma once

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

// Tightly packed shared vertex layout consumed by BOTH Raster G-buffer vertex input
// and VK_KHR_acceleration_structure triangle BLAS build (position at offset 0, stride 48).
struct HybridVertex {
    float position[3];
    float normal[3];
    float baseColor[3];
    float roughness;
    uint32_t materialId;
    uint32_t flags;
};

static_assert(sizeof(HybridVertex) == 48, "HybridVertex must remain 48 bytes tightly packed");

struct HybridCamera {
    glm::vec3 eye{0.0f, 0.0f, 3.0f};
    glm::vec3 target{0.0f, 0.0f, 0.0f};
    glm::vec3 up{0.0f, 1.0f, 0.0f};
    float fovYDeg = 50.0f;
    float nearPlane = 0.1f;
    float farPlane = 100.0f;
};

struct HybridCameraMatrices {
    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    glm::mat4 viewProj{1.0f};
    glm::mat4 invViewProj{1.0f};
};

// Runtime-overridable parameters for M1b/M1c/M4a (--config <json> and --set key=value).
struct HybridSceneParams {
    std::string sunMode = "ray_query"; // "ray_query" | "off"
    float sunAzimuthDeg = 38.0f;
    float sunElevationDeg = 34.0f;
    float sunIrradiance = 3.2f;
    float sunBias = 0.005f;
    float ambientScale = 0.12f;
    float exposure = 1.0f;
    bool wallPresent = true;
    bool pillarPresent = true;
    std::string debugView = "off"; // matches HybridDebugView names
    std::string localLightMode = "legacy"; // "legacy" | "game" | "reference" | "game-sample3plus1"
    uint32_t maxLocalRaysPerPx = 2u;
    bool maxLocalRaysExplicit = false;
    bool softShadows = false;
    bool activeClusterMask = true;
    bool visCacheEnabled = true;
    uint32_t refSpp = 16u;
    uint32_t refSeed = 0u;
    bool gameQuadRot = false;
    float sampleUniformAlpha = 0.25f; // [0, 1] defensive uniform mixture floor for game-sample3plus1
};

struct ProceduralSceneData {
    std::string name;
    HybridCamera camera;
    std::vector<HybridVertex> vertices;
    std::vector<uint32_t> indices;
    bool hasAnalyticalCenterRef = false;
    float analyticalCenterViewZ = 0.0f;
    float analyticalCenterDepthNdc = 0.0f;
    uint32_t analyticalCenterMaterialId = 0;
};

// Builds Vulkan right-handed reverse-Z [1, 0] camera matrices (near -> 1, far -> 0) with top-left
// framebuffer origin (proj[1][1] flipped).
HybridCameraMatrices buildCameraMatrices(const HybridCamera &cam, uint32_t width, uint32_t height);

// Computes analytical Vulkan reverse-Z NDC depth [1, 0] for a positive view-space distance zView.
float analyticalDepthNdc(float zView, float nearPlane, float farPlane);

// Computes unit sun direction vector (pointing from surface toward sun) from azimuth and elevation degrees.
glm::vec3 sunDirectionFromAngles(float azimuthDeg, float elevationDeg);

// Builds shared procedural geometry for supported M1b scenes ("single-block" or "room").
bool buildProceduralScene(const std::string &sceneName,
                          const HybridSceneParams &params,
                          ProceduralSceneData &outScene,
                          std::string &errorOut);

// Applies a single typed "key=value" override to HybridSceneParams. Rejects unknown keys or invalid values.
bool applySceneParamOverride(HybridSceneParams &params,
                             const std::string &keyValue,
                             std::string &errorOut);

// Loads HybridSceneParams overrides from a JSON object file.
bool loadSceneParamsJsonFile(const std::string &jsonPath,
                             HybridSceneParams &params,
                             std::string &errorOut,
                             bool *replayDdgi = nullptr,
                             bool *replayDdgiFeedback = nullptr);

nlohmann::json toJson(const HybridSceneParams &params);

// Generates a label-free, pure-numeric M4b `.rlscene` v1 acceptance fixture (default 60 frames,
// 1280x720) covering:
//   Phase 0 (frames 0..14): 4 static local lights (> maxLocalRays=2) + sealed 1-block dark compartment
//   Phase 1 (frames 15..24): Light #3 moves continuously per frame via light.upsert (epoch invalidation)
//   Phase 2 (frames 25..34): Dividing wall opens (section.remove) -> sceneVersion bump, first-frame lit
//   Phase 3 (frames 35..44): Dividing wall closes (section.patch) -> sceneVersion bump, first-frame 0.0000
//   Phase 4 (frames 45..59): Sun angle sweeps over a floating pillar casting penumbra (soft vs hard ref)
bool generateM4bSoftShadowCacheFixture(const std::string &outDir,
                                       uint32_t numFrames,
                                       std::string &errorOut);

// Generates label-free P0-1 local-light diagnostic & pre-truncation reference `.rlscene` v1 fixtures:
//   - "equal": N equal-contribution unoccluded lights on a symmetric ring facing a flat wall (analytical cross-check + 1/4/5/6/7/8/9 breakpoints)
//   - "front6-occluded": 6 bright occluded lights behind a solid divider wall + 1 weaker unobstructed 7th light (Counterexample A)
//   - "global-cap": (N-1) near-camera high-rank decoy lights (out of back-wall range) + 1 visible back-wall light (1024/1025 Counterexample B)
//   - "soft-penumbra": off-axis area light + floating occluder casting a centered penumbra for SPP doubling convergence
//   - "all-occluded": 8 bright lights strictly behind a 1-block solid opaque wall (verifies candCount=8 > 4 with 0 light leak)
bool generateLocalLightDiagFixture(const std::string &outDir,
                                   const std::string &scenario,
                                   uint32_t lightCount,
                                   uint32_t numFrames,
                                   std::string &errorOut);

} // namespace hybrid_core
