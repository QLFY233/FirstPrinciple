#version 460
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform sampler2D uTextures[64];

layout(location = 0) in vec3 inNormal;
layout(location = 1) in vec2 inUv;
layout(location = 2) in vec4 inColor;
layout(location = 3) flat in uint inTextureId;
layout(location = 4) flat in uint inMaterialId;
layout(location = 5) flat in uint inPackedFlags;
layout(location = 6) in float inRoughness;
layout(location = 7) in float inEmission;

// G-buffer attachments matching Hybrid M1c contract:
// 0: albedo (R8G8B8A8_UNORM, linear albedo rgb + normalized emission [0..16] in a)
// 1: normalRoughness (R16G16B16A16_SFLOAT, world/cam-rel unit normal xyz + perceptual roughness w)
// 2: materialId (R32_UINT, 0 = sky, >= 1 = valid surface material)
layout(location = 0) out vec4 outAlbedo;
layout(location = 1) out vec4 outNormalRoughness;
layout(location = 2) out uint outMaterialId;

const uint kFlagUseColorLayer = 1u;
const uint kFlagUseTexture = 2u;
const uint kFlagAlphaCutout = 0x100u;
const uint kInvalidTextureId = 0xFFFFFFFFu;
const float kMaxEncodedEmission = 16.0;

void main() {
    vec4 surface = vec4(1.0);

    if ((inPackedFlags & kFlagUseTexture) != 0u &&
        inTextureId != kInvalidTextureId &&
        inTextureId < 64u) {
        vec4 texel = texture(uTextures[nonuniformEXT(inTextureId)], inUv);
        if ((inPackedFlags & kFlagAlphaCutout) != 0u && texel.a < 0.5) {
            discard;
        }
        surface = texel;
    }

    if ((inPackedFlags & kFlagUseColorLayer) != 0u) {
        surface.rgb *= inColor.rgb;
        surface.a *= inColor.a;
        if ((inPackedFlags & kFlagAlphaCutout) != 0u && surface.a < 0.5) {
            discard;
        }
    }

    float nLen = length(inNormal);
    vec3 N = (nLen > 1e-6) ? (inNormal / nLen) : vec3(0.0, 1.0, 0.0);
    if (!gl_FrontFacing) {
        N = -N;
    }

    float emissionEnc = clamp(max(inEmission, 0.0) / kMaxEncodedEmission, 0.0, 1.0);
    outAlbedo = vec4(clamp(surface.rgb, 0.0, 1.0), emissionEnc);
    outNormalRoughness = vec4(N, clamp(inRoughness, 0.02, 1.0));
    outMaterialId = max(inMaterialId, 1u);
}
