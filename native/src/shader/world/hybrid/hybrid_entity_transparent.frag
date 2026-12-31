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

layout(std140, set = 0, binding = 4) uniform WorldUniformBuffer {
    WorldUBO worldUBO;
};
layout(std140, set = 0, binding = 5) uniform SkyUniformBuffer {
    SkyUBO skyUBO;
};

layout(location = 0) in vec3 inCamRelPos;
layout(location = 1) in vec3 inPrevCamRelPos;
layout(location = 2) in vec3 inNormal;
layout(location = 3) in vec4 inUvAndGlint;
layout(location = 4) in vec4 inColor;
layout(location = 5) flat in uvec4 inTexAndMat;      // x=texId, y=glintTexId, z=matId, w=packedFlags
layout(location = 6) flat in ivec4 inOverlayAndFlags; // xy=overlayUV, z=entityFlags, w=0
layout(location = 7) in vec3 inRoughEmissSky; // x=roughness, y=emission, z=skyLight

layout(location = 0) out vec4 outAccum;
layout(location = 1) out vec4 outModulate;

const uint kEntityFlagSlimeShell = 1u << 4u;

void main() {
    uint flags = inTexAndMat.w;
    uint textureId = inTexAndMat.x;
    bool shell = (uint(inOverlayAndFlags.z) & kEntityFlagSlimeShell) != 0u;
    vec4 texel = vec4(1.0);
    if ((flags & HYBRID_SURF_USE_TEXTURE) != 0u && textureId < 4096u) {
        texel = texture(uTextures[nonuniformEXT(textureId)], inUvAndGlint.xy);
    }
    vec4 tint = (flags & HYBRID_SURF_USE_COLOR) != 0u ? inColor : vec4(1.0);
    float alpha = clamp(texel.a * tint.a, 0.0, 1.0);
    uint mode = (flags >> HYBRID_SURF_ALPHA_SHIFT) & 0xFu;
    if (!shell && mode == ALPHA_MODE_CUTOUT) {
        alpha = resolveSurfaceAlpha(alpha, mode);
    }
    if (alpha <= 0.0) discard;

    vec3 V = normalize(-inCamRelPos + vec3(0.0, 1e-6, 0.0));
    vec3 N = dot(inNormal, inNormal) > 1e-8 ? normalize(inNormal) : V;
    // Apply the shell once at its near face. Particle quads remain two-sided.
    if (shell && dot(N, V) <= 0.0) discard;
    if (dot(N, V) < 0.0) N = -N;

    vec3 albedo = srgbToLinear(texel.rgb) * srgbToLinear(tint.rgb);
    if ((flags & HYBRID_SURF_USE_OVERLAY) != 0u && frameUBO.overlayTextureID < 4096u) {
        ivec2 size = textureSize(uTextures[nonuniformEXT(frameUBO.overlayTextureID)], 0);
        if (all(greaterThan(size, ivec2(0)))) {
            ivec2 coord = clamp(inOverlayAndFlags.xy, ivec2(0), size - 1);
            albedo = mixOverlay(albedo, texelFetch(uTextures[nonuniformEXT(frameUBO.overlayTextureID)], coord, 0));
        }
    }

    float len = length(skyUBO.sunDirection);
    vec3 sunDir = len > 1e-6 ? skyUBO.sunDirection / len : vec3(0.0, 1.0, 0.0);
    float emitScale = worldUBO.emissionBrightness > 0.0 ? worldUBO.emissionBrightness / 0.12 : 1.0;
    float sky = inRoughEmissSky.z;
    vec3 lit = hybridShadeSurface(albedo, N, inRoughEmissSky.y, sunDir, vec3(pow(sky, 1.6)),
                                  skyUBO.baseColor, skyUBO.horizonColor, skyUBO.skyType, skyUBO.rainGradient,
                                  worldUBO.sunBrightness, worldUBO.moonBrightness, emitScale, sky);
    outAccum = vec4(hybridSanitizeRadiance(lit) * alpha, alpha);
    outModulate = vec4(vec3(1.0 - alpha), 0.0);
}
