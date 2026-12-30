#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "world/hybrid/common/hybrid_material.glsl"

// Zero-copy BDA vertex pulling directly from Radiante's Entity GPU buffers (world entities,
// block entities, dropped items, sign text, and first-person hands / held items).

layout(std430, buffer_reference, buffer_reference_align = 4) readonly buffer UintBuffer {
    uint w[];
};

layout(std430, buffer_reference, buffer_reference_align = 8) readonly buffer PosWideBuffer {
    vec4 v[]; // xyz = local entity vertex position, w = pad0
};

layout(std140, set = 0, binding = 1) uniform HybridFrameUBO {
    mat4 rasterViewProj;
    mat4 rasterView;
    mat4 prevRasterViewProj;
    mat4 handRasterViewProj;
    mat4 prevHandRasterViewProj;
    mat4 handCamFixedRot;
    mat4 textureMat;
    vec4 cameraDelta;
    vec4 jitterAndScreen;
    uint width;
    uint height;
    uint flags;
    uint overlayTextureID;
    uint skyType;
    float waterEffectStrength;
    uint pad1;
    uint pad2;
    vec4 wrappedCameraPos;
    vec4 currWind;
    vec4 prevWind;
} frameUBO;

struct HybridEntityDraw {
    vec4 modelRow0;
    vec4 modelRow1;
    vec4 modelRow2;
    vec4 prevModelRow0;
    vec4 prevModelRow1;
    vec4 prevModelRow2;
    uint64_t indexAddr;
    uint64_t posAddr;
    uint64_t matAddr;
    uint64_t lastIndexAddr;
    uint64_t lastPosAddr;
    uint flags; // bit0=isHand, bit1=hasPrevGeo, bit2=isText, bit3=zOffsetForward
    uint pad0;
};

layout(std430, set = 0, binding = 2) readonly buffer HybridEntityDrawBuffer {
    HybridEntityDraw draws[];
} entityDraws;

// Shared 48-byte push constant layout with hybrid_gbuffer.vert (sectionSlot carries drawIndex).
layout(push_constant) uniform HybridDrawPushConstants {
    uint64_t indexAddr;
    uint64_t posAddr;
    uint64_t matAddr;
    uint flags;
    uint sectionSlot; // index into entityDraws.draws[]
    vec4 sectionOffsetCamRel;
} pc;

layout(location = 0) out vec3 outCamRelPos;
layout(location = 1) out vec3 outPrevCamRelPos;
layout(location = 2) out vec3 outNormal;
layout(location = 3) out vec4 outUvAndGlint;
layout(location = 4) out vec4 outColor;
layout(location = 5) flat out uvec4 outTexAndMat;      // x=texId, y=glintTexId, z=matId, w=packedFlags
layout(location = 6) flat out ivec4 outOverlayAndFlags; // xy=overlayUV, z=entityFlags, w=0
layout(location = 7) out vec3 outRoughEmissSky; // x=roughness, y=emission, z=skyLight

const uint kUseColorLayerBit = 1u << 0u;
const uint kUseTextureBit = 1u << 1u;
const uint kUseOverlayBit = 1u << 2u;
const uint kUseGlintBit = 1u << 3u;
const uint kUseNormBit = 1u << 4u;
const uint kFrostSurfaceBit = 1u << 6u;
const uint kAlphaModeShift = 8u;
const uint kEmissionOverrideBit = 1u << 16u;
const uint kWaterSurfaceBit = 1u << 17u;
const uint kGlassSurfaceBit = 1u << 20u;
const uint kPlantSurfaceBit = 1u << 21u;
const uint kBlendSurfaceBit = 1u << 25u;
const uint kUnlitSurfaceBit = 1u << 26u;
const uint kThinSurfaceBit = 1u << 27u;
const uint kLavaSurfaceBit = 1u << 28u;
const uint kLeavesSurfaceBit = 1u << 30u;
const uint kGlowLightSurfaceBit = 1u << 31u;

const uint kAlphaModeCutout = 1u;
const uint kAlphaModeTransparent = 2u;

const uint kEntityFlagHand = 1u << 0u;
const uint kEntityFlagHasPrevGeo = 1u << 1u;
const uint kEntityFlagIsText = 1u << 2u;
const uint kEntityFlagZOffsetForward = 1u << 3u;

vec3 decodeOctNormal(uint packedNormal) {
    if (packedNormal == 0x80008000u) {
        return vec3(0.0);
    }
    vec2 e = unpackSnorm2x16(packedNormal);
    vec3 n = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    float len = length(n);
    return (len > 1e-6) ? (n / len) : vec3(0.0);
}

vec3 transformPoint3x4(vec4 r0, vec4 r1, vec4 r2, vec3 p) {
    vec4 h = vec4(p, 1.0);
    return vec3(dot(r0, h), dot(r1, h), dot(r2, h));
}

// Signed cofactor normal transform: handles non-uniform scale and mirrored negative-determinant rigid limbs.
vec3 transformNormalCofactor(vec3 r0, vec3 r1, vec3 r2, vec3 n) {
    vec3 c0 = cross(r1, r2);
    vec3 c1 = cross(r2, r0);
    vec3 c2 = cross(r0, r1);
    float det = dot(r0, c0);
    vec3 outN = vec3(dot(c0, n), dot(c1, n), dot(c2, n));
    if (det < 0.0) {
        outN = -outN;
    }
    float len = length(outN);
    return (len > 1e-6) ? (outN / len) : vec3(0.0);
}

