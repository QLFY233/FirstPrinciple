// See hybrid_core/ddgi_grid.hpp. The receiver reads only completed banks.
const ivec3 ddgiSize = ivec3(24, 12, 24);
const uint ddgiCount = 6912u;
struct DdgiProbe {
    vec4 offsetValid;
    uvec2 diffuse[36]; // cosine-integrated irradiance / pi, packed half RGB
    uint moments[196]; // mean distance and mean squared distance
};

layout(std430, set = 0, binding = 17) readonly buffer DdgiFrame {
    vec4 origin[2];
    uvec2 lookup[13824];
    uint work[2048];
} grid;
layout(std430, set = 0, binding = 18) buffer DdgiAtlas {
    DdgiProbe probes[];
};

vec3 ddgiCenter(uint i) {
    vec4 first = grid.origin[i / ddgiCount];
    uvec3 cell = uvec3(i % 24u, (i / 24u) % 12u, (i % ddgiCount) / 288u);
    return first.xyz + vec3(cell) * first.w;
}

vec2 octFold(vec2 p) {
    return (1.0 - abs(p.yx)) * mix(vec2(-1), vec2(1), greaterThanEqual(p, vec2(0)));
}

vec2 octUV(vec3 d) {
    d /= max(dot(abs(d), vec3(1)), 1e-8);
    return (d.z < 0.0 ? octFold(d.xy) : d.xy) * 0.5 + 0.5;
}

vec3 octDirection(uint i, uint side) {
    vec2 p = (vec2(i % side, i / side) + 0.5) * (2.0 / float(side)) - 1.0;
    vec3 d = vec3(p, 1.0 - abs(p.x) - abs(p.y));
    if (d.z < 0.0) d.xy = octFold(p);
    return normalize(d);
}

vec3 ddgiUnpack(uvec2 v) {
    return vec3(unpackHalf2x16(v.x), unpackHalf2x16(v.y).x);
}
