#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace hybrid_core {

// Clustered local-lighting grid constants shared between HybridModule, RenderLab, and GLSL shaders.
inline constexpr uint32_t kHybridClusterTileSize = 16u;
inline constexpr uint32_t kHybridClusterGridZ = 24u;
inline constexpr uint32_t kHybridClusterMaxLights = 8u;
inline constexpr uint32_t kHybridMaxActiveLights = 1024u;
inline constexpr uint32_t kHybridDefaultMaxLocalRaysPerPx = 2u;
inline constexpr float kHybridClusterZNear = 0.05f;
inline constexpr float kHybridClusterZFar = 96.0f;

// Fixed 64-bit stable IDs for first-person dual-hand held lights.
inline constexpr uint64_t kHybridStableIdHeldMain = 0x48454C4400000001ull;
inline constexpr uint64_t kHybridStableIdHeldOff = 0x48454C4400000002ull;

// Source classification stored in HybridLocalLight::flagsAndKind bits 0..3.
enum class HybridLocalLightKind : uint32_t {
    BlockFaceProxy = 0u,
    BlockPointLight = 1u,
    HeldMain = 2u,
    HeldOff = 3u,
    MovingEntityLight = 4u,
    DroppedItemProxy = 5u,
    LavaMergedProxy = 6u,
};

// Distance / directional attenuation model stored in HybridLocalLight::flagsAndKind bits 8..11.
enum class HybridLocalLightFalloff : uint32_t {
    Flame = 0u,    // 1.024 / (2.0 + d^1.8)
    InvSq = 1u,    // 1.0 / max(d^2, r_emit^2 + 0.25)
    AreaFace = 2u, // InvSq * max(dot(dir, -L), 0)
    Beam = 3u,     // Flame * directional spotlight gain
};

// Bit flags packed in HybridLocalLight::flagsAndKind.
inline constexpr uint32_t kHybridLightKindMask = 0x0Fu;
inline constexpr uint32_t kHybridLightFlagHeldPriority = 1u << 4u;
inline constexpr uint32_t kHybridLightFlagPrevSelected = 1u << 5u;
inline constexpr uint32_t kHybridLightFlagOneSidedFace = 1u << 6u;
inline constexpr uint32_t kHybridLightFlagSkipPlayerShadow = 1u << 7u;
inline constexpr uint32_t kHybridLightFalloffShift = 8u;
inline constexpr uint32_t kHybridLightFalloffMask = 0x0Fu;
inline constexpr uint32_t kHybridLightEpochShift = 16u;

// Tag passed from Java PBRVertexWriter.pointLight() via unused v0.norm.y into LightInfo::hybridSourceTag.
// Zero impact on PT/Flux because LightInfo::normal.y remains 0.0f.
enum class HybridLightSourceTag : uint8_t {
    Generic = 0u,
    BurningEntity = 1u,
    DroppedItemProxy = 2u,
    ArmedEntityHeld = 3u,
    SelfLitEntity = 4u,
};

inline uint32_t packHybridLightFlags(HybridLocalLightKind kind,
                                     HybridLocalLightFalloff falloff,
                                     uint32_t flags,
                                     uint16_t sourceEpochLo = 0u) noexcept {
    return (static_cast<uint32_t>(kind) & kHybridLightKindMask) |
           (flags & 0xF0u) |
           ((static_cast<uint32_t>(falloff) & kHybridLightFalloffMask) << kHybridLightFalloffShift) |
           (static_cast<uint32_t>(sourceEpochLo) << kHybridLightEpochShift);
}

// 64-byte std430 local light record shared by HybridModule, RenderLab, and GLSL shaders.
struct alignas(16) HybridLocalLight {
    glm::vec4 posRange{0.0f};    // xyz = camera-relative world pos (blocks), w = maxRange (blocks)
    glm::vec4 colorRadius{0.0f}; // rgb = linear luminous intensity, w = emitterRadius (blocks, >= 0.03)
    glm::vec4 dirShape{0.0f};    // xyz = unit emission normal / beam axis (0 for omni), w = shapeParam
    uint32_t stableIdLo = 0u;    // lower 32 bits of 64-bit stable light ID
    uint32_t stableIdHi = 0u;    // upper 32 bits of 64-bit stable light ID
    uint32_t flagsAndKind = 0u;  // packed kind, flags, falloffMode, sourceEpochLo
    float priorityBias = 1.0f;   // 1.0 default, 1.08 prev-frame hysteresis, 1e4 held-light priority
};
static_assert(sizeof(HybridLocalLight) == 64);

// 32-byte std430 cluster entry storing up to 8 candidate uint16 light indices + overflow counter.
struct alignas(16) HybridCluster {
    glm::uvec4 packedIdx{0u}; // 8 x uint16 indices (2 per uint32)
    uint32_t count = 0u;      // 0..8
    uint32_t overflow = 0u;   // candidates rejected past 8
    uint32_t pad0 = 0u;
    uint32_t pad1 = 0u;
};
static_assert(sizeof(HybridCluster) == 32);

// 176-byte std140 uniform buffer consumed by hybrid_light_cluster.comp and hybrid_lighting.comp.
struct alignas(16) HybridClusterUBO {
    glm::mat4 invUnjitteredProj{1.0f};
    glm::mat4 rasterView{1.0f};
    uint32_t gridX = 1u;
    uint32_t gridY = 1u;
    uint32_t gridZ = kHybridClusterGridZ;
    uint32_t activeLightCount = 0u;
    float zNear = kHybridClusterZNear;
    float zFar = kHybridClusterZFar;
    float logDepthScale = 1.0f;
    float logDepthBias = 0.0f;
    uint32_t screenWidth = 1u;
    uint32_t screenHeight = 1u;
    uint32_t maxLocalRaysPerPx = kHybridDefaultMaxLocalRaysPerPx;
    uint32_t sceneVersion = 0u;
};
static_assert(sizeof(HybridClusterUBO) == 176);