void main() {
    uint k = uint(gl_VertexIndex);
    HybridEntityDraw d = entityDraws.draws[pc.sectionSlot];

    // 1. Pull 32-bit vertex index & local position.
    UintBuffer idxBuf = UintBuffer(d.indexAddr);
    uint vIdx = idxBuf.w[k];
    PosWideBuffer posBuf = PosWideBuffer(d.posAddr);
    vec3 localPos = posBuf.v[vIdx].xyz;

    // 2. Pull full 10-word PackedMaterialVertex (40 bytes/vertex).
    UintBuffer matBuf = UintBuffer(d.matAddr);
    uint base = vIdx * 10u;
    uint packedNormal = matBuf.w[base + 0u];
    uint packedTextures = matBuf.w[base + 1u];
    uint packedColor = matBuf.w[base + 2u];
    float uvU = uintBitsToFloat(matBuf.w[base + 3u]);
    float uvV = uintBitsToFloat(matBuf.w[base + 4u]);
    uint packedOverlay = matBuf.w[base + 5u];
    uint packedGlintUV = matBuf.w[base + 6u];
    float albedoEmission = uintBitsToFloat(matBuf.w[base + 7u]);
    uint packedLight = matBuf.w[base + 8u];
    uint packedData = matBuf.w[base + 9u];

    vec3 camRelPos = transformPoint3x4(d.modelRow0, d.modelRow1, d.modelRow2, localPos);
    bool isHand = (d.flags & kEntityFlagHand) != 0u;
    mat4 vp = isHand ? frameUBO.handRasterViewProj : frameUBO.rasterViewProj;
    vec4 clip = vp * vec4(camRelPos, 1.0);
    if ((d.flags & kEntityFlagZOffsetForward) != 0u) {
        // Reverse-Z: proportional clip-Z boost moves decals/text ~0.05% toward the camera at all distances
        // while staying projective across w = 0; only clamp against the near plane when in front of the camera.
        clip.z *= 1.0005;
        if (clip.w > 0.0) {
            clip.z = min(clip.z, clip.w);
        }
    }
    gl_Position = clip;

    // 3. Reconstruct previous-frame camera-relative position when topology and transform history are valid.
    vec3 prevCamRelPos;
    if ((d.flags & kEntityFlagHasPrevGeo) != 0u && d.lastIndexAddr != 0ul && d.lastPosAddr != 0ul) {
        UintBuffer lastIdxBuf = UintBuffer(d.lastIndexAddr);
        uint lastVIdx = lastIdxBuf.w[k];
        PosWideBuffer lastPosBuf = PosWideBuffer(d.lastPosAddr);
        vec3 prevLocalPos = lastPosBuf.v[lastVIdx].xyz;
        prevCamRelPos = transformPoint3x4(d.prevModelRow0, d.prevModelRow1, d.prevModelRow2, prevLocalPos);
    } else {
        prevCamRelPos = camRelPos + frameUBO.cameraDelta.xyz;
    }

    vec3 localNormal = ((packedData & kUseNormBit) != 0u) ? decodeOctNormal(packedNormal) : vec3(0.0);
    vec3 worldNormal = (length(localNormal) > 1e-4)
                           ? transformNormalCofactor(d.modelRow0.xyz, d.modelRow1.xyz, d.modelRow2.xyz, localNormal)
                           : vec3(0.0);

    bool overridden = (packedData & kEmissionOverrideBit) != 0u;
    ivec2 overlayUV = overridden ? ivec2(int(packedOverlay & 255u), int((packedOverlay >> 16u) & 255u))
                                 : ivec2(int(packedOverlay << 16u) >> 16, int(packedOverlay) >> 16);

    uint alphaMode = (packedData >> kAlphaModeShift) & 0xFu;
    bool isWater = (packedData & kWaterSurfaceBit) != 0u;
    bool isGlassOrIce = (packedData & (kGlassSurfaceBit | kBlendSurfaceBit | kFrostSurfaceBit)) != 0u;
    bool isFoliage = (packedData & (kPlantSurfaceBit | kLeavesSurfaceBit | kThinSurfaceBit)) != 0u;

    uint matId;
    float roughness;
    if (isWater) {
        matId = 3u;
        roughness = 0.08;
    } else if (isGlassOrIce || alphaMode == kAlphaModeTransparent) {
        matId = 4u;
        roughness = 0.15;
    } else if (isFoliage || alphaMode == kAlphaModeCutout) {
        matId = 2u;
        roughness = 0.80;
    } else {
        matId = 1u;
        roughness = 0.72;
    }

    uint keepMask = kUseColorLayerBit | kUseTextureBit | kUseOverlayBit | kUseGlintBit | kFrostSurfaceBit |
                    (0xFu << kAlphaModeShift) | kWaterSurfaceBit | kGlassSurfaceBit | kPlantSurfaceBit |
                    kBlendSurfaceBit | kUnlitSurfaceBit | kThinSurfaceBit | kLavaSurfaceBit | kLeavesSurfaceBit |
                    kGlowLightSurfaceBit;
    uint packedFlags = packedData & keepMask;
    float emission = hybridDecodeVertexEmission(albedoEmission, packedData);

    outCamRelPos = camRelPos;
    outPrevCamRelPos = prevCamRelPos;
    outNormal = worldNormal;
    outUvAndGlint = vec4(uvU, uvV, unpackHalf2x16(packedGlintUV));
    outColor = unpackUnorm4x8(packedColor);
    outTexAndMat = uvec4(packedTextures & 0xFFFFu, packedTextures >> 16u, matId, packedFlags);
    outOverlayAndFlags = ivec4(overlayUV, int(d.flags), 0);
    outRoughEmissSky = vec3(roughness, emission, hybridDecodeVertexSkyLight(packedLight, packedData));
}
