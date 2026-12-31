// Mirror octahedral edges on lookup instead of storing a redundant texel border.
int texelIndex(ivec2 p, int side) {
    if (p.x < 0 || p.x >= side) p = ivec2(clamp(p.x, 0, side - 1), side - 1 - p.y);
    if (p.y < 0 || p.y >= side) p = ivec2(side - 1 - p.x, clamp(p.y, 0, side - 1));
    return p.y * side + p.x;
}

vec3 diffuseTexel(uint id, int index, bool hasLocal) {
    vec3 flux = ddgiUnpack(probes[id].diffuse[index]);
    if (hasLocal) flux += ddgiUnpack(probes[id].localDiffuse[index]);
    return flux;
}

vec3 sampleDiffuse(uint id, vec2 uv, bool hasLocal) {
    vec2 p = uv * 6.0 - 0.5;
    ivec2 b = ivec2(floor(p));
    vec2 f = fract(p);
    vec3 a = diffuseTexel(id, texelIndex(b, 6), hasLocal);
    vec3 c = diffuseTexel(id, texelIndex(b + ivec2(1, 0), 6), hasLocal);
    vec3 d = diffuseTexel(id, texelIndex(b + ivec2(0, 1), 6), hasLocal);
    vec3 e = diffuseTexel(id, texelIndex(b + ivec2(1), 6), hasLocal);
    return mix(mix(a, c, f.x), mix(d, e, f.x), f.y);
}

// Interpolate first and second moments before computing the variance.
// Nearest-neighbor lookups imprint the octahedron's facets on smooth walls.
vec2 sampleMoments(uint id, vec2 uv) {
    vec2 p = uv * 14.0 - 0.5;
    ivec2 b = ivec2(floor(p));
    vec2 f = fract(p);
    vec2 a = unpackHalf2x16(probes[id].moments[texelIndex(b, 14)]);
    vec2 c = unpackHalf2x16(probes[id].moments[texelIndex(b + ivec2(1, 0), 14)]);
    vec2 d = unpackHalf2x16(probes[id].moments[texelIndex(b + ivec2(0, 1), 14)]);
    vec2 e = unpackHalf2x16(probes[id].moments[texelIndex(b + ivec2(1), 14)]);
    return mix(mix(a, c, f.x), mix(d, e, f.x), f.y);
}

// Distance moments are a soft estimate. For the reference path require
// visibility to the actual relocated center before admitting a contribution.
bool visible(vec3 p, vec3 dir, float distanceToProbe) {
    if (distanceToProbe <= 0.002) return true;
    // Share alpha rejection with the update pass. Keep panes as boundaries
    // here: only the transport rays should apply their spectral transmission.
    DdgiHit hit;
    return !ddgiFindSurface(p, dir, distanceToProbe - 0.001, DDGI_INTERPOLATION, hit);
}

vec4 resolveLevel(uint level, vec3 p, vec3 n) {
    vec4 first = grid.origin[level];
    vec3 g = (p - first.xyz) / first.w;
    ivec3 base = ivec3(floor(g));
    if (any(lessThan(base, ivec3(0))) || any(greaterThanEqual(base, ddgiSize - 1))) return vec4(0);
    vec3 f = fract(g);
    vec3 flux = vec3(0);
    float total = 0.0;
    vec2 uv = octUV(n);
    // A thin cutout can hide every corner on the facing side of a coarse
    // cell. Only when both grids would miss, test the nearest probe beyond
    // each face with a wider tent. Never mix this ring with valid corners.
    for (int corner = 0; corner < 14; ++corner) {
        if (corner == 8 && (level == 0u || total > 1e-6)) break;
        ivec3 off = (ivec3(corner) >> ivec3(0, 1, 2)) & 1;
        if (corner >= 8) {
            off = ivec3(step(vec3(0.5), f));
            off[(corner - 8) / 2] = (corner & 1) == 0 ? -1 : 2;
        }
        ivec3 cell = base + off;
        if (corner >= 8 && (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, ddgiSize)))) continue;
        uint i = level * ddgiCount + uint(cell.x + 24 * (cell.y + 12 * cell.z));
        uvec2 entry = grid.lookup[i];
        if (entry.y == 0u) continue;
        uint id = entry.x;
        vec4 move = probes[id].offsetValid;
        if (move.w == 0.0) continue;
        vec3 delta = ddgiCenter(i) + move.xyz - p;
        float d = max(length(delta), 1e-5);
        vec3 dir = delta / d;
        vec3 tri = mix(1.0 - f, f, vec3(off));
        if (corner >= 8) tri = 1.0 - 0.5 * abs(vec3(off) - f);
        float w = tri.x * tri.y * tri.z * max(dot(n, dir), 0.0);
        if (w <= 1e-6) continue;
        vec2 moments = sampleMoments(id, octUV(-dir));
        float variance = max(moments.y - moments.x * moments.x, 1e-4);
        float excess = max(d - moments.x, 0.0);
        float vis = variance / (variance + excess * excess);
        w *= vis * vis * vis;
        if (w < 1e-6 || !visible(p, dir, d)) continue;
        flux += w * sampleDiffuse(id, uv, grid.localSamples[i] != 0u && DDGI_CLUSTER.activeLightCount != 0u);
        total += w;
    }
    if (total <= 1e-6) return vec4(0);
    return vec4(flux / total, min(total * 2.0, 1.0));
}

vec4 ddgiResolve(vec3 p, vec3 n, vec3 albedo) {
    vec4 irradiance = resolveLevel(0u, p, n);
    if (irradiance.w == 0.0) {
        irradiance = resolveLevel(1u, p, n);
        irradiance.w *= -1.0;
    }
    return vec4(albedo * irradiance.rgb, irradiance.w);
}
