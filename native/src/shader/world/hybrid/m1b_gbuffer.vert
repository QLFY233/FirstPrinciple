#version 460

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inNormal;
layout(location = 2) in vec3 inBaseColor;
layout(location = 3) in float inRoughness;
layout(location = 4) in uint inMaterialId;
layout(location = 5) in uint inFlags;

layout(push_constant) uniform GBufferPushConstants {
    mat4 viewProj;
} pc;

layout(location = 0) out vec3 outWorldNormal;
layout(location = 1) out vec3 outBaseColor;
layout(location = 2) out float outRoughness;
layout(location = 3) flat out uint outMaterialId;

void main() {
    gl_Position = pc.viewProj * vec4(inPosition, 1.0);
    outWorldNormal = inNormal;
    outBaseColor = inBaseColor;
    outRoughness = inRoughness;
    outMaterialId = inMaterialId;
}
