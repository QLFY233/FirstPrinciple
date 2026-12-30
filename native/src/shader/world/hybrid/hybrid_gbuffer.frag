#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

#include "util/alpha_mode.glsl"
#include "util/color_space.glsl"
#include "world/hybrid/common/hybrid_lighting.glsl"

layout(set = 0, binding = 0) uniform sampler2D uTextures[4096];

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
// 0: albedoEmission  (R8G8B8A8_UNORM, linear albedo rgb + encoded emission [0..16] in a)
// 1: normalRoughness (R16G16B16A16_SFLOAT, world/cam-rel unit normal xyz + perceptual roughness w)
// 2: materialId      (R32_UINT, low 16 bits = material class 0..N, high bits = dynamic/hand flags)
// 3: dynamicMotion   (R16G16_SFLOAT, masked off for chunks via colorWriteMask = 0)
layout(location = 0) out vec4 outAlbedoEmission;
layout(location = 1) out vec4 outNormalRoughness;
layout(location = 2) out uint outMaterialId;
layout(location = 3) out vec2 outDynamicMotion;

const uint kUseColorLayerBit = 1u << 0u;
const uint kUseTextureBit = 1u << 1u;
const uint kAlphaModeShift = 8u;

void main() {
    uint alphaMode = (inPackedFlags >> kAlphaModeShift) & 0xFu;
    vec3 linearRgb = vec3(1.0);
    float alpha = 1.0;

    if ((inPackedFlags & kUseTextureBit) != 0u && inTextureId < 4096u) {
        vec4 texel = texture(uTextures[nonuniformEXT(inTextureId)], inUv);
        linearRgb = srgbToLinear(texel.rgb);
        alpha = texel.a;
    }

    if ((inPackedFlags & kUseColorLayerBit) != 0u) {
        linearRgb *= srgbToLinear(inColor.rgb);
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

    // Use decoded vertex normal when present; fall back to screen-space geometric normal for normal-less quads.
    float nLen = length(inNormal);
    vec3 N;
    if (nLen > 1e-4) {
        N = inNormal / nLen;
        if (!gl_FrontFacing && dot(N, -inCamRelPos) < 0.0) {
            N = -N;
        }
    } else {
        vec3 gn = cross(dFdx(inCamRelPos), dFdy(inCamRelPos));
        float gLen = length(gn);
        N = (gLen > 1e-8) ? (gn / gLen) : vec3(0.0, 1.0, 0.0);
    }
    // Always orient shading normal toward the camera (origin in camera-relative space) for double-sided foliage.
    if (dot(N, -inCamRelPos) < 0.0) {
        N = -N;
    }

    float emissionEnc = clamp(max(inEmission, 0.0) / HYBRID_MAX_ENCODED_EMISSION, 0.0, 1.0);
    outAlbedoEmission = vec4(clamp(linearRgb, 0.0, 1.0), emissionEnc);
    outNormalRoughness = vec4(N, clamp(inRoughness, 0.02, 1.0));
    outMaterialId = max(inMaterialId, 1u);
    outDynamicMotion = vec2(0.0);
}
