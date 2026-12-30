#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

#define RADIANTE_NO_FLOAT64 1
#include "common/shared.hpp"
#include "util/alpha_mode.glsl"
#include "util/color_space.glsl"
#include "util/text_mode.glsl"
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
layout(location = 1) in vec3 inPrevCamRelPos;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec4 inUvAndGlint;
layout(location = 4) in vec4 inColor;
layout(location = 5) flat in uvec4 inTexAndMat;      // x=texId, y=glintTexId, z=matId, w=packedFlags
layout(location = 6) flat in ivec4 inOverlayAndFlags; // xy=overlayUV, z=entityFlags, w=0
layout(location = 7) in vec3 inRoughEmissSky; // x=roughness, y=emission, z=skyLight

layout(location = 0) out vec4 outAlbedoEmission;
layout(location = 1) out vec4 outNormalRoughness;
layout(location = 2) out uint outMaterialId;
layout(location = 3) out vec2 outDynamicMotion;

const uint kEntityFlagHand = 1u << 0u;
const uint kEntityFlagHasPrevGeo = 1u << 1u;
const uint kEntityFlagIsText = 1u << 2u;

vec2 clampSafeMotion(vec2 m) {
    if (any(isnan(m)) || any(isinf(m))) {
        return vec2(0.0);
    }
    return clamp(m, vec2(-16384.0), vec2(16384.0));
}

