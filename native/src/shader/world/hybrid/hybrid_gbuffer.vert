#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "util/wind.glsl"
#include "world/hybrid/common/hybrid_material.glsl"

// Zero-copy BDA vertex pulling directly from Radiante's Chunk1::geometryBuffer.
// Uses pure std430 buffer references (no scalarBlockLayout requirement) matching chunk_geometry.cpp & util/vertex.glsl.

layout(std430, buffer_reference, buffer_reference_align = 4) readonly buffer UintBuffer {
    uint w[];
};

layout(std430, buffer_reference, buffer_reference_align = 8) readonly buffer PosWideBuffer {
    vec4 v[]; // xyz = local section position, w = wind code
};

layout(std140, set = 0, binding = 1) uniform HybridFrameUBO {
    mat4 rasterViewProj;         // Vulkan reverse-Z [1, 0] world view-projection (jittered when use_jitter == true)
    mat4 rasterView;             // undoRadianteViewFlip(cameraEffectedViewMat)
    mat4 prevRasterViewProj;     // unjittered previous-frame reverse-Z world view-projection
    mat4 handRasterViewProj;     // jittered reverse-Z first-person hand view-projection (with handFovScale)
    mat4 prevHandRasterViewProj; // unjittered previous-frame reverse-Z hand view-projection
    mat4 handCamFixedRot;        // transpose(mat3(lastCameraView)) * mat3(currCameraView)
    mat4 textureMat;             // WorldUBO.textureMat for enchantment glint UV animation
    vec4 cameraDelta;            // xyz = currCameraPos - prevCameraPos, w = 0
    vec4 jitterAndScreen;        // xy = applied jitter in pixels, zw = width, height
    uint width;
    uint height;
    uint flags;                  // bit0 = hasPrevCamera
    uint overlayTextureID;       // WorldUBO.overlayTextureID (mob hurt/creeper overlay)
    uint skyType;                // 0 = Nether, 1 = Overworld, 2 = End
    float waterEffectStrength;
    uint pad1;
    uint pad2;
    vec4 wrappedCameraPos;       // xyz = floorMod(cameraPos, 4096), w = 0
    vec4 currWind;               // x = windTime, y = windStrength, z = windWeather, w = 0
    vec4 prevWind;               // x = prevTime, y = prevStrength, z = prevWeather, w = historyInvalid
} frameUBO;

layout(push_constant) uniform HybridDrawPushConstants {
    uint64_t indexAddr;       // raw untagged device address of index region
    uint64_t posAddr;         // raw untagged device address of position region
    uint64_t matAddr;         // raw untagged device address of material region
    uint flags;               // bit0=shortIndices, bit1=widePos, bit2=compactMat, bits8..15=geometryType
    uint sectionSlot;         // chunk slot id (reserved for debugging)
    vec4 sectionOffsetCamRel; // xyz = vec3(double(chunk.x) - cameraPos.x, ...), w = 0
} pc;

layout(location = 0) out vec3 outCamRelPos;
layout(location = 1) out vec3 outNormal;
layout(location = 2) out vec2 outUv;
layout(location = 3) out vec4 outColor;
layout(location = 4) flat out uint outTextureId;
layout(location = 5) flat out uint outMaterialId;
layout(location = 6) flat out uint outPackedFlags;
layout(location = 7) out float outRoughness;
layout(location = 8) out float outEmission;
layout(location = 9) out vec3 outPrevCamRelPos;
layout(location = 10) out vec2 outWindAndSky; // x = windWeight, y = vertex skyLight [0..1]

// Bit definitions matching native/src/shader/util/vertex.glsl & gpu::Vertex::*
const uint kUseColorLayerBit = 1u << 0u;
const uint kUseTextureBit = 1u << 1u;
const uint kUseNormBit = 1u << 4u;
const uint kFrostSurfaceBit = 1u << 6u;
const uint kAlphaModeShift = 8u;
const uint kWaterSurfaceBit = 1u << 17u;
const uint kGlassSurfaceBit = 1u << 20u;
const uint kPlantSurfaceBit = 1u << 21u;
const uint kBlendSurfaceBit = 1u << 25u;
const uint kUnlitSurfaceBit = 1u << 26u;
const uint kThinSurfaceBit = 1u << 27u;
const uint kLavaSurfaceBit = 1u << 28u;
const uint kLeavesSurfaceBit = 1u << 30u;
const uint kGlowLightSurfaceBit = 1u << 31u;

const uint kDrawFlagShortIndices = 1u << 0u;
const uint kDrawFlagWidePos = 1u << 1u;
const uint kDrawFlagCompactMat = 1u << 2u;
const uint kDrawFlagWindy = 1u << 3u;

