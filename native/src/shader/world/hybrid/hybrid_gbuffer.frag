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
    float waterEffectStrength;
    uint pad1;
    uint pad2;
    vec4 wrappedCameraPos;
    vec4 currWind;
    vec4 prevWind;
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
layout(location = 9) in vec3 inPrevCamRelPos;
layout(location = 10) in vec2 inWindAndSky;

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
    // Align raster cutout alpha 1:1 with RT cutout by evaluating ALPHA_MODE_CUTOUT alpha at LOD 0.
    float alpha = useTexture ? ((alphaMode == ALPHA_MODE_CUTOUT)
                                    ? textureLod(uTextures[nonuniformEXT(inTextureId)], inUv, 0.0).a
                                    : texel.a)
                             : 1.0;
    if (useColor) {
        alpha *= inColor.a;
    }

    // Discard transparent cutouts matching util/alpha_mode.glsl.
    // Water, blended blocks (ice/slime/honey), translucent surfaces, and clear glass interiors (alpha < 0.9)
    // are shaded in the forward transparent pass (hybrid_transparent.frag); opaque glass frames stay here.
    bool isWaterOrBlend = (inPackedFlags & (HYBRID_SURF_WATER | HYBRID_SURF_BLEND)) != 0u;
    bool isGlass = (inPackedFlags & HYBRID_SURF_GLASS) != 0u;
    if (isWaterOrBlend) {
        discard;
    }
    if (isGlass) {
        if (alpha < 0.9) {
            discard;
        }
    } else if (alphaMode == ALPHA_MODE_TRANSPARENT) {
        if (alpha < 0.95) {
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

    // Use screen-space geometric normal for rotated/diagonal quads (crossed grass, flowers, ferns, dripstone,
    // amethyst, rails): Minecraft's BakedQuad.direction() is quantized to the 6 cardinal axes, so a 45-degree
    // plant quad's vertex normal disagrees with its true plane normal and flips sign discontinuously across the
    // camera's world X/Z axis planes when oriented toward viewDir. Keep exact vertex normal on axis-aligned faces.
    vec3 gn = cross(dp1, dp2);
    float gLen = length(gn);
    float dpLen = length(dp1) * length(dp2);
    float nLen = length(inNormal);
    vec3 N;
    if (gLen > 1e-10 && gLen > dpLen * 1e-3) {
        vec3 geoN = gn / gLen;
        if (nLen > 1e-4) {
            vec3 vertN = inNormal / nLen;
            N = (abs(dot(geoN, vertN)) > 0.985) ? vertN : geoN;
        } else {
            N = geoN;
        }
    } else if (nLen > 1e-4) {
        N = inNormal / nLen;
    } else {
        N = vec3(0.0, 1.0, 0.0);
    }
    vec3 viewDir = normalize(-inCamRelPos + vec3(0.0, 1e-6, 0.0));
    if (dot(N, viewDir) < 0.0) {
        N = -N;
    }
    // Gently lift double-sided crossed plant normals toward +Y so blades catch sunlight evenly from both sides.
    if ((inPackedFlags & HYBRID_SURF_PLANT) != 0u) {
        N = normalize(mix(N, vec3(0.0, 1.0, 0.0), 0.35));
    }

    HybridDecodedMaterial mat = hybridDecodeMaterial(
        linearRgb, alpha, texSpecular, texNormal, texRawMer, hasSpecularTex, hasNormalTex, hasRawMerTex, inEmission,
        inPackedFlags, inMaterialId, inRoughness, frameUBO.skyType, N, viewDir, dp1, dp2, duv1, duv2);

    vec2 dynMotion = vec2(0.0);
    uint extraFlags = 0u;
    if (inWindAndSky.x > 0.0) {
        extraFlags = HYBRID_MAT_FLAG_DYNAMIC_MOTION;
        if ((frameUBO.flags & 1u) == 0u || frameUBO.prevWind.w > 0.5) {
            // Wind discontinuity / reset: emit large outlier motion to reject stale temporal history.
            dynMotion = vec2(16384.0);
        } else {
            vec2 resolution = frameUBO.jitterAndScreen.zw;
            vec2 currSampleCenter = gl_FragCoord.xy + frameUBO.jitterAndScreen.xy;
            vec4 prevClip = frameUBO.prevRasterViewProj * vec4(inPrevCamRelPos, 1.0);
            if (prevClip.w > 1e-4) {
                vec2 prevPx = (prevClip.xy / prevClip.w * 0.5 + 0.5) * resolution;
                vec2 rawMotion = prevPx - currSampleCenter;
                // Compare against rigid-camera motion to reject extreme wind-jump outliers without rejecting fast pans.
                vec4 rigidClip = frameUBO.prevRasterViewProj * vec4(inCamRelPos + frameUBO.cameraDelta.xyz, 1.0);
                float windDeltaPx = 0.0;
                if (rigidClip.w > 1e-4) {
                    vec2 rigidPx = (rigidClip.xy / rigidClip.w * 0.5 + 0.5) * resolution;
                    windDeltaPx = distance(prevPx, rigidPx);
                }
                float maxDim = max(resolution.x, resolution.y);
                if (any(isnan(rawMotion)) || any(isinf(rawMotion)) || windDeltaPx > maxDim * 0.08) {
                    dynMotion = vec2(16384.0);
                } else {
                    dynMotion = clamp(rawMotion, vec2(-16384.0), vec2(16384.0));
                }
            } else {
                dynMotion = vec2(16384.0);
            }
        }
    }

    outAlbedoEmission = vec4(mat.albedo, hybridEncodeEmission(mat.emission));
    outNormalRoughness = vec4(mat.normal, mat.roughness);
    outMaterialId = hybridPackMaterialWord(mat.materialId, mat.metallic, inWindAndSky.y, extraFlags);
    outDynamicMotion = dynMotion;
}
