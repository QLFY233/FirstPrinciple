#version 460

layout(push_constant) uniform PushConstants {
    uint width;
    uint height;
    uint frameIndex;
    uint flags;
} pc;

layout(location = 0) out vec3 outColor;
layout(location = 1) out vec3 outBary;

void main() {
    const vec2 basePos[3] = vec2[](
        vec2( 0.0, -0.68),
        vec2( 0.62, 0.52),
        vec2(-0.62, 0.52)
    );
    const vec3 colors[3] = vec3[](
        vec3(0.95, 0.25, 0.20),
        vec3(0.20, 0.88, 0.38),
        vec3(0.22, 0.50, 0.96)
    );
    const vec3 bary[3] = vec3[](
        vec3(1.0, 0.0, 0.0),
        vec3(0.0, 1.0, 0.0),
        vec3(0.0, 0.0, 1.0)
    );

    float aspect = float(max(pc.width, 1u)) / float(max(pc.height, 1u));
    vec2 p = basePos[gl_VertexIndex];
    if (aspect > 1.0) {
        p.x /= aspect;
    } else {
        p.y *= aspect;
    }

    gl_Position = vec4(p, 0.0, 1.0);
    outColor = colors[gl_VertexIndex];
    outBary = bary[gl_VertexIndex];
}
