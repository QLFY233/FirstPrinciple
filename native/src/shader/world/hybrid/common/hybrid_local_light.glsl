#ifndef HYBRID_LOCAL_LIGHT_GLSL
#define HYBRID_LOCAL_LIGHT_GLSL

// Shared pure GLSL local-light data structures, Reverse-Z clustered slicing, falloff, and BRDF helpers
// for Radiante Hybrid (in-game HybridModule and RenderLab). Carries no descriptor bindings.

const uint HYBRID_CLUSTER_TILE_SIZE = 16u;
const uint HYBRID_CLUSTER_MAX_LIGHTS = 8u;
const uint HYBRID_MAX_ACTIVE_LIGHTS = 1024u;

const uint HYBRID_LIGHT_KIND_BLOCK_FACE = 0u;
const uint HYBRID_LIGHT_KIND_BLOCK_POINT = 1u;
const uint HYBRID_LIGHT_KIND_HELD_MAIN = 2u;
const uint HYBRID_LIGHT_KIND_HELD_OFF = 3u;
const uint HYBRID_LIGHT_KIND_MOVING_ENTITY = 4u;
const uint HYBRID_LIGHT_KIND_DROPPED_ITEM = 5u;
const uint HYBRID_LIGHT_KIND_LAVA_MERGED = 6u;

const uint HYBRID_LIGHT_FALLOFF_FLAME = 0u;
const uint HYBRID_LIGHT_FALLOFF_INVSQ = 1u;
const uint HYBRID_LIGHT_FALLOFF_AREA_FACE = 2u;
const uint HYBRID_LIGHT_FALLOFF_BEAM = 3u;

const uint HYBRID_LIGHT_KIND_MASK = 0x0Fu;
const uint HYBRID_LIGHT_FLAG_HELD_PRIORITY = 1u << 4u;
const uint HYBRID_LIGHT_FLAG_PREV_SELECTED = 1u << 5u;
const uint HYBRID_LIGHT_FLAG_ONE_SIDED_FACE = 1u << 6u;
const uint HYBRID_LIGHT_FLAG_SKIP_PLAYER_SHADOW = 1u << 7u;
const uint HYBRID_LIGHT_FALLOFF_SHIFT = 8u;
const uint HYBRID_LIGHT_FALLOFF_MASK = 0x0Fu;

const float HYBRID_LOCAL_PI = 3.14159265359;
const float HYBRID_LOCAL_INV_PI = 0.31830988618;

struct HybridLocalLight {
    vec4 posRange;    // xyz = camera-relative world pos (blocks), w = maxRange (blocks)
    vec4 colorRadius; // rgb = linear luminous intensity, w = emitterRadius (blocks, >= 0.03)
    vec4 dirShape;    // xyz = unit emission normal / beam axis (0 for omni), w = shapeParam
    uint stableIdLo;
    uint stableIdHi;
    uint flagsAndKind;
    float priorityBias;
};

struct HybridCluster {
    uvec4 packedIdx; // 8 x uint16 light indices (2 per uint32)
    uint count;      // 0..8
    uint overflow;   // candidate lights rejected past 8
    uint pad0;
    uint pad1;
};

struct HybridLocalLightStats {
    uint clusterOverflows;
    uint maxClusterCount;
    uint localRaysDispatched;
    uint localRaysLit;
    uint localRaysOccluded;
    uint skippedNoEvidence;
    uint activeLightCount;
    uint droppedOverflowCount;
};

uint hybridLightKind(HybridLocalLight l) {
    return l.flagsAndKind & HYBRID_LIGHT_KIND_MASK;
}

uint hybridLightFalloffMode(HybridLocalLight l) {
    return (l.flagsAndKind >> HYBRID_LIGHT_FALLOFF_SHIFT) & HYBRID_LIGHT_FALLOFF_MASK;
}

bool hybridLightIsHeld(HybridLocalLight l) {
    return (l.flagsAndKind & HYBRID_LIGHT_FLAG_HELD_PRIORITY) != 0u;
}

bool hybridLightIsOneSided(HybridLocalLight l) {
    return (l.flagsAndKind & HYBRID_LIGHT_FLAG_ONE_SIDED_FACE) != 0u;
}

