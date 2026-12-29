#version 460

layout(location = 0) in vec3 inWorldNormal;
layout(location = 1) in vec3 inBaseColor;
layout(location = 2) in float inRoughness;
layout(location = 3) flat in uint inMaterialId;

// G-buffer attachments matching Hybrid M1b contract:
// 0: albedo (R8G8B8A8_UNORM, linear baseColor + valid hit alpha = 1.0)
// 1: normalRoughness (R16G16B16A16_SFLOAT, world unit normal xyz + perceptual roughness w)
// 2: materialId (R32_UINT, 0 = sky, >= 1 = surface material)
layout(location = 0) out vec4 outAlbedo;
layout(location = 1) out vec4 outNormalRoughness;
layout(location = 2) out uint outMaterialId;

void main() {
    vec3 n = normalize(inWorldNormal);
    outAlbedo = vec4(clamp(inBaseColor, 0.0, 1.0), 1.0);
    outNormalRoughness = vec4(n, clamp(inRoughness, 0.02, 1.0));
    outMaterialId = inMaterialId;
}
