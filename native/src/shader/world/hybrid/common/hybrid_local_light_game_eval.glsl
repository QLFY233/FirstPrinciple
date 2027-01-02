#ifndef HYBRID_LOCAL_LIGHT_GAME_EVAL_GLSL
#define HYBRID_LOCAL_LIGHT_GAME_EVAL_GLSL

// Shared pure GLSL local-light selection, target sampling, independent reference QMC sampling,
// and per-light probe diagnostic structures mirroring hybrid_lighting.comp lines 250-372 and 480-583.
// Carries no descriptor bindings.

#include "world/hybrid/common/hybrid_local_light.glsl"

const uint HYBRID_GAME_MAX_LOCAL_RAYS = 4u;
const uint HYBRID_GAME_MAX_PROBE_COUNT = 6u;
const float HYBRID_GAME_MIN_LUMA = 1e-5;
const float HYBRID_GAME_MIN_PROBE_RATIO = 0.025;
const float HYBRID_GAME_SMALL_FLAME_MAX_DISK_RADIUS = 0.04;
const float HYBRID_SAMPLE3PLUS1_DEFAULT_ALPHA = 0.25;
const float HYBRID_SAMPLE3PLUS1_WEIGHT_FLOOR = 1e-5;

// Per-light probe diagnostic skip reasons (must match local_light_contract.hpp).
const uint HYBRID_PROBE_SKIP_NONE_RAY = 0u;
const uint HYBRID_PROBE_SKIP_NONE_CACHE = 1u;
const uint HYBRID_PROBE_SKIP_DROPPED_FRUSTUM = 2u;
const uint HYBRID_PROBE_SKIP_DROPPED_GLOBAL_1024_CAP = 3u;
const uint HYBRID_PROBE_SKIP_DROPPED_CLUSTER_RANGE = 4u;
const uint HYBRID_PROBE_SKIP_DROPPED_CLUSTER_8_CAP = 5u;
const uint HYBRID_PROBE_SKIP_ZERO_OR_BELOW_THRESHOLD = 6u;
const uint HYBRID_PROBE_SKIP_OVER_PROBE_LIMIT_6 = 7u;
const uint HYBRID_PROBE_SKIP_BELOW_MIN_PROBE_SCORE = 8u;
const uint HYBRID_PROBE_SKIP_CACHE_MISS_NO_BUDGET = 9u;
const uint HYBRID_PROBE_SKIP_NO_RAY_BUDGET = 10u;
const uint HYBRID_PROBE_SKIP_OCCLUDED_BY_RAY = 11u;
const uint HYBRID_PROBE_SKIP_OCCLUDED_BY_CACHE = 12u;
const uint HYBRID_PROBE_SKIP_NOT_SAMPLED_TAIL = 13u;

// Per-light probe diagnostic bit flags (must match local_light_contract.hpp).
const uint HYBRID_PROBE_FLAG_IN_CLUSTER = 1u << 0u;
const uint HYBRID_PROBE_FLAG_RAY_TRACED = 1u << 1u;
const uint HYBRID_PROBE_FLAG_VIS_CACHE_HIT = 1u << 2u;
const uint HYBRID_PROBE_FLAG_VIS_CACHE_MISS = 1u << 3u;
const uint HYBRID_PROBE_FLAG_VIS_CACHE_REFRESH = 1u << 4u;
const uint HYBRID_PROBE_FLAG_SKIPPED_NO_EVIDENCE = 1u << 5u;
const uint HYBRID_PROBE_FLAG_SAMPLED_TAIL = 1u << 6u;

// Pass flags in HybridReplayDiagUBO::diag2.w.
const uint HYBRID_DIAG_FLAG_FIRST_PASS = 1u << 0u;
const uint HYBRID_DIAG_FLAG_LAST_PASS = 1u << 1u;
const uint HYBRID_DIAG_FLAG_WRITE_LINEAR_LOCAL = 1u << 2u;
const uint HYBRID_DIAG_FLAG_GAME_QUAD_ROT = 1u << 3u;
const uint HYBRID_DIAG_FLAG_SAMPLE_3PLUS1 = 1u << 4u;

struct HybridProbePixelHeader {
    vec4 camRelPosAndLinearDepth;
    vec4 normalAndRoughness;
    vec4 albedoAndDepth;
    vec4 viewDirAndSunVis;
    vec4 localDirectAndValid;
    vec4 finalSrgbAndMinProbe;
    uvec4 clusterPackedIdx;
    uint pxX;
    uint pxY;
    uint matId;
    uint valid;
    uint tileX;
    uint tileY;
    uint sliceZ;
    uint clusterId;
    uint clusterCount;
    uint clusterOverflow;
    uint candCount;
    uint maxLocalRays;
    uint visCacheEnabled;
    uint maxProbeCount;
    uint rotCand;
    uint recordCount;
};

