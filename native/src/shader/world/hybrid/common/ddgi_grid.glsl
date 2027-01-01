#ifndef DDGI_GRID_BINDING
#define DDGI_GRID_BINDING 17
#define DDGI_ATLAS_BINDING 18
#endif

const float DDGI_TRACE_RANGE = 64.0;
const uint DDGI_TRANSPORT = 0u;
const uint DDGI_INTERPOLATION = 1u;
const uint DDGI_OCCUPANCY = 2u;

struct DdgiHit {
    float distanceHit;
    vec3 outwardNormal;
    vec3 albedo;
    vec3 transmission;
};

struct DdgiReceiver {
    vec3 position;
    vec3 normal;
    vec3 throughput;
};

// See hybrid_core/ddgi_grid.hpp. The receiver reads only completed banks.
const ivec3 ddgiSize = ivec3(24, 12, 24);
const uint ddgiCount = 6912u;
struct DdgiProbe {
    vec4 offsetValid;
    uvec2 diffuse[36]; // cosine-integrated irradiance / pi, packed half RGB
    uvec2 localDiffuse[36]; // local emitters have a separate lifetime from sky and sun
    uint moments[196]; // mean distance and mean squared distance
};

layout(std430, set = 0, binding = DDGI_GRID_BINDING) readonly buffer DdgiFrame {
    vec4 origin[2];
    uvec2 lookup[13824];
    uint work[2048];
    uint localSamples[13824];
    uint previous[13824]; // bank in bits 0..29, environment and local validity in 30..31
    uvec4 options;
} grid;
layout(std430, set = 0, binding = DDGI_ATLAS_BINDING) buffer DdgiAtlas {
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