// 32-byte std430 per-frame local-lighting diagnostics buffer.
struct alignas(16) HybridLocalLightStats {
    uint32_t clusterOverflows = 0u;
    uint32_t maxClusterCount = 0u;
    uint32_t localRaysDispatched = 0u;
    uint32_t localRaysLit = 0u;
    uint32_t localRaysOccluded = 0u;
    uint32_t skippedNoEvidence = 0u;
    uint32_t activeLightCount = 0u;
    uint32_t droppedOverflowCount = 0u;
};
static_assert(sizeof(HybridLocalLightStats) == 32);

inline HybridClusterUBO makeHybridClusterUBO(const glm::mat4 &unjitteredProj,
                                             const glm::mat4 &rasterView,
                                             uint32_t screenWidth,
                                             uint32_t screenHeight,
                                             uint32_t activeLightCount,
                                             uint32_t maxLocalRaysPerPx = kHybridDefaultMaxLocalRaysPerPx,
                                             uint32_t sceneVersion = 0u,
                                             float zNear = kHybridClusterZNear,
                                             float zFar = kHybridClusterZFar,
                                             uint32_t gridZ = kHybridClusterGridZ) noexcept {
    HybridClusterUBO ubo{};
    ubo.invUnjitteredProj = glm::inverse(unjitteredProj);
    ubo.rasterView = rasterView;
    ubo.screenWidth = std::max(screenWidth, 1u);
    ubo.screenHeight = std::max(screenHeight, 1u);
    ubo.gridX = (ubo.screenWidth + kHybridClusterTileSize - 1u) / kHybridClusterTileSize;
    ubo.gridY = (ubo.screenHeight + kHybridClusterTileSize - 1u) / kHybridClusterTileSize;
    ubo.gridZ = std::max(gridZ, 1u);
    ubo.activeLightCount = activeLightCount;
    ubo.zNear = std::max(zNear, 1e-4f);
    ubo.zFar = std::max(zFar, ubo.zNear * 2.0f);
    const float invLogRatio = static_cast<float>(ubo.gridZ) / std::log(ubo.zFar / ubo.zNear);
    ubo.logDepthScale = invLogRatio;
    ubo.logDepthBias = -std::log(ubo.zNear) * invLogRatio;
    ubo.maxLocalRaysPerPx = std::min(maxLocalRaysPerPx, kHybridClusterMaxLights);
    ubo.sceneVersion = sceneVersion;
    return ubo;
}

inline uint32_t hybridClusterSliceFromDepth(float linearDepth,
                                            float zNear = kHybridClusterZNear,
                                            float zFar = kHybridClusterZFar,
                                            uint32_t gridZ = kHybridClusterGridZ) noexcept {
    const float safeNear = std::max(zNear, 1e-4f);
    const float safeFar = std::max(zFar, safeNear * 2.0f);
    const float clamped = std::clamp(linearDepth, safeNear, safeFar);
    const float t = std::log(clamped / safeNear) / std::log(safeFar / safeNear);
    const int idx = static_cast<int>(std::floor(t * static_cast<float>(gridZ)));
    return static_cast<uint32_t>(std::clamp(idx, 0, static_cast<int>(gridZ) - 1));
}

inline float hybridClusterDepthFromSlice(uint32_t slice,
                                         float zNear = kHybridClusterZNear,
                                         float zFar = kHybridClusterZFar,
                                         uint32_t gridZ = kHybridClusterGridZ) noexcept {
    const float safeNear = std::max(zNear, 1e-4f);
    const float safeFar = std::max(zFar, safeNear * 2.0f);
    const float frac = static_cast<float>(std::min(slice, gridZ)) / static_cast<float>(std::max(gridZ, 1u));
    return safeNear * std::pow(safeFar / safeNear, frac);
}

inline uint64_t hybridFnv1a64Init() noexcept {
    return 14695981039346656037ull;
}

inline uint64_t hybridFnv1a64Mix(uint64_t hash, uint64_t value) noexcept {
    hash ^= value;
    hash *= 1099511628211ull;
    return hash;
}

inline uint64_t hybridBlockLightStableId(int32_t wx, int32_t wy, int32_t wz, uint32_t kind, uint32_t subKey) noexcept {
    uint64_t h = hybridFnv1a64Init();
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(static_cast<uint32_t>(wx)));
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(static_cast<uint32_t>(wy)));
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(static_cast<uint32_t>(wz)));
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(kind));
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(subKey));
    return h == 0ull ? 1ull : h;
}

inline uint64_t hybridEntityLightStableId(uint64_t entityHash, uint32_t subIndex, uint32_t sourceTag) noexcept {
    uint64_t h = hybridFnv1a64Init();
    h = hybridFnv1a64Mix(h, 0x454E544C49474854ull);
    h = hybridFnv1a64Mix(h, entityHash);
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(subIndex));
    h = hybridFnv1a64Mix(h, static_cast<uint64_t>(sourceTag));
    return h == 0ull ? 1ull : h;
}

inline void setHybridLightStableId(HybridLocalLight &light, uint64_t id) noexcept {
    light.stableIdLo = static_cast<uint32_t>(id & 0xFFFFFFFFull);
    light.stableIdHi = static_cast<uint32_t>(id >> 32u);
}

inline uint64_t getHybridLightStableId(const HybridLocalLight &light) noexcept {
    return static_cast<uint64_t>(light.stableIdLo) | (static_cast<uint64_t>(light.stableIdHi) << 32u);
}

} // namespace hybrid_core
