#version 460

layout(location = 0) in vec3 inColor;
layout(location = 1) in vec3 inBary;

layout(location = 0) out vec4 outColor;

void main() {
    // Subtle dark wireframe edge highlight near triangle borders so geometry bounds are easy to inspect visually.
    float minBary = min(inBary.x, min(inBary.y, inBary.z));
    float border = smoothstep(0.008, 0.022, minBary);
    vec3 linearRgb = mix(vec3(0.96, 0.97, 0.99), inColor, border);
    vec3 srgb = pow(clamp(linearRgb, 0.0, 1.0), vec3(1.0 / 2.2));
    outColor = vec4(srgb, 1.0);
}