const uint kAlphaModeCutout = 1u;
const uint kAlphaModeTransparent = 2u;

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

    // 1. Pull vertex index (uint16 packed in uint32 words when shortIndices is set, else uint32).
    UintBuffer idxBuf = UintBuffer(pc.indexAddr);
    uint vIdx;
    if ((pc.flags & kDrawFlagShortIndices) != 0u) {
        vIdx = (idxBuf.w[k >> 1u] >> ((k & 1u) * 16u)) & 0xFFFFu;
    } else {
        vIdx = idxBuf.w[k];
    }

    // 2. Pull local section position (float3+wind when widePos is set, else 4 x half packed in 2 uint32 words).
    vec3 localPos;
    float windCode = 0.0;
    if ((pc.flags & kDrawFlagWidePos) != 0u) {
        PosWideBuffer posBuf = PosWideBuffer(pc.posAddr);
        vec4 p = posBuf.v[vIdx];
        localPos = p.xyz;
        windCode = p.w;
    } else {
        UintBuffer posBuf = UintBuffer(pc.posAddr);
        vec2 xy = unpackHalf2x16(posBuf.w[vIdx * 2u]);
        vec2 zw = unpackHalf2x16(posBuf.w[vIdx * 2u + 1u]);
        localPos = vec3(xy.x, xy.y, zw.x);
    }

    // 3. Pull packed material fields (5-word shared header + 5 words/vert when compact, else 10 words/vert).
    UintBuffer matBuf = UintBuffer(pc.matAddr);
    uint packedNormal;
    uint packedTextures;
    uint packedColor;
    float uvU;
    float uvV;
    float albedoEmission;
    uint packedLight;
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
        packedLight = matBuf.w[base + 4u];
    } else {
        uint base = vIdx * 10u;
        packedNormal = matBuf.w[base + 0u];
        packedTextures = matBuf.w[base + 1u];
        packedColor = matBuf.w[base + 2u];
        uvU = uintBitsToFloat(matBuf.w[base + 3u]);
        uvV = uintBitsToFloat(matBuf.w[base + 4u]);
        albedoEmission = uintBitsToFloat(matBuf.w[base + 7u]);
        packedLight = matBuf.w[base + 8u];
        packedData = matBuf.w[base + 9u];
    }

    vec3 camRelPos = localPos + pc.sectionOffsetCamRel.xyz;
    gl_Position = frameUBO.rasterViewProj * vec4(camRelPos, 1.0);

    // Reconstruct previous-frame camera-relative position for swaying foliage using exact 2-step wind_motion.glsl.
    vec3 prevCamRelPos = camRelPos + frameUBO.cameraDelta.xyz;
    float windFlag = 0.0;
    if ((pc.flags & kDrawFlagWindy) != 0u && windCode > 0.0 &&
        (frameUBO.currWind.y > 0.0 || frameUBO.prevWind.y > 0.0)) {
        windFlag = 1.0;
        vec3 wrappedP = frameUBO.wrappedCameraPos.xyz + camRelPos;
        wrappedP.xz -= floor(wrappedP.xz / WIND_PERIOD) * WIND_PERIOD;
        vec3 nowOff = windOffset(wrappedP, windCode, frameUBO.currWind.x, frameUBO.currWind.y, frameUBO.currWind.z) *
                      windFadeAt(camRelPos, wrappedP, windCode);
        vec3 restWrapped = wrappedP - nowOff;
        restWrapped.xz -= floor(restWrapped.xz / WIND_PERIOD) * WIND_PERIOD;
        vec3 restCamRel = camRelPos - nowOff;
        nowOff = windOffset(restWrapped, windCode, frameUBO.currWind.x, frameUBO.currWind.y, frameUBO.currWind.z) *
                 windFadeAt(restCamRel, restWrapped, windCode);
        vec3 restFromPrevCam = restCamRel + frameUBO.cameraDelta.xyz;
        vec3 prevOff =
            windOffset(restWrapped, windCode, frameUBO.prevWind.x, frameUBO.prevWind.y, frameUBO.prevWind.z) *
            windFadeAt(restFromPrevCam, restWrapped, windCode);
        prevCamRelPos = camRelPos + frameUBO.cameraDelta.xyz - (nowOff - prevOff);
    }

    outCamRelPos = camRelPos;
    outPrevCamRelPos = prevCamRelPos;
    outWindAndSky = vec2(windFlag, hybridDecodeVertexSkyLight(packedLight, packedData));
    outNormal = ((packedData & kUseNormBit) != 0u) ? decodeOctNormal(packedNormal) : vec3(0.0);
    outUv = vec2(uvU, uvV);
    outColor = unpackUnorm4x8(packedColor);
    outTextureId = packedTextures & 0xFFFFu;

    uint alphaMode = (packedData >> kAlphaModeShift) & 0xFu;
    bool isWater = (packedData & kWaterSurfaceBit) != 0u;
    bool isGlassOrIce = (packedData & (kGlassSurfaceBit | kBlendSurfaceBit | kFrostSurfaceBit)) != 0u;
    bool isFoliage = (packedData & (kPlantSurfaceBit | kLeavesSurfaceBit | kThinSurfaceBit)) != 0u;

    // Assign base non-emissive material class & conservative default roughness; per-texel emission
    // promotes materialId to 5u dynamically in hybrid_gbuffer.frag via hybridDecodeMaterial().
    if (isWater) {
        outMaterialId = 3u;
        outRoughness = 0.08;
    } else if (isGlassOrIce || alphaMode == kAlphaModeTransparent) {
        outMaterialId = 4u;
        outRoughness = 0.15;
    } else if (isFoliage || alphaMode == kAlphaModeCutout) {
        outMaterialId = 2u;
        outRoughness = 0.80;
    } else {
        outMaterialId = 1u;
        outRoughness = 0.85;
    }

    // Forward texture/color flags, alphaMode, and surface classification bits to fragment shader.
    uint keepMask = kUseColorLayerBit | kUseTextureBit | kFrostSurfaceBit | (0xFu << kAlphaModeShift) |
                    kWaterSurfaceBit | kGlassSurfaceBit | kPlantSurfaceBit | kBlendSurfaceBit | kUnlitSurfaceBit |
                    kThinSurfaceBit | kLavaSurfaceBit | kLeavesSurfaceBit | kGlowLightSurfaceBit;
    outPackedFlags = packedData & keepMask;
    outEmission = hybridDecodeVertexEmission(albedoEmission, packedData);
}