bool hybridLightSkipPlayerShadow(HybridLocalLight l) {
    return (l.flagsAndKind & HYBRID_LIGHT_FLAG_SKIP_PLAYER_SHADOW) != 0u;
}

uint hybridUnpackClusterLightIndex(uvec4 packedIdx, uint slot) {
    uint word = packedIdx[slot >> 1u];
    return ((slot & 1u) == 0u) ? (word & 0xFFFFu) : (word >> 16u);
}

uvec4 hybridPackClusterLightIndices(uint idx[8]) {
    return uvec4(
        (idx[0] & 0xFFFFu) | ((idx[1] & 0xFFFFu) << 16u),
        (idx[2] & 0xFFFFu) | ((idx[3] & 0xFFFFu) << 16u),
        (idx[4] & 0xFFFFu) | ((idx[5] & 0xFFFFu) << 16u),
        (idx[6] & 0xFFFFu) | ((idx[7] & 0xFFFFu) << 16u)
    );
}

float hybridLocalLuma(vec3 c) {
    return dot(max(c, vec3(0.0)), vec3(0.2126, 0.7152, 0.0722));
}

// Maps positive view-space linear depth to a logarithmic depth slice [0, gridZ - 1].
uint hybridClusterSliceFromDepth(float linearDepth, float zNear, float logDepthScale, float logDepthBias, uint gridZ) {
    float z = max(linearDepth, max(zNear, 1e-4));
    int slice = int(floor(log(z) * logDepthScale + logDepthBias));
    return uint(clamp(slice, 0, int(gridZ) - 1));
}

// Smooth range cutoff matching physical falloff at 0..0.75*R and reaching 0 cleanly at maxRange.
float hybridLightRangeFade(float dist, float maxRange) {
    float r = max(maxRange, 1e-3);
    if (dist >= r) {
        return 0.0;
    }
    float ratio = dist / r;
    float r2 = ratio * ratio;
    float w = max(1.0 - r2 * r2, 0.0);
    return w * w;
}

// Evaluates directional gain for spotlight / headlamp beams (matches Radiante vptBeamGain).
float hybridBeamGain(vec3 beamDir, vec3 lightToSurfaceDir, float sharpness) {
    float bLen = length(beamDir);
    if (bLen < 1e-4) {
        return 1.0;
    }
    float cosTheta = max(dot(beamDir / bLen, lightToSurfaceDir), 0.0);
    float s = max(sharpness, 2.0);
    return pow(cosTheta, s);
}

// Evaluates distance attenuation without surface NdotL.
float hybridEvalLightFalloff(uint falloffMode, float dist, float emitRadius) {
    float d = max(dist, 0.01);
    float r = max(emitRadius, 0.03);
    if (falloffMode == HYBRID_LIGHT_FALLOFF_FLAME || falloffMode == HYBRID_LIGHT_FALLOFF_BEAM) {
        // Matches upstream block_light_data.glsl point-light curve (1.024 / (2.0 + d^1.8)).
        return 1.024 / (2.0 + pow(d, 1.8));
    }
    // Inverse-square with soft emitter-radius floor to avoid point singularities.
    return 1.0 / max(d * d, r * r + 0.25);
}

// Evaluates scalar directional emitter factor for one-sided area faces and spotlight beams.
// toLight is the unit vector from shading point toward the light source.
float hybridEvalLightEmitterDir(HybridLocalLight l, vec3 toLight) {
    uint falloffMode = hybridLightFalloffMode(l);
    vec3 lightToSurface = -toLight;
    if (falloffMode == HYBRID_LIGHT_FALLOFF_AREA_FACE || hybridLightIsOneSided(l)) {
        float dirLen = length(l.dirShape.xyz);
        if (dirLen > 1e-4) {
            float front = dot(l.dirShape.xyz / dirLen, lightToSurface);
            return max(front, 0.0);
        }
    } else if (falloffMode == HYBRID_LIGHT_FALLOFF_BEAM) {
        return hybridBeamGain(l.dirShape.xyz, lightToSurface, l.dirShape.w);
    }
    return 1.0;
}

// Computes center-aimed local shadow ray tMax truncated outside the emitter's own geometry (torch top/stick
// corners ~0.18-0.21 blocks, lantern cage ~0.35 blocks), while capped strictly below 0.48 blocks so a light inside
// a block can never cross a 1-block-thick solid wall.
float hybridLocalShadowTMax(float lightDist, float emitRadius) {
    float r = clamp(emitRadius, 0.03, 0.45);
    float clearance = min(0.05 + 1.50 * r, 0.46);
    return max(lightDist - clearance, 0.0002);
}

