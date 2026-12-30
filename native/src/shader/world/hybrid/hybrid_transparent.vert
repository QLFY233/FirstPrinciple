#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "world/hybrid/common/hybrid_material.glsl"

// Forward transparent pass vertex shader (water, clear/stained/tinted glass, ice, slime, honey, portals).
// Pulls chunk vertices zero-copy via BDA; hardware-clips non-transparent cutout triangles with zero fragment cost.

layout(std430, buffer_reference, buffer_reference_align = 4) readonly buffer UintBuffer {
    uint w[];
};

layout(std430, buffer_reference, buffer_reference_align = 8) readonly buffer PosWideBuffer {
    vec4 v[];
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

layout(push_constant) uniform HybridDrawPushConstants {
    uint64_t indexAddr;
    uint64_t posAddr;
    uint64_t matAddr;
    uint flags;
    uint sectionSlot;
    vec4 sectionOffsetCamRel;
} pc;

layout(location = 0) out vec3 outCamRelPos;
layout(location = 1) out vec3 outWrappedPos;
layout(location = 2) out vec3 outNormal;
layout(location = 3) out vec2 outUv;
layout(location = 4) out vec4 outColor;
layout(location = 5) flat out uint outTextureId;
layout(location = 6) flat out uint outPackedFlags;
layout(location = 7) out float outEmission;

const uint kDrawFlagShortIndices = 1u << 0u;
const uint kDrawFlagWidePos = 1u << 1u;
const uint kDrawFlagCompactMat = 1u << 2u;

const uint kAlphaModeTransparent = 2u;
const uint kPaneSurfaceBit = 1u << 22u;
const uint kPaneCapUpBit = 1u << 23u;
const uint kPaneCapDownBit = 1u << 24u;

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

void main() {
    uint k = uint(gl_VertexIndex);

    UintBuffer idxBuf = UintBuffer(pc.indexAddr);
    uint vIdx;
    if ((pc.flags & kDrawFlagShortIndices) != 0u) {
        vIdx = (idxBuf.w[k >> 1u] >> ((k & 1u) * 16u)) & 0xFFFFu;
    } else {
        vIdx = idxBuf.w[k];
    }

    UintBuffer matBuf = UintBuffer(pc.matAddr);
    uint packedNormal;
    uint packedTextures;
    uint packedColor;
    float uvU;
    float uvV;
    float albedoEmission;
    uint packedData;

    if ((pc.flags & kDrawFlagCompactMat) != 0u) {
        packedTextures = matBuf.w[0];
        albedoEmission = uintBitsToFloat(matBuf.w[3]);
        packedData = matBuf.w[4];
        uint base = 5u + vIdx * 5u;
        packedNormal = matBuf.w[base + 0u];
        packedColor = matBuf.w[base + 1u];
        uvU = uintBitsToFloat(matBuf.w[base + 2u]);
        uvV = uintBitsToFloat(matBuf.w[base + 3u]);
    } else {
        uint base = vIdx * 10u;
        packedNormal = matBuf.w[base + 0u];
        packedTextures = matBuf.w[base + 1u];
        packedColor = matBuf.w[base + 2u];
        uvU = uintBitsToFloat(matBuf.w[base + 3u]);
        uvV = uintBitsToFloat(matBuf.w[base + 4u]);
        albedoEmission = uintBitsToFloat(matBuf.w[base + 7u]);
        packedData = matBuf.w[base + 9u];
    }

    uint alphaMode = (packedData >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;
    bool isTransparentSurface =
        ((packedData & (HYBRID_SURF_WATER | HYBRID_SURF_GLASS | HYBRID_SURF_BLEND)) != 0u) ||
        (alphaMode == kAlphaModeTransparent);

    // Hardware-clip non-transparent cutout geometry (leaves, grass, iron bars, fences) at zero fragment cost.
    if (!isTransparentSurface) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        outCamRelPos = vec3(0.0);
        outWrappedPos = vec3(0.0);
        outNormal = vec3(0.0, 1.0, 0.0);
        outUv = vec2(0.0);
        outColor = vec4(1.0);
        outTextureId = 0u;
        outPackedFlags = 0u;
        outEmission = 0.0;
        return;
    }

    vec3 localPos;
    if ((pc.flags & kDrawFlagWidePos) != 0u) {
        PosWideBuffer posBuf = PosWideBuffer(pc.posAddr);
        localPos = posBuf.v[vIdx].xyz;
    } else {
        UintBuffer posBuf = UintBuffer(pc.posAddr);
        vec2 xy = unpackHalf2x16(posBuf.w[vIdx * 2u]);
        vec2 zw = unpackHalf2x16(posBuf.w[vIdx * 2u + 1u]);
        localPos = vec3(xy.x, xy.y, zw.x);
    }

    vec3 decodedNormal = ((packedData & HYBRID_SURF_USE_NORM) != 0u) ? decodeOctNormal(packedNormal) : vec3(0.0);
    vec3 camRelPos = localPos + pc.sectionOffsetCamRel.xyz;
    // Restore FluidRenderer's 0.001-block inward inset on non-top water faces in full FP32 after unpacking FP16
    // chunk positions (whose ULP >= 0.00195 for coords >= 2 rounds 0.001 back onto the integer block boundary),
    // preventing coplanar Z-fighting against adjacent non-full blocks (farmland, dirt path, slabs) and waterlogged blocks.
    if ((packedData & HYBRID_SURF_WATER) != 0u && decodedNormal.y < 0.5 && length(decodedNormal) > 0.5) {
        camRelPos -= decodedNormal * 0.0015;
    }
    gl_Position = frameUBO.rasterViewProj * vec4(camRelPos, 1.0);

    vec3 wrappedPos = frameUBO.wrappedCameraPos.xyz + camRelPos;
    wrappedPos.xz -= floor(wrappedPos.xz / 4096.0) * 4096.0;

    outCamRelPos = camRelPos;
    outWrappedPos = wrappedPos;
    outNormal = decodedNormal;
    outUv = vec2(uvU, uvV);
    outColor = unpackUnorm4x8(packedColor);
    outTextureId = packedTextures & 0xFFFFu;

    uint keepMask = HYBRID_SURF_USE_COLOR | HYBRID_SURF_USE_TEXTURE | HYBRID_SURF_FROST |
                    (0xFu << HYBRID_SURF_ALPHA_SHIFT) | HYBRID_SURF_WATER | HYBRID_SURF_GLASS |
                    kPaneSurfaceBit | kPaneCapUpBit | kPaneCapDownBit | HYBRID_SURF_BLEND | HYBRID_SURF_UNLIT |
                    HYBRID_SURF_LAVA | HYBRID_SURF_GLOW_LIGHT;
    outPackedFlags = packedData & keepMask;
    outEmission = hybridDecodeVertexEmission(albedoEmission, packedData);
}