struct HybridProbeLightRecord {
    vec4 unshadowedAndScore;
    vec4 visAndPad;
    vec4 contributedAndPad;
    uint lightIndex;
    uint pixelRank;
    uint flags;
    uint skipReason;
};

// Matches hybrid_lighting.comp lines 390-401.
vec3 hybridGameShadowOrigin(vec3 camRelPos, vec3 N, vec3 V, float eyeDist, float baseBias) {
    float b = max(baseBias, 1e-4);
    float epsN = max(min(b, 0.002), eyeDist * 2e-4);
    float epsV = max(0.0015, eyeDist * 4e-4);
    return camRelPos + N * epsN + V * epsV;
}

// Matches hybrid_lighting.comp lines 311-317.
float hybridGameMinProbeScore(float topScore, float topPriorityBias) {
    return HYBRID_GAME_MIN_PROBE_RATIO * topScore / max(topPriorityBias, 1.0);
}

uint hybridGameRotCand(uint clusterFrameIdx, uvec2 px, uint maxProbeCount) {
    return (maxProbeCount > 1u) ? (1u + ((clusterFrameIdx + px.x + px.y) % (maxProbeCount - 1u))) : 0u;
}

bool hybridGameIsRefreshWritePixel(uvec2 px, uint clusterFrameIdx) {
    return (((px.x ^ px.y ^ clusterFrameIdx) & 3u) == 0u);
}

bool hybridGameIsSmallFlame(HybridLocalLight light) {
    return (hybridLightKind(light) == HYBRID_LIGHT_KIND_BLOCK_POINT) &&
           (hybridLightFalloffMode(light) == HYBRID_LIGHT_FALLOFF_FLAME) &&
           (light.colorRadius.w <= 0.12);
}

// Matches hybrid_lighting.comp lines 555-568 (game 2D sample UV on emitter disk/face).
vec2 hybridGameLocalSampleUV(HybridLocalLight light, uvec2 px, bool runDenoiseQuadRot) {
    uint lightSeed = light.stableIdLo ^ light.stableIdHi;
    vec2 uLocal = hybridStableShadowSample(px, lightSeed);
    if (hybridGameIsSmallFlame(light) && runDenoiseQuadRot) {
        uint quadrant = (px.x & 1u) | ((px.y & 1u) << 1u);
        uint quad = hybridHashU32((px.x >> 1u) ^ ((px.y >> 1u) * 0x9E3779B1u) ^ lightSeed);
        float rotation = float(quad & 65535u) / 65536.0;
        uLocal = vec2(uLocal.x, rotation + float(quadrant) * 0.25);
    }
    return uLocal;
}

