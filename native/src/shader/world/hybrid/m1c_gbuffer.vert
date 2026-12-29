#version 460

// Vertex inputs matching hybrid_core::rlscene_v1::RlSceneVertex (64-byte stride).
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec2 inUv;
layout(location = 3) in uint inColorRgba8;
layout(location = 4) in uint inTextureId;
layout(location = 5) in uint inMaterialId;
layout(location = 6) in uint inPackedFlags;
layout(location = 7) in float inRoughness;
layout(location = 8) in float inEmission;

layout(push_constant) uniform GBufferPushConstants {
    mat4 viewProj;
    vec4 sectionOffsetCamRel; // xyz = vec3(double(originBlocks) - cameraPos), w = unused
} pc;

layout(location = 0) out vec3 outNormal;
layout(location = 1) out vec2 outUv;
layout(location = 2) out vec4 outColor;
layout(location = 3) flat out uint outTextureId;
layout(location = 4) flat out uint outMaterialId;
layout(location = 5) flat out uint outPackedFlags;
layout(location = 6) out float outRoughness;
layout(location = 7) out float outEmission;

void main() {
    vec3 camRelPos = inPosition + pc.sectionOffsetCamRel.xyz;
    gl_Position = pc.viewProj * vec4(camRelPos, 1.0);
    outNormal = inNormal;
    outUv = inUv;
    outColor = unpackUnorm4x8(inColorRgba8);
    outTextureId = inTextureId;
    outMaterialId = inMaterialId;
    outPackedFlags = inPackedFlags;
    outRoughness = inRoughness;
    outEmission = inEmission;
}
