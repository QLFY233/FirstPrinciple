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
// Cover a held source and three placed lights without reusing half-cell visibility at their crossover.
inline constexpr uint32_t kHybridDefaultMaxLocalRaysPerPx = 4u;
inline constexpr float kHybridClusterZNear = 0.05f;
inline constexpr float kHybridClusterZFar = 96.0f;

// HybridClusterUBO::flags bits shared across cluster mark, light cluster, and lighting shaders.
inline constexpr uint32_t kHybridClusterFlagActiveMaskEnabled = 1u << 0u;
inline constexpr uint32_t kHybridClusterFlagDepthPartitioned = 1u << 1u;

// One completed table plus one equally sized atomic staging table.
inline constexpr uint32_t kHybridVisCacheSlots = 65536u;
inline constexpr uint32_t kHybridVisCacheMask = kHybridVisCacheSlots - 1u;
inline constexpr uint32_t kHybridVisCacheDefaultMaxAge = 16u;

// Default celestial soft-shadow angular half-radii (radians).
inline constexpr float kHybridSunHalfAngleRad = 0.019f;  // ~1.09 deg soft contact-hardening penumbra
inline constexpr float kHybridMoonHalfAngleRad = 0.017f; // ~0.97 deg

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
    EndRodX = 5u,
    EndRodY = 6u,
    EndRodZ = 7u,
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

// 16-byte std430 world-space local-light visibility cache entry (65536 slots = 1 MiB).
// Keyed by (lightStableId64, worldHalfCellXYZ, normalAxis6, sceneVersion, lightEpochLo).
// packedVisConf packs RGB7 visibility (bits 0..20), valid bit (bit 21), and a 10-bit (keyTag^versionEpoch)
// checksum (bits 22..31) so concurrent writes can never produce a cross-key false-positive leak.
struct alignas(16) HybridVisCacheEntry {
    uint32_t keyTag = 0u;        // non-zero 32-bit secondary hash tag (0 = empty)
    uint32_t packedVisConf = 0u; // R7 | (G7<<7) | (B7<<14) | (valid<<21) | (checksum10<<22)
    uint32_t lastFrame = 0u;     // frameIndex when written
    uint32_t versionEpoch = 0u;  // (sceneVersion & 0xFFFFu) | ((lightEpochLo & 0xFFFFu) << 16u)
};
static_assert(sizeof(HybridVisCacheEntry) == 16);
inline constexpr uint32_t kHybridVisCacheBytes = 2u * kHybridVisCacheSlots * sizeof(HybridVisCacheEntry);
inline constexpr uint32_t kHybridVisCacheCommitGroups = (kHybridVisCacheSlots + 63u) / 64u;

// 192-byte std140 uniform buffer consumed by hybrid_cluster_mark.comp, hybrid_light_cluster.comp,
// and hybrid_lighting.comp / m1c_sun_shadow.comp.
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
    uint32_t flags = 0u;          // kHybridClusterFlag*
    uint32_t frameIndex = 0u;     // monotonic frame index for RNG & visibility cache age
    uint32_t visCacheMask = 0u;   // kHybridVisCacheMask when cache enabled, 0 to disable
    uint32_t visCacheMaxAge = kHybridVisCacheDefaultMaxAge;
};
static_assert(sizeof(HybridClusterUBO) == 192);

// 48-byte std430 per-frame local-lighting diagnostics buffer.
struct alignas(16) HybridLocalLightStats {
    uint32_t clusterOverflows = 0u;
    uint32_t maxClusterCount = 0u;
    uint32_t localRaysDispatched = 0u;
    uint32_t localRaysLit = 0u;
    uint32_t localRaysOccluded = 0u;
    uint32_t skippedNoEvidence = 0u;
    uint32_t activeLightCount = 0u;
    uint32_t droppedOverflowCount = 0u;
    uint32_t visCacheHits = 0u;
    uint32_t visCacheMisses = 0u;
    uint32_t visCacheWrites = 0u;
    uint32_t activeClusterCount = 0u;
};
static_assert(sizeof(HybridLocalLightStats) == 48);

