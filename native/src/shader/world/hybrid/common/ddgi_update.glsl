#include "world/hybrid/common/ddgi_resolve.glsl"

shared vec4 rayData[64];
shared vec3 localRadiance[64];
shared vec3 directions[64];
shared vec4 relocation;
shared vec4 exits[6];

// A back-facing first hit indicates a probe inside a closed solid.
// Try the closest exit, then recheck all axes before accepting the move.
void inspectAxis(uint lane, vec3 p) {
    vec3 axis = vec3(0);
    axis[lane / 2u] = (lane & 1u) == 0u ? -1.0 : 1.0;
    float t;
    vec3 n;
    exits[lane] = vec4(0);
    if (ddgiClosest(p, axis, 8.0, t, n) && dot(axis, n) > 0.01)
        exits[lane] = vec4(axis * (t + 0.03), 1.0);
}

void main() {
    uint lane = gl_LocalInvocationIndex;
    uint logical = grid.work[gl_WorkGroupID.x];
    uvec2 entry = grid.lookup[logical];
    uint dst = entry.x;
    uint src = dst ^ 1u;
    vec3 center = ddgiCenter(logical);
    float spacing = grid.origin[logical / ddgiCount].w;
    if (lane < 6u) inspectAxis(lane, center);
    barrier();
    if (lane == 0u) {
        relocation = vec4(0, 0, 0, 1);
        float shortest = 100.0;
        for (uint i = 0u; i < 6u; ++i) {
            if (exits[i].w == 0.0) continue;
            float d = length(exits[i].xyz);
            if (d < shortest) {
                shortest = d;
                relocation = vec4(exits[i].xyz, d <= 0.4 * spacing ? 1.0 : 0.0);
            }
        }
    }
    barrier();
    if (relocation.w > 0.0 && any(notEqual(relocation.xyz, vec3(0)))) {
        if (lane < 6u) inspectAxis(lane, center + relocation.xyz);
        barrier();
        if (lane == 0u) {
            for (uint i = 0u; i < 6u; ++i)
                if (exits[i].w > 0.0) relocation.w = 0.0;
        }
        barrier();
    }
    if (lane == 0u) {
        probes[dst].offsetValid = relocation;
        if (relocation.w == 0.0) {
            atomicAdd(stats.disabled, 1u);
        } else {
            atomicAdd(stats.traced, 1u);
            if (any(notEqual(relocation.xyz, vec3(0)))) atomicAdd(stats.relocated, 1u);
        }
    }
    if (relocation.w == 0.0) return;

    // Fibonacci sphere. Rotate and stratify by the probe update count, not
    // replay time, so the first sample after a cold start is reproducible.
    float phase = fract(float(dst / 2u) * 0.75487766 + float(entry.y) * 0.61803399);
    float y = 1.0 - (float(lane) + fract(phase * 7.0)) / 32.0;
    float azimuth = 2.39996323 * float(lane) + 6.28318531 * phase;
    float r = sqrt(max(0.0, 1.0 - y * y));
    vec3 dir = vec3(r * cos(azimuth), y, r * sin(azimuth));
    float distanceHit;
    DdgiReceiver receiver;
    vec3 local;
    vec3 radiance = ddgiTrace(center + relocation.xyz, dir, distanceHit, local, receiver);
    if (grid.options.x != 0u && any(greaterThan(receiver.throughput, vec3(0)))) {
        // Diffuse irradiance / pi from the last completed banks. Bound the
        // reflectance of a perfectly white enclosure to keep feedback contractive.
        vec3 previousLocal;
        vec4 previous = ddgiLookup(receiver.position, receiver.normal, true, previousLocal);
        vec3 gain = clamp(receiver.throughput, vec3(0), vec3(0.95));
        radiance += gain * previous.rgb;
        local += gain * previousLocal;
    }
    localRadiance[lane] = local;
    directions[lane] = dir;
    rayData[lane] = vec4(radiance, min(distanceHit, 3.0 * spacing));
    barrier();

    bool history = entry.y > 1u && probes[src].offsetValid.w > 0.0;
    uint localSamples = grid.localSamples[logical];
    if (lane == 0u && history) {
        atomicAdd(stats.environmentReused, 1u);
        if (localSamples > 1u) atomicAdd(stats.reused, 1u);
    }
    float blend = 1.0 / float(min(entry.y, 8u));
    if (lane < 36u) {
        vec3 n = octDirection(lane, 6u);
        vec3 flux = vec3(0);
        vec3 localFlux = vec3(0);
        float total = 0.0;
        for (uint i = 0u; i < 64u; ++i) {
            float w = max(dot(n, directions[i]), 0.0);
            flux += w * rayData[i].rgb;
            localFlux += w * localRadiance[i];
            total += w;
        }
        flux /= max(total, 1e-6);
        localFlux /= max(total, 1e-6);
        if (history && localSamples > 1u) {
            localFlux = mix(ddgiUnpack(probes[src].localDiffuse[lane]), localFlux, 1.0 / float(min(localSamples, 8u)));
        }
        localFlux = clamp(localFlux, vec3(0), vec3(65504));
        probes[dst].localDiffuse[lane] = uvec2(packHalf2x16(localFlux.rg), packHalf2x16(vec2(localFlux.b, 0)));
        if (history) flux = mix(ddgiUnpack(probes[src].diffuse[lane]), flux, blend);
        flux = clamp(flux, vec3(0), vec3(65504));
        probes[dst].diffuse[lane] = uvec2(packHalf2x16(flux.rg), packHalf2x16(vec2(flux.b, 0)));
    }
    for (uint j = lane; j < 196u; j += 64u) {
        vec3 n = octDirection(j, 14u);
        vec2 moments = vec2(0);
        float total = 0.0;
        for (uint i = 0u; i < 64u; ++i) {
            float w = max(dot(n, directions[i]), 0.0);
            w *= w;
            w *= w;
            w *= w;
            w *= w;
            w *= w;
            float d = rayData[i].w;
            moments += w * vec2(d, d * d);
            total += w;
        }
        moments /= max(total, 1e-6);
        if (history) moments = mix(unpackHalf2x16(probes[src].moments[j]), moments, blend);
        probes[dst].moments[j] = packHalf2x16(moments);
    }
}
