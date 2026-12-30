#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

#define RADIANTE_NO_FLOAT64 1
#include "common/shared.hpp"
#include "util/alpha_mode.glsl"
#include "util/color_space.glsl"
#include "world/hybrid/common/hybrid_material.glsl"

layout(set = 0, binding = 0) uniform sampler2D uTextures[4096];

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
    uint pad0;
    uint pad1;
    uint pad2;
} frameUBO;

layout(std430, set = 0, binding = 3) readonly buffer TextureMappingBuffer {
    TextureMapping mapping;
} textureMapping;

layout(location = 0) in vec3 inCamRelPos;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in vec4 inColor;
layout(location = 4) flat in uint inTextureId;
layout(location = 5) flat in uint inMaterialId;
layout(location = 6) flat in uint inPackedFlags;
layout(location = 7) in float inRoughness;
layout(location = 8) in float inEmission;

// Internal Hybrid G-buffer attachments:
// 0: albedoEmission  (R8G8B8A8_UNORM, linear albedo rgb + sqrt-encoded emission [0..16] in a)
// 1: normalRoughness (R16G16B16A16_SFLOAT, world/cam-rel unit normal xyz + perceptual roughness w)
// 2: materialId      (R32_UINT, low 16 bits = material class, bits 16..17 = flags, bits 18..25 = metallic)
// 3: dynamicMotion   (R16G16_SFLOAT, masked off for static chunks via colorWriteMask = 0)
layout(location = 0) out vec4 outAlbedoEmission;
layout(location = 1) out vec4 outNormalRoughness;
layout(location = 2) out uint outMaterialId;
layout(location = 3) out vec2 outDynamicMotion;

void main() {
    uint alphaMode = (inPackedFlags >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;
    bool useTexture = (inPackedFlags & HYBRID_SURF_USE_TEXTURE) != 0u && inTextureId < 4096u;
    bool useColor = (inPackedFlags & HYBRID_SURF_USE_COLOR) != 0u;

    // Evaluate screen-space derivatives in uniform control flow before any discard or branching.
    vec3 dp1 = dFdx(inCamRelPos);
    vec3 dp2 = dFdy(inCamRelPos);
    vec2 duv1 = dFdx(inUv);
    vec2 duv2 = dFdy(inUv);

    vec4 texel = useTexture ? texture(uTextures[nonuniformEXT(inTextureId)], inUv) : vec4(1.0);
    float alpha = useTexture ? texel.a : 1.0;
    if (useColor) {
        alpha *= inColor.a;
    }

    // Discard transparent cutouts matching util/alpha_mode.glsl, and fully clear center texels of glass panes.
    if (alphaMode == ALPHA_MODE_TRANSPARENT) {
        if (alpha < 0.05) {
            discard;
        }
    } else if (alphaMode != ALPHA_MODE_OPAQUE) {
        if (resolveSurfaceAlpha(alpha, alphaMode) < 0.5) {
            discard;
        }
    }

    // Companion PBR & EmissionTiles lookup. Specular and raw MER are ALWAYS sampled at LOD 0 because
    // EmissionTiles.uploadSpecularAtlas builds max-filtered mips that would bloom dark frames/bars.
    TextureMapEntry maps = TextureMapEntry(-1, -1, 0, -1);
    if (useTexture) {
        maps = textureMapping.mapping.entries[inTextureId];
    }
    bool hasSpecularTex = useTexture && maps.specular >= 0 && maps.specular < 4096;
    bool hasNormalTex = useTexture && maps.normal >= 0 && maps.normal < 4096;
    bool hasRawMerTex = useTexture && maps.rawMer >= 0 && maps.rawMer < 4096;

    vec4 texSpecular = hasSpecularTex ? textureLod(uTextures[nonuniformEXT(maps.specular)], inUv, 0.0) : vec4(0.0);
    vec4 texRawMer = hasRawMerTex ? textureLod(uTextures[nonuniformEXT(maps.rawMer)], inUv, 0.0) : vec4(0.0);
    vec4 texNormal =
        hasNormalTex ? textureGrad(uTextures[nonuniformEXT(maps.normal)], inUv, duv1, duv2) : vec4(0.0);

    // Read emissive texels' albedo at full resolution (LOD 0) so distant glow cores do not blur into dark frames.
    if (useTexture && (inPackedFlags & HYBRID_SURF_UNLIT) == 0u &&
        hybridTexelIsEmissive(hasSpecularTex, texSpecular, hasRawMerTex, texRawMer)) {
        texel.rgb = textureLod(uTextures[nonuniformEXT(inTextureId)], inUv, 0.0).rgb;
    }

    vec3 linearRgb = useTexture ? srgbToLinear(texel.rgb) : vec3(1.0);
    if (useColor) {
        linearRgb *= srgbToLinear(inColor.rgb);
    }

    // Use decoded vertex normal when present; fall back to screen-space geometric normal for normal-less quads.
    float nLen = length(inNormal);
    vec3 N;
    if (nLen > 1e-4) {
        N = inNormal / nLen;
        if (!gl_FrontFacing && dot(N, -inCamRelPos) < 0.0) {
            N = -N;
        }
    } else {
        vec3 gn = cross(dp1, dp2);
        float gLen = length(gn);
        N = (gLen > 1e-8) ? (gn / gLen) : vec3(0.0, 1.0, 0.0);
    }
    vec3 viewDir = normalize(-inCamRelPos + vec3(0.0, 1e-6, 0.0));
    if (dot(N, viewDir) < 0.0) {
        N = -N;
    }

    HybridDecodedMaterial mat = hybridDecodeMaterial(
        linearRgb, alpha, texSpecular, texNormal, texRawMer, hasSpecularTex, hasNormalTex, hasRawMerTex, inEmission,
        inPackedFlags, inMaterialId, inRoughness, frameUBO.skyType, N, viewDir, dp1, dp2, duv1, duv2);

    outAlbedoEmission = vec4(mat.albedo, hybridEncodeEmission(mat.emission));
    outNormalRoughness = vec4(mat.normal, mat.roughness);
    outMaterialId = hybridPackMaterialWord(mat.materialId, mat.metallic, 0u);
    outDynamicMotion = vec2(0.0);
}