inline HybridClusterUBO makeHybridClusterUBO(const glm::mat4 &unjitteredProj,
                                             const glm::mat4 &rasterView,
                                             uint32_t screenWidth,
                                             uint32_t screenHeight,
                                             uint32_t activeLightCount,
                                             uint32_t maxLocalRaysPerPx = kHybridDefaultMaxLocalRaysPerPx,
                                             uint32_t sceneVersion = 0u,
                                             float zNear = kHybridClusterZNear,
                                             float zFar = kHybridClusterZFar,
                                             uint32_t gridZ = kHybridClusterGridZ,
                                             uint32_t flags = 0u,
                                             uint32_t frameIndex = 0u,
                                             uint32_t visCacheMask = 0u,
                                             uint32_t visCacheMaxAge = kHybridVisCacheDefaultMaxAge) noexcept {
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
    ubo.flags = flags;
    ubo.frameIndex = frameIndex;
    ubo.visCacheMask = visCacheMask;
    ubo.visCacheMaxAge = std::max(visCacheMaxAge, 1u);
    return ubo;
}

inline uint16_t getHybridLightEpochLo(const HybridLocalLight &light) noexcept {
    return static_cast<uint16_t>((light.flagsAndKind >> kHybridLightEpochShift) & 0xFFFFu);
}

inline void setHybridLightEpochLo(HybridLocalLight &light, uint16_t epochLo) noexcept {
    light.flagsAndKind = (light.flagsAndKind & 0xFFFFu) | (static_cast<uint32_t>(epochLo) << kHybridLightEpochShift);
}