// Evaluates unshadowed direct local lighting contribution (Lambert diffuse + GGX specular + Schlick Fresnel)
// in linear HDR radiance for a single HybridLocalLight.
vec3 hybridEvalLocalLightUnshadowed(HybridLocalLight l,
                                    vec3 surfPos,
                                    vec3 N,
                                    vec3 V,
                                    vec3 albedo,
                                    float roughness,
                                    float metallic) {
    vec3 toLightRaw = l.posRange.xyz - surfPos;
    float distSq = dot(toLightRaw, toLightRaw);
    float maxRange = l.posRange.w;
    if (maxRange <= 1e-4 || distSq >= maxRange * maxRange) {
        return vec3(0.0);
    }
    float dist = sqrt(max(distSq, 1e-8));
    vec3 L = toLightRaw / dist;

    float NdotL = max(dot(N, L), 0.0);
    if (NdotL <= 1e-4) {
        return vec3(0.0);
    }

    float emitterDir = hybridEvalLightEmitterDir(l, L);
    if (emitterDir <= 1e-4) {
        return vec3(0.0);
    }

    float falloff = hybridEvalLightFalloff(hybridLightFalloffMode(l), dist, l.colorRadius.w);
    float fade = hybridLightRangeFade(dist, maxRange);
    vec3 radiance = max(l.colorRadius.rgb, vec3(0.0)) * (falloff * fade * emitterDir);
    if (hybridLocalLuma(radiance) <= 1e-6) {
        return vec3(0.0);
    }

    float metal = clamp(metallic, 0.0, 1.0);
    float rough = clamp(roughness, 0.08, 1.0);
    float alpha = max(rough * rough, 0.0064);
    float alpha2 = alpha * alpha;

    float NdotV = max(dot(N, V), 1e-3);
    vec3 H = normalize(L + V);
    float NdotH = max(dot(N, H), 0.0);
    float VdotH = max(dot(V, H), 0.0);

    vec3 F0 = mix(vec3(0.04), albedo, metal);
    float oneMinusVH = 1.0 - VdotH;
    float oneMinusVH2 = oneMinusVH * oneMinusVH;
    vec3 F = F0 + (vec3(1.0) - F0) * (oneMinusVH2 * oneMinusVH2 * oneMinusVH);

    float denom = NdotH * NdotH * (alpha2 - 1.0) + 1.0;
    float D = alpha2 / max(HYBRID_LOCAL_PI * denom * denom, 1e-6);

    float k = (rough + 1.0);
    k = (k * k) * 0.125;
    float gV = NdotV / (NdotV * (1.0 - k) + k);
    float gL = NdotL / (NdotL * (1.0 - k) + k);
    float G = gV * gL;

    vec3 specular = (D * G * F) / max(4.0 * NdotV * NdotL, 1e-4);
    vec3 kD = (vec3(1.0) - F) * (1.0 - metal);
    vec3 diffuse = kD * albedo * HYBRID_LOCAL_INV_PI;

    return (diffuse + specular) * radiance * NdotL;
}

// Cluster density debug visualization: 0 = black, 1..8 = blue -> cyan -> green -> yellow, overflow > 0 = magenta.
vec3 hybridClusterDensityColor(uint count, uint overflow) {
    if (overflow > 0u) {
        return vec3(1.0, 0.15, 0.85);
    }
    if (count == 0u) {
        return vec3(0.0);
    }
    float t = clamp(float(count) / float(HYBRID_CLUSTER_MAX_LIGHTS), 0.0, 1.0);
    if (t < 0.333) {
        return mix(vec3(0.05, 0.15, 0.65), vec3(0.05, 0.72, 0.85), t * 3.0);
    }
    if (t < 0.666) {
        return mix(vec3(0.05, 0.72, 0.85), vec3(0.20, 0.85, 0.25), (t - 0.333) * 3.0);
    }
    return mix(vec3(0.20, 0.85, 0.25), vec3(0.98, 0.88, 0.12), (t - 0.666) * 3.0);
}

#endif