void main() {
    uint textureId = inTexAndMat.x;
    uint glintTextureId = inTexAndMat.y;
    uint baseMatId = inTexAndMat.z;
    uint packedFlags = inTexAndMat.w;
    uint entityFlags = uint(inOverlayAndFlags.z);
    uint alphaMode = (packedFlags >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;

    bool useTexture = (packedFlags & HYBRID_SURF_USE_TEXTURE) != 0u && textureId < 4096u;
    bool useColor = (packedFlags & HYBRID_SURF_USE_COLOR) != 0u;
    bool isHand = (entityFlags & kEntityFlagHand) != 0u;
    bool hasPrevGeo = (entityFlags & kEntityFlagHasPrevGeo) != 0u;
    bool isText = (entityFlags & kEntityFlagIsText) != 0u;

    // Evaluate screen-space derivatives in uniform control flow before discard or branching.
    vec3 dp1 = dFdx(inCamRelPos);
    vec3 dp2 = dFdy(inCamRelPos);
    vec2 duv1 = dFdx(inUvAndGlint.xy);
    vec2 duv2 = dFdy(inUvAndGlint.xy);

    vec4 texel = useTexture ? texture(uTextures[nonuniformEXT(textureId)], inUvAndGlint.xy) : vec4(1.0);
    vec3 linearRgb = vec3(1.0);
    float alpha = useTexture ? texel.a : 1.0;
    float vertexEmission = max(inRoughEmissSky.y, 0.0);

    bool hasSpecularTex = false;
    bool hasNormalTex = false;
    bool hasRawMerTex = false;
    vec4 texSpecular = vec4(0.0);
    vec4 texNormal = vec4(0.0);
    vec4 texRawMer = vec4(0.0);

    if (isText) {
        vec4 resolved = resolveTextTextureColor(texel, useTexture, alphaMode);
        float colorAlpha = useColor ? inColor.a : 1.0;
        float coverage = resolveTextCoverage(texel, useTexture, colorAlpha, alphaMode);
        if (coverage < 0.15) {
            discard;
        }
        linearRgb = srgbToLinear(resolved.rgb);
        if (useColor) {
            linearRgb *= srgbToLinear(inColor.rgb);
        }
        alpha = coverage;
    } else {
        if (useColor) {
            alpha *= inColor.a;
        }

        if (alphaMode == ALPHA_MODE_ADDITIVE) {
            vec3 addRgb = useTexture ? srgbToLinear(texel.rgb) : vec3(1.0);
            if (useColor) {
                addRgb *= srgbToLinear(inColor.rgb);
            }
            float peak = max(addRgb.r, max(addRgb.g, addRgb.b));
            if (peak < 0.02 || alpha < 0.05) {
                discard;
            }
            if (vertexEmission <= 0.0) {
                vertexEmission = 1.5;
            }
        } else if (alphaMode == ALPHA_MODE_DECAL) {
            if (decalAlpha(alpha, texel.rgb) < 0.05) {
                discard;
            }
        } else if (alphaMode == ALPHA_MODE_TRANSPARENT || alphaMode == ALPHA_MODE_STOCHASTIC) {
            if (alpha < CUTOUT_ALPHA_THRESHOLD) {
                discard;
            }
        } else if (alphaMode != ALPHA_MODE_OPAQUE) {
            if (resolveSurfaceAlpha(alpha, alphaMode) < 0.5) {
                discard;
            }
        }

        // Companion PBR & EmissionTiles lookup (LOD 0 for specular/rawMer to prevent mip-bloomed frames).
        if (useTexture) {
            TextureMapEntry maps = textureMapping.mapping.entries[textureId];
            hasSpecularTex = maps.specular >= 0 && maps.specular < 4096;
            hasNormalTex = maps.normal >= 0 && maps.normal < 4096;
            hasRawMerTex = maps.rawMer >= 0 && maps.rawMer < 4096;
            if (hasSpecularTex) {
                texSpecular = textureLod(uTextures[nonuniformEXT(maps.specular)], inUvAndGlint.xy, 0.0);
            }
            if (hasRawMerTex) {
                texRawMer = textureLod(uTextures[nonuniformEXT(maps.rawMer)], inUvAndGlint.xy, 0.0);
            }
            if (hasNormalTex) {
                texNormal = textureGrad(uTextures[nonuniformEXT(maps.normal)], inUvAndGlint.xy, duv1, duv2);
            }
            if ((packedFlags & HYBRID_SURF_UNLIT) == 0u &&
                hybridTexelIsEmissive(hasSpecularTex, texSpecular, hasRawMerTex, texRawMer)) {
                texel.rgb = textureLod(uTextures[nonuniformEXT(textureId)], inUvAndGlint.xy, 0.0).rgb;
            }
            linearRgb = srgbToLinear(texel.rgb);
        }
        if (useColor) {
            linearRgb *= srgbToLinear(inColor.rgb);
        }

        // Mob hurt red flash and creeper white flash overlay (WorldUBO.overlayTextureID).
        if ((packedFlags & HYBRID_SURF_USE_OVERLAY) != 0u && frameUBO.overlayTextureID < 4096u) {
            ivec2 ovSize = textureSize(uTextures[nonuniformEXT(frameUBO.overlayTextureID)], 0);
            if (ovSize.x > 0 && ovSize.y > 0) {
                ivec2 ovCoord = clamp(inOverlayAndFlags.xy, ivec2(0), ovSize - ivec2(1));
                vec4 overlay = texelFetch(uTextures[nonuniformEXT(frameUBO.overlayTextureID)], ovCoord, 0);
                linearRgb = mixOverlay(linearRgb, overlay);
            }
        }

        // Enchantment glint sheen (matches util/vertex.glsl GLINT_STRENGTH = 0.3).
        if ((packedFlags & HYBRID_SURF_USE_GLINT) != 0u && glintTextureId < 4096u) {
            vec2 glintUv = (frameUBO.textureMat * vec4(inUvAndGlint.zw, 0.0, 1.0)).xy;
            vec3 glint = texture(uTextures[nonuniformEXT(glintTextureId)], glintUv).rgb;
            linearRgb += glint * glint * 0.3;
        }
    }

    // Use transformed vertex normal when present; fall back to screen-space geometric normal.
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
        linearRgb, alpha, texSpecular, texNormal, texRawMer, hasSpecularTex, hasNormalTex, hasRawMerTex,
        vertexEmission, packedFlags, baseMatId, inRoughEmissSky.x, frameUBO.skyType, N, viewDir, dp1, dp2, duv1, duv2);

    // Compute exact per-pixel dynamic motion vector (prevPx - currSampleCenter) in rendering pixels.
    vec2 motion = vec2(0.0);
    if ((frameUBO.flags & 1u) != 0u) {
        vec2 resolution = frameUBO.jitterAndScreen.zw;
        vec2 currSampleCenter = gl_FragCoord.xy + frameUBO.jitterAndScreen.xy;
        if (isHand) {
            // Camera-fixed baseline in unbobbed camera space (matches upstream phone/motion.comp).
            vec3 fixedPrevPos = mat3(frameUBO.handCamFixedRot) * inCamRelPos;
            vec4 fixedClip = frameUBO.prevHandRasterViewProj * vec4(fixedPrevPos, 1.0);
            vec2 fixedPx = (abs(fixedClip.w) > 1e-6)
                               ? ((fixedClip.xy / fixedClip.w * 0.5 + 0.5) * resolution)
                               : currSampleCenter;
            vec2 chosenPx = fixedPx;
            if (hasPrevGeo) {
                vec4 realClip = frameUBO.prevHandRasterViewProj * vec4(inPrevCamRelPos, 1.0);
                if (abs(realClip.w) > 1e-6) {
                    vec2 realPx = (realClip.xy / realClip.w * 0.5 + 0.5) * resolution;
                    float moved = distance(realPx, fixedPx);
                    float maxDim = max(resolution.x, resolution.y);
                    // Follow true swing motion above idle vertex jitter while rejecting item-swap jumps.
                    if (moved > max(3.0, maxDim * 0.004) && moved < maxDim * 0.15) {
                        chosenPx = realPx;
                    }
                }
            }
            motion = clampSafeMotion(chosenPx - currSampleCenter);
        } else {
            vec4 prevClip = frameUBO.prevRasterViewProj * vec4(inPrevCamRelPos, 1.0);
            if (abs(prevClip.w) > 1e-6) {
                vec2 prevPx = (prevClip.xy / prevClip.w * 0.5 + 0.5) * resolution;
                motion = clampSafeMotion(prevPx - currSampleCenter);
            }
        }
    }

    uint extraFlags = HYBRID_MAT_FLAG_DYNAMIC_MOTION | (isHand ? HYBRID_MAT_FLAG_HAND : 0u);
    outAlbedoEmission = vec4(mat.albedo, hybridEncodeEmission(mat.emission));
    outNormalRoughness = vec4(mat.normal, mat.roughness);
    outMaterialId = hybridPackMaterialWord(mat.materialId, mat.metallic, inRoughEmissSky.z, extraFlags);
    outDynamicMotion = motion;
}
