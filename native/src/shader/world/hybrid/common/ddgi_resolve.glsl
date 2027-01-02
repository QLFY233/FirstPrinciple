// Mirror octahedral edges on lookup instead of storing a redundant texel border.
int texelIndex(ivec2 p, int side) {
    if (p.x < 0 || p.x >= side) p = ivec2(clamp(p.x, 0, side - 1), side - 1 - p.y);
    if (p.y < 0 || p.y >= side) p = ivec2(side - 1 - p.x, clamp(p.y, 0, side - 1));
    return p.y * side + p.x;
}

vec3 diffuseTexel(uint id, int index, bool hasLocal, bool localOnly) {
    if (localOnly) return ddgiUnpack(probes[id].localDiffuse[index]);
    vec3 flux = ddgiUnpack(probes[id].diffuse[index]);
    if (hasLocal) flux += ddgiUnpack(probes[id].localDiffuse[index]);
    return flux;
}

vec3 sampleDiffuse(uint id, vec2 uv, bool hasLocal, bool localOnly) {
    vec2 p = uv * 6.0 - 0.5;
    ivec2 b = ivec2(floor(p));
    vec2 f = fract(p);
    vec3 a = diffuseTexel(id, texelIndex(b, 6), hasLocal, localOnly);
    vec3 c = diffuseTexel(id, texelIndex(b + ivec2(1, 0), 6), hasLocal, localOnly);
    vec3 d = diffuseTexel(id, texelIndex(b + ivec2(0, 1), 6), hasLocal, localOnly);
    vec3 e = diffuseTexel(id, texelIndex(b + ivec2(1), 6), hasLocal, localOnly);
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

vec4 resolveLevel(uint level, vec3 p, vec3 n, bool history, out vec3 localFlux) {
    localFlux = vec3(0);
    vec4 first = grid.origin[level];
    vec3 g = (p - first.xyz) / first.w;
    ivec3 base = ivec3(floor(g));
    if (any(lessThan(base, ivec3(0))) || any(greaterThanEqual(base, ddgiSize - 1))) return vec4(0);
    vec3 f = fract(g);
    vec3 flux = vec3(0);
    float total = 0.0;
    if (history) {
        // Multi-bounce feedback only inspects the 8 cell corners (no 6-probe
        // outer ring). Rank valid corners by scalar weight and accept at most
        // the top 2 visibility-verified probes to cut ray queries without leaks.
        float weights[8];
        uint validMask = 0u;
        for (int corner = 0; corner < 8; ++corner) {
            weights[corner] = 0.0;
            ivec3 off = (ivec3(corner) >> ivec3(0, 1, 2)) & 1;
            ivec3 cell = base + off;
            uint i = level * ddgiCount + uint(cell.x + 24 * (cell.y + 12 * cell.z));
            uint source = grid.previous[i];
            if ((source & 0x40000000u) == 0u) continue;
            uint id = source & 0x3fffffffu;
            vec4 move = probes[id].offsetValid;
            if (move.w == 0.0) continue;
            vec3 delta = ddgiCenter(i) + move.xyz - p;
            float d = max(length(delta), 1e-5);
            vec3 dir = delta / d;
            vec3 tri = mix(1.0 - f, f, vec3(off));
            float w = tri.x * tri.y * tri.z * max(dot(n, dir), 0.0);
            if (w <= 1e-6) continue;
            vec2 moments = sampleMoments(id, octUV(-dir));
            float variance = max(moments.y - moments.x * moments.x, 1e-4);
            float excess = max(d - moments.x, 0.0);
            float vis = variance / (variance + excess * excess);
            w *= vis * vis * vis;
            if (w < 1e-6) continue;
            weights[corner] = w;
            validMask |= 1u << uint(corner);
        }
        if (validMask == 0u) return vec4(0);
        vec2 uv = octUV(n);
        uint accepted = 0u;
        while (validMask != 0u && accepted < 2u) {
            int best = -1;
            float w = 0.0;
            for (int c = 0; c < 8; ++c) {
                if ((validMask & (1u << uint(c))) != 0u && weights[c] > w) {
                    w = weights[c];
                    best = c;
                }
            }
            if (best < 0) break;
            validMask &= ~(1u << uint(best));
            ivec3 off = (ivec3(best) >> ivec3(0, 1, 2)) & 1;
            ivec3 cell = base + off;
            uint i = level * ddgiCount + uint(cell.x + 24 * (cell.y + 12 * cell.z));
            uint source = grid.previous[i];
            uint id = source & 0x3fffffffu;
            vec4 move = probes[id].offsetValid;
            vec3 delta = ddgiCenter(i) + move.xyz - p;
            float d = max(length(delta), 1e-5);
            vec3 dir = delta / d;
            if (!visible(p, dir, d)) continue;
            bool hasLocal = ((source & 0x80000000u) != 0u) && DDGI_CLUSTER.activeLightCount != 0u;
            flux += w * sampleDiffuse(id, uv, false, false);
            if (hasLocal) localFlux += w * sampleDiffuse(id, uv, false, true);
            total += w;
            ++accepted;
        }
    } else {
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
            bool hasLocal = grid.localSamples[i] != 0u;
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
            hasLocal = hasLocal && DDGI_CLUSTER.activeLightCount != 0u;
            flux += w * sampleDiffuse(id, uv, hasLocal, false);
            total += w;
        }
    }
    if (total <= 1e-6) {
        localFlux = vec3(0);
        return vec4(0);
    }
    localFlux /= total;
    return vec4(flux / total, min(total * 2.0, 1.0));
}

vec4 ddgiLookup(vec3 p, vec3 n, bool history, out vec3 localFlux) {
    vec4 irradiance = resolveLevel(0u, p, n, history, localFlux);
    if (irradiance.w == 0.0) {
        irradiance = resolveLevel(1u, p, n, history, localFlux);
        irradiance.w *= -1.0;
    }
    return irradiance;
}

vec4 ddgiResolve(vec3 p, vec3 n, vec3 albedo) {
    vec3 unused;
    vec4 irradiance = ddgiLookup(p, n, false, unused);
    return vec4(albedo * irradiance.rgb, irradiance.w);
}