// Matches hybrid_lighting.comp lines 495-583 (emitter target projection, small-flame radius cap 0.04, and tMax).
void hybridGameComputeLocalRayTarget(HybridLocalLight light,
                                     vec3 shadowOrigin,
                                     vec3 N,
                                     bool softShadows,
                                     vec2 uLocal,
                                     out vec3 targetPos,
                                     out vec3 lightDir,
                                     out float tMax) {
    vec3 toLightCenter = light.posRange.xyz - shadowOrigin;
    float centerDist = length(toLightCenter);
    vec3 centerDir = toLightCenter / max(centerDist, 1e-6);
    targetPos = light.posRange.xyz;

    bool isFullBlockOmni = (hybridLightKind(light) == HYBRID_LIGHT_KIND_BLOCK_FACE) &&
                           !hybridLightIsOneSided(light) &&
                           (light.colorRadius.w >= 0.5);
    if (isFullBlockOmni) {
        vec3 fromLight = shadowOrigin - light.posRange.xyz;
        vec3 absFrom = abs(fromLight);
        vec3 faceAxis;
        vec3 faceU;
        vec3 faceV;
        if (absFrom.x >= absFrom.y && absFrom.x >= absFrom.z) {
            faceAxis = vec3((fromLight.x >= 0.0) ? 1.0 : -1.0, 0.0, 0.0);
            faceU = vec3(0.0, 1.0, 0.0);
            faceV = vec3(0.0, 0.0, 1.0);
        } else if (absFrom.y >= absFrom.z) {
            faceAxis = vec3(0.0, (fromLight.y >= 0.0) ? 1.0 : -1.0, 0.0);
            faceU = vec3(1.0, 0.0, 0.0);
            faceV = vec3(0.0, 0.0, 1.0);
        } else {
            faceAxis = vec3(0.0, 0.0, (fromLight.z >= 0.0) ? 1.0 : -1.0);
            faceU = vec3(1.0, 0.0, 0.0);
            faceV = vec3(0.0, 1.0, 0.0);
        }
        vec3 faceCenter = light.posRange.xyz + faceAxis * 0.52;
        targetPos = faceCenter;
        if (softShadows) {
            vec2 jitterUV = (uLocal * 2.0 - 1.0) * 0.38;
            vec3 jitteredTarget = faceCenter + faceU * jitterUV.x + faceV * jitterUV.y;
            vec3 toJittered = jitteredTarget - shadowOrigin;
            float jLen = length(toJittered);
            if (jLen > 1e-4 && dot(toJittered / jLen, N) > 0.01) {
                targetPos = jitteredTarget;
            }
        }
        vec3 toLight = targetPos - shadowOrigin;
        float lightDist = length(toLight);
        lightDir = toLight / max(lightDist, 1e-5);
        tMax = (centerDist < 0.55) ? 0.0002 : max(lightDist - 0.015, 0.0002);
    } else if (hybridLightKind(light) == HYBRID_LIGHT_KIND_BLOCK_POINT &&
               hybridLightFalloffMode(light) == HYBRID_LIGHT_FALLOFF_FLAME &&
               light.dirShape.w > 0.0) {
        if (softShadows) {
            targetPos += hybridSampleDiskOffset(centerDir, min(0.055, centerDist * 0.25), uLocal);
        }
        vec3 toLight = targetPos - shadowOrigin;
        float lightDist = length(toLight);
        lightDir = toLight / max(lightDist, 1e-5);
        vec3 halfSize = mix(vec3(0.0625), vec3(light.dirShape.w), abs(light.dirShape.xyz));
        vec3 offset = targetPos - light.posRange.xyz;
        vec3 exitT = (halfSize + sign(lightDir) * offset) / max(abs(lightDir), vec3(1e-6));
        tMax = max(lightDist - min(exitT.x, min(exitT.y, exitT.z)) - 0.002, 0.0002);
    } else {
        if (softShadows) {
            float diskRadius = min(clamp(light.colorRadius.w * 0.55, 0.015, 0.25), centerDist * 0.25);
            if (hybridGameIsSmallFlame(light)) {
                diskRadius = min(diskRadius, HYBRID_GAME_SMALL_FLAME_MAX_DISK_RADIUS);
            }
            vec3 jitteredTarget = light.posRange.xyz + hybridSampleDiskOffset(centerDir, diskRadius, uLocal);
            vec3 toJittered = jitteredTarget - shadowOrigin;
            float jLen = length(toJittered);
            if (jLen > 1e-4 && dot(toJittered / jLen, N) > 0.01) {
                targetPos = jitteredTarget;
            }
        }
        vec3 toLight = targetPos - shadowOrigin;
        float lightDist = length(toLight);
        lightDir = toLight / max(lightDist, 1e-5);
        tMax = hybridLocalShadowTMax(lightDist, light.colorRadius.w);
    }
}

// Independent progressive 2D low-discrepancy Halton(2, 3) sequence with per-(pixel, light, seed)
// Cranley-Patterson rotation. Completely independent of hybridStableShadowSample / hybridShadowNoise2D.
float hybridRefRadicalInverse2(uint bits) {
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return float(bits) * 2.3283064365386963e-10;
}

float hybridRefRadicalInverse3(uint n) {
    const float invBase = 1.0 / 3.0;
    float f = invBase;
    float r = 0.0;
    while (n > 0u) {
        uint q = n / 3u;
        uint rem = n - q * 3u;
        r += float(rem) * f;
        f *= invBase;
        n = q;
    }
    return r;
}

uint hybridRefPcg(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

vec2 hybridRefSoftShadowSample(uvec2 px, uint stableIdLo, uint stableIdHi, uint sampleIdx, uint refSeed) {
    uint s0 = hybridRefPcg(px.x ^ hybridRefPcg(px.y ^ hybridRefPcg(stableIdLo ^ hybridRefPcg(refSeed + 0x13579BDFu))));
    uint s1 = hybridRefPcg(px.y ^ hybridRefPcg(px.x ^ hybridRefPcg(stableIdHi ^ hybridRefPcg(refSeed + 0x2468ACE1u))));
    vec2 shift = vec2(float(s0 & 0xFFFFFFu), float(s1 & 0xFFFFFFu)) * (1.0 / 16777216.0);
    uint idx1 = sampleIdx + 1u;
    return fract(vec2(hybridRefRadicalInverse2(idx1), hybridRefRadicalInverse3(idx1)) + shift);
}

// Independent per-(pixel, frame, seed) i.i.d. uniform scalar in [0, 1) for 3+1 tail sampling.
// Depends on frameIndex so multi-frame Monte Carlo estimation is stripe-free and unbiased.
float hybridSampleTailU01(uvec2 px, uint frameIndex, uint seed) {
    uint h = hybridRefPcg(px.x ^ hybridRefPcg(px.y + 0x9E3779B9u));
    h = hybridRefPcg(h ^ hybridRefPcg(frameIndex + 0x85EBCA6Bu));
    h = hybridRefPcg(h ^ seed ^ 0xC2B2AE35u);
    return float(h >> 8u) * (1.0 / 16777216.0);
}

#endif