// Splits a double-precision world camera position into exact half-block integer cell + fractional offset [0, 1)
// so GPU world-space half-cell quantization stays drift-free anywhere inside Minecraft's world border.
inline void splitCameraHalfCell(const glm::dvec3 &cameraPos,
                                glm::ivec3 &outCellOrigin,
                                glm::vec3 &outCellFrac) noexcept {
    const glm::dvec3 scaled = cameraPos * 2.0;
    const glm::dvec3 floored = glm::floor(scaled);
    outCellOrigin = glm::ivec3(static_cast<int32_t>(floored.x),
                               static_cast<int32_t>(floored.y),
                               static_cast<int32_t>(floored.z));
    outCellFrac = glm::vec3(scaled - floored);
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

// Local-light evaluation path selector for RenderLab diagnostics & reference calibration.
enum class HybridLocalLightMode : uint32_t {
    Legacy = 0u,           // Original M4a/M4b m1c_sun_shadow.comp path (preserved bit-for-bit for regressions)
    Game = 1u,             // In-game hybrid_lighting.comp homologous selection/cache/sampling path
    Reference = 2u,        // Pre-truncation full-light linear FP32 reference (no 1024/cluster/4-ray/top-6 cap)
    GameSample3Plus1 = 3u, // Experimental 3 top-ranked + 1 positive-probability tail sampled light (cache disabled)
};

// Constants matching hybrid_lighting.comp lines 250-372 and 553-583.
inline constexpr uint32_t kHybridGameMaxLocalRays = 4u;
inline constexpr uint32_t kHybridGameMaxProbeCount = 6u;
inline constexpr float kHybridGameMinLuma = 1e-5f;
inline constexpr float kHybridGameMinProbeScoreRatio = 0.025f;
inline constexpr float kHybridGameSmallFlameMaxDiskRadius = 0.04f;
inline constexpr float kHybridSample3Plus1DefaultAlpha = 0.25f;
inline constexpr float kHybridSample3Plus1WeightFloor = 1e-5f;

// Per-light probe diagnostic skip reasons (shared between C++ and GLSL).
inline constexpr uint32_t kHybridProbeSkipNoneRay = 0u;
inline constexpr uint32_t kHybridProbeSkipNoneCache = 1u;
inline constexpr uint32_t kHybridProbeSkipDroppedFrustum = 2u;
inline constexpr uint32_t kHybridProbeSkipDroppedGlobal1024Cap = 3u;
inline constexpr uint32_t kHybridProbeSkipDroppedClusterRangeOrHalfspace = 4u;
inline constexpr uint32_t kHybridProbeSkipDroppedCluster8Cap = 5u;
inline constexpr uint32_t kHybridProbeSkipZeroOrBelowThreshold = 6u;
inline constexpr uint32_t kHybridProbeSkipOverProbeLimit6 = 7u;
inline constexpr uint32_t kHybridProbeSkipBelowMinProbeScore = 8u;
inline constexpr uint32_t kHybridProbeSkipCacheMissNoBudget = 9u;
inline constexpr uint32_t kHybridProbeSkipNoRayBudget = 10u;
inline constexpr uint32_t kHybridProbeSkipOccludedByRay = 11u;
inline constexpr uint32_t kHybridProbeSkipOccludedByCache = 12u;
inline constexpr uint32_t kHybridProbeSkipNotSampledTail = 13u;

// Per-light probe diagnostic bit flags (shared between C++ and GLSL).
inline constexpr uint32_t kHybridProbeFlagInCluster = 1u << 0u;
inline constexpr uint32_t kHybridProbeFlagRayTraced = 1u << 1u;
inline constexpr uint32_t kHybridProbeFlagVisCacheHit = 1u << 2u;
inline constexpr uint32_t kHybridProbeFlagVisCacheMiss = 1u << 3u;
inline constexpr uint32_t kHybridProbeFlagVisCacheRefresh = 1u << 4u;
inline constexpr uint32_t kHybridProbeFlagSkippedNoEvidence = 1u << 5u;
inline constexpr uint32_t kHybridProbeFlagSampledTail = 1u << 6u;

inline const char *hybridProbeSkipReasonName(uint32_t reason) noexcept {
    switch (reason) {
        case kHybridProbeSkipNoneRay: return "contributed_ray";
        case kHybridProbeSkipNoneCache: return "contributed_cache";
        case kHybridProbeSkipDroppedFrustum: return "dropped_frustum";
        case kHybridProbeSkipDroppedGlobal1024Cap: return "dropped_global_1024_cap";
        case kHybridProbeSkipDroppedClusterRangeOrHalfspace: return "dropped_cluster_range_or_halfspace";
        case kHybridProbeSkipDroppedCluster8Cap: return "dropped_cluster_8_cap";
        case kHybridProbeSkipZeroOrBelowThreshold: return "zero_or_below_threshold";
        case kHybridProbeSkipOverProbeLimit6: return "skipped_over_probe_limit_6";
        case kHybridProbeSkipBelowMinProbeScore: return "skipped_below_min_probe_score";
        case kHybridProbeSkipCacheMissNoBudget: return "skipped_cache_miss_no_budget";
        case kHybridProbeSkipNoRayBudget: return "skipped_no_ray_budget";
        case kHybridProbeSkipOccludedByRay: return "occluded_by_ray";
        case kHybridProbeSkipOccludedByCache: return "occluded_by_cache";
        case kHybridProbeSkipNotSampledTail: return "not_sampled_tail";
        default: return "unknown";
    }
}

// 176-byte std430 probe pixel header populated by replay_local_game.comp / replay_local_reference.comp.
struct alignas(16) HybridProbePixelHeader {
    glm::vec4 camRelPosAndLinearDepth{0.0f}; // xyz = camRelPos, w = linearDepth
    glm::vec4 normalAndRoughness{0.0f};      // xyz = N, w = roughness
    glm::vec4 albedoAndDepth{0.0f};          // rgb = albedo, w = ndcDepth
    glm::vec4 viewDirAndSunVis{0.0f};        // xyz = V, w = sunVisibility
    glm::vec4 localDirectAndValid{0.0f};     // rgb = linear FP32 localDirect, w = valid (1.0 or 0.0)
    glm::vec4 finalSrgbAndMinProbe{0.0f};    // rgb = final sRGB, w = minProbeScore
    glm::uvec4 clusterPackedIdx{0u};         // 8 x uint16 cluster light indices
    uint32_t pxX = 0u;
    uint32_t pxY = 0u;
    uint32_t matId = 0u;
    uint32_t valid = 0u;
    uint32_t tileX = 0u;
    uint32_t tileY = 0u;
    uint32_t sliceZ = 0u;
    uint32_t clusterId = 0u;
    uint32_t clusterCount = 0u;
    uint32_t clusterOverflow = 0u;
    uint32_t candCount = 0u;
    uint32_t maxLocalRays = 0u;
    uint32_t visCacheEnabled = 0u;
    uint32_t maxProbeCount = 0u;
    uint32_t rotCand = 0u;
    uint32_t recordCount = 0u;
};
static_assert(sizeof(HybridProbePixelHeader) == 176);

// 64-byte std430 per-light probe diagnostic record populated by replay_local_game / replay_local_reference.
struct alignas(16) HybridProbeLightRecord {
    glm::vec4 unshadowedAndScore{0.0f}; // rgb = unshadowed contrib, w = pixelScore
    glm::vec4 visAndPad{0.0f};          // rgb = visibility, w = proposalProb (0 in non-sampling modes)
    glm::vec4 contributedAndPad{0.0f};  // rgb = contributed linear RGB, w = 0
    uint32_t lightIndex = 0u;
    uint32_t pixelRank = 0xFFFFFFFFu;
    uint32_t flags = 0u;
    uint32_t skipReason = 0u;
};
static_assert(sizeof(HybridProbeLightRecord) == 64);

// 48-byte std140 uniform block for replay diagnostic & multi-pass reference accumulation.
struct alignas(16) HybridReplayDiagUBO {
    uint32_t probeX = 0u;
    uint32_t probeY = 0u;
    uint32_t probeEnabled = 0u;
    uint32_t maxProbeRecords = 0u;
    uint32_t totalAllLights = 0u;
    uint32_t batchLightOffset = 0u;
    uint32_t batchLightCount = 0u;
    uint32_t sampleOffset = 0u; // in sample3Plus1 mode: floatBitsToUint(sampleUniformAlpha)
    uint32_t sampleCount = 1u;
    uint32_t totalSpp = 1u;
    uint32_t refSeed = 0u;
    uint32_t passFlags = 0u; // bit0=firstPass, bit1=lastPass, bit2=writeLinearLocal, bit3=gameQuadRot, bit4=sample3Plus1
};
static_assert(sizeof(HybridReplayDiagUBO) == 48);

inline constexpr uint32_t kHybridDiagFlagFirstPass = 1u << 0u;
inline constexpr uint32_t kHybridDiagFlagLastPass = 1u << 1u;
inline constexpr uint32_t kHybridDiagFlagWriteLinearLocal = 1u << 2u;
inline constexpr uint32_t kHybridDiagFlagGameQuadRot = 1u << 3u;
inline constexpr uint32_t kHybridDiagFlagSample3Plus1 = 1u << 4u;

// Defensive mixture proposal distribution for 3+1 positive-probability tail sampling (CPU mirror of GLSL).
inline void computeHybridSample3Plus1TailProbsCpu(const float *tailLumas,
                                                  uint32_t tailCount,
                                                  float sampleUniformAlpha,
                                                  float *outProbs) noexcept {
    if (tailCount == 0u || tailLumas == nullptr || outProbs == nullptr) return;
    const float alpha = std::clamp(sampleUniformAlpha, 0.0f, 1.0f);
    float sumW = 0.0f;
    for (uint32_t t = 0u; t < tailCount; ++t) {
        sumW += std::max(tailLumas[t], kHybridSample3Plus1WeightFloor);
    }
    const float invSumW = 1.0f / std::max(sumW, 1e-12f);
    const float invTail = 1.0f / static_cast<float>(tailCount);
    for (uint32_t t = 0u; t < tailCount; ++t) {
        const float w = std::max(tailLumas[t], kHybridSample3Plus1WeightFloor);
        outProbs[t] = (1.0f - alpha) * (w * invSumW) + alpha * invTail;
    }
}

// Exact CPU mirror of hybrid_local_light.glsl evaluation functions for analytical cross-checking and L0 tests.
inline float hybridLocalLumaCpu(const glm::vec3 &c) noexcept {
    const glm::vec3 clamped = glm::max(c, glm::vec3(0.0f));
    return clamped.r * 0.2126f + clamped.g * 0.7152f + clamped.b * 0.0722f;
}

inline float hybridLightRangeFadeCpu(float dist, float maxRange) noexcept {
    const float r = std::max(maxRange, 1e-3f);
    if (dist >= r) return 0.0f;
    const float ratio = dist / r;
    const float r2 = ratio * ratio;
    const float w = std::max(1.0f - r2 * r2, 0.0f);
    return w * w;
}

inline float hybridBeamGainCpu(const glm::vec3 &beamDir,
                               const glm::vec3 &lightToSurfaceDir,
                               float sharpness) noexcept {
    const float bLen = glm::length(beamDir);
    if (bLen < 1e-4f) return 1.0f;
    const float cosTheta = std::max(glm::dot(beamDir / bLen, lightToSurfaceDir), 0.0f);
    const float s = std::max(sharpness, 2.0f);
    return std::pow(cosTheta, s);
}

inline float hybridEvalLightFalloffCpu(uint32_t falloffMode, float dist, float emitRadius) noexcept {
    const float d = std::max(dist, 0.01f);
    const float r = std::max(emitRadius, 0.03f);
    if (falloffMode == static_cast<uint32_t>(HybridLocalLightFalloff::Flame) ||
        falloffMode == static_cast<uint32_t>(HybridLocalLightFalloff::Beam)) {
        return 1.024f / (2.0f + std::pow(d, 1.8f));
    }
    return 1.0f / std::max(d * d, r * r + 0.25f);
}

inline float hybridEvalLightEmitterDirCpu(const HybridLocalLight &l, const glm::vec3 &toLight) noexcept {
    const uint32_t falloffMode = (l.flagsAndKind >> kHybridLightFalloffShift) & kHybridLightFalloffMask;
    const bool oneSided = (l.flagsAndKind & kHybridLightFlagOneSidedFace) != 0u;
    const glm::vec3 lightToSurface = -toLight;
    if (falloffMode == static_cast<uint32_t>(HybridLocalLightFalloff::AreaFace) || oneSided) {
        const glm::vec3 d(l.dirShape.x, l.dirShape.y, l.dirShape.z);
        const float dirLen = glm::length(d);
        if (dirLen > 1e-4f) {
            return std::max(glm::dot(d / dirLen, lightToSurface), 0.0f);
        }
    } else if (falloffMode == static_cast<uint32_t>(HybridLocalLightFalloff::Beam)) {
        return hybridBeamGainCpu(glm::vec3(l.dirShape), lightToSurface, l.dirShape.w);
    }
    return 1.0f;
}

inline glm::vec3 evalHybridLocalLightUnshadowedCpu(const HybridLocalLight &l,
                                                   const glm::vec3 &surfPos,
                                                   const glm::vec3 &N,
                                                   const glm::vec3 &V,
                                                   const glm::vec3 &albedo,
                                                   float roughness,
                                                   float metallic = 0.0f) noexcept {
    constexpr float kPi = 3.14159265359f;
    constexpr float kInvPi = 0.31830988618f;
    const glm::vec3 toLightRaw = glm::vec3(l.posRange) - surfPos;
    const float distSq = glm::dot(toLightRaw, toLightRaw);
    const float maxRange = l.posRange.w;
    if (maxRange <= 1e-4f || distSq >= maxRange * maxRange) {
        return glm::vec3(0.0f);
    }
    const float dist = std::sqrt(std::max(distSq, 1e-8f));
    const glm::vec3 L = toLightRaw / dist;

    const float NdotL = std::max(glm::dot(N, L), 0.0f);
    if (NdotL <= 1e-4f) return glm::vec3(0.0f);

    const float emitterDir = hybridEvalLightEmitterDirCpu(l, L);
    if (emitterDir <= 1e-4f) return glm::vec3(0.0f);

    const uint32_t falloffMode = (l.flagsAndKind >> kHybridLightFalloffShift) & kHybridLightFalloffMask;
    const float falloff = hybridEvalLightFalloffCpu(falloffMode, dist, l.colorRadius.w);
    const float fade = hybridLightRangeFadeCpu(dist, maxRange);
    const glm::vec3 radiance = glm::max(glm::vec3(l.colorRadius), glm::vec3(0.0f)) * (falloff * fade * emitterDir);
    if (hybridLocalLumaCpu(radiance) <= 1e-6f) return glm::vec3(0.0f);

    const float metal = std::clamp(metallic, 0.0f, 1.0f);
    const float rough = std::clamp(roughness, 0.08f, 1.0f);
    const float alpha = std::max(rough * rough, 0.0064f);
    const float alpha2 = alpha * alpha;

    const float NdotV = std::max(glm::dot(N, V), 1e-3f);
    const glm::vec3 H = glm::normalize(L + V);
    const float NdotH = std::max(glm::dot(N, H), 0.0f);
    const float VdotH = std::max(glm::dot(V, H), 0.0f);

    const glm::vec3 F0 = glm::mix(glm::vec3(0.04f), albedo, metal);
    const float oneMinusVH = 1.0f - VdotH;
    const float oneMinusVH2 = oneMinusVH * oneMinusVH;
    const glm::vec3 F = F0 + (glm::vec3(1.0f) - F0) * (oneMinusVH2 * oneMinusVH2 * oneMinusVH);

    const float denom = NdotH * NdotH * (alpha2 - 1.0f) + 1.0f;
    const float D = alpha2 / std::max(kPi * denom * denom, 1e-6f);

    float k = rough + 1.0f;
    k = (k * k) * 0.125f;
    const float gV = NdotV / (NdotV * (1.0f - k) + k);
    const float gL = NdotL / (NdotL * (1.0f - k) + k);
    const float G = gV * gL;

    const glm::vec3 specular = (D * G * F) / std::max(4.0f * NdotV * NdotL, 1e-4f);
    const glm::vec3 kD = (glm::vec3(1.0f) - F) * (1.0f - metal);
    const glm::vec3 diffuse = kD * albedo * kInvPi;
    return (diffuse + specular) * radiance * NdotL;
}

} // namespace hybrid_core
