#ifndef REPLAY_DDGI_TRACE_GLSL
#define REPLAY_DDGI_TRACE_GLSL

// The replay TLAS uses one indexed triangle geometry per instance, with translation only.
// Match the 64-byte RlSceneVertex layout without requiring scalar layout or shaderInt64.
struct DdgiReplayVertex {
    vec4 positionNormalX;
    vec4 normalYZUv;
    uvec4 colorTextureMaterialFlags;
    uvec4 roughnessEmissionLightReserved;
};

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer DdgiReplayVertices {
    DdgiReplayVertex vertices[];
};
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer DdgiReplayIndices {
    uint indices[];
};
layout(std430, set = 0, binding = 16) readonly buffer DdgiReplaySections {
    uvec4 addresses[]; // vertex address low/high, index address low/high
} ddgiSections;
layout(set = 1, binding = 0) uniform sampler2D uTextures[64];

const uint DDGI_USE_COLOR = 1u;
const uint DDGI_USE_TEXTURE = 2u;
const uint DDGI_CUTOUT = 1u << 8u;
const uint DDGI_TRANSLUCENT = 1u << 9u;
// Resolve a *committed* nearest triangle at a time. Ray query candidates are unordered:
// multiplying every transparent candidate would also tint hits in front of a pane.
bool ddgiFindSurface(vec3 origin, vec3 dir, float maxT, uint mode, out DdgiHit hit) {
    hit = DdgiHit(maxT, vec3(0.0), vec3(0.0), vec3(1.0));
    float minT = 0.0001;
    for (uint layer = 0u; layer < 16u; ++layer) {
        if (minT >= maxT) return false;
        rayQueryEXT rq;
        rayQueryInitializeEXT(rq, uTopLevelAS, gl_RayFlagsOpaqueEXT, 0xffu, origin, minT, dir, maxT);
        while (rayQueryProceedEXT(rq)) {}
        if (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) return false;

        uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
        uint base = rayQueryGetIntersectionPrimitiveIndexEXT(rq, true) * 3u;
        uvec4 addr = ddgiSections.addresses[instance];
        DdgiReplayVertices vb = DdgiReplayVertices(addr.xy);
        DdgiReplayIndices ib = DdgiReplayIndices(addr.zw);
        DdgiReplayVertex a = vb.vertices[ib.indices[base]];
        uint flags = a.colorTextureMaterialFlags.w;
        float t = rayQueryGetIntersectionTEXT(rq, true);
        minT = t + 0.0001;
        // A cutout may be a two-sided sheet. Its back face cannot prove
        // containment. Transport and interpolation still test each texel.
        if (mode == DDGI_OCCUPANCY && (flags & DDGI_CUTOUT) != 0u) continue;
        DdgiReplayVertex b = vb.vertices[ib.indices[base + 1u]];
        DdgiReplayVertex c = vb.vertices[ib.indices[base + 2u]];
        vec2 bc = rayQueryGetIntersectionBarycentricsEXT(rq, true);
        vec3 w = vec3(1.0 - bc.x - bc.y, bc);
        uint texId = a.colorTextureMaterialFlags.y;
        vec4 rgba = vec4(1.0);
        if ((flags & DDGI_USE_TEXTURE) != 0u && texId < 64u) {
            vec2 uv = a.normalYZUv.zw * w.x + b.normalYZUv.zw * w.y + c.normalYZUv.zw * w.z;
            rgba = textureLod(uTextures[nonuniformEXT(texId)], uv, 0.0);
        }
        if ((flags & DDGI_USE_COLOR) != 0u) {
            rgba *= unpackUnorm4x8(a.colorTextureMaterialFlags.x) * w.x
                  + unpackUnorm4x8(b.colorTextureMaterialFlags.x) * w.y
                  + unpackUnorm4x8(c.colorTextureMaterialFlags.x) * w.z;
        }

        if ((flags & DDGI_CUTOUT) != 0u && rgba.a < 0.5) continue;
        if (mode != DDGI_INTERPOLATION && (flags & DDGI_TRANSLUCENT) != 0u && rgba.a < 0.9) {
            // v1 stores linear vertex tint and sRGB textures (decoded by the sampler).
            // Each side of a closed pane applies half its optical depth.
            if (rgba.a >= 0.05) hit.transmission *= sqrt(clamp(rgba.rgb, 0.0, 1.0));
            continue;
        }

        vec3 n = vec3(a.positionNormalX.w, a.normalYZUv.xy) * w.x
               + vec3(b.positionNormalX.w, b.normalYZUv.xy) * w.y
               + vec3(c.positionNormalX.w, c.normalYZUv.xy) * w.z;
        if (dot(n, n) < 1e-10) {
            n = cross(b.positionNormalX.xyz - a.positionNormalX.xyz, c.positionNormalX.xyz - a.positionNormalX.xyz);
        }
        hit.outwardNormal = normalize(n);
        hit.distanceHit = t;
        hit.albedo = clamp(rgba.rgb, 0.0, 1.0);
        return true;
    }

    // Exhausting the layer budget is not evidence of an unobstructed sky or lamp.
    hit.transmission = vec3(0.0);
    hit.distanceHit = min(minT, maxT);
    hit.outwardNormal = -dir;
    return true;
}

bool ddgiReplayInterpolationBlocker(rayQueryEXT rq) {
    uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
    uint base = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false) * 3u;
    uvec4 addr = ddgiSections.addresses[instance];
    DdgiReplayVertices vb = DdgiReplayVertices(addr.xy);
    DdgiReplayIndices ib = DdgiReplayIndices(addr.zw);
    DdgiReplayVertex a = vb.vertices[ib.indices[base]];
    uint flags = a.colorTextureMaterialFlags.w;
    if ((flags & DDGI_CUTOUT) == 0u) return true;

    DdgiReplayVertex b = vb.vertices[ib.indices[base + 1u]];
    DdgiReplayVertex c = vb.vertices[ib.indices[base + 2u]];
    vec2 bc = rayQueryGetIntersectionBarycentricsEXT(rq, false);
    vec3 w = vec3(1.0 - bc.x - bc.y, bc);
    uint texId = a.colorTextureMaterialFlags.y;
    float alpha = 1.0;
    if ((flags & DDGI_USE_TEXTURE) != 0u && texId < 64u) {
        vec2 uv = a.normalYZUv.zw * w.x + b.normalYZUv.zw * w.y + c.normalYZUv.zw * w.z;
        alpha = textureLod(uTextures[nonuniformEXT(texId)], uv, 0.0).a;
    }
    if ((flags & DDGI_USE_COLOR) != 0u) {
        float ca = unpackUnorm4x8(a.colorTextureMaterialFlags.x).a * w.x
                 + unpackUnorm4x8(b.colorTextureMaterialFlags.x).a * w.y
                 + unpackUnorm4x8(c.colorTextureMaterialFlags.x).a * w.z;
        alpha *= ca;
    }
    return alpha >= 0.5;
}

bool ddgiInterpolationVisible(vec3 origin, vec3 dir, float maxT) {
    if (maxT <= 0.0001) return true;
    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq, uTopLevelAS,
        gl_RayFlagsNoOpaqueEXT | gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT,
        0xffu, origin, 0.0001, dir, maxT);
    uint candidates = 0u;
    bool blocked = false;
    bool overflow = false;
    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) != gl_RayQueryCandidateIntersectionTriangleEXT) continue;
        if (ddgiReplayInterpolationBlocker(rq)) {
            rayQueryConfirmIntersectionEXT(rq);
            blocked = true;
            break;
        }
        if (++candidates >= 64u) {
            overflow = true;
            break;
        }
    }
    if (blocked) return false;
    if (overflow) {
        DdgiHit hit;
        return !ddgiFindSurface(origin, dir, maxT, DDGI_INTERPOLATION, hit);
    }
    return rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT;
}

const uint DDGI_SHADOW = DDGI_TRANSPORT;
#define DDGI_CLUSTER uCluster
#define DDGI_CLUSTERS uClusters
#define DDGI_LIGHTS uLocalLights

mat4 ddgiViewProj() { return inverse(ubo.invViewProj); }

void ddgiLightRay(HybridLocalLight light, vec3 dir, float d, out vec3 shadowDir, out float tMax) {
    shadowDir = dir;
    tMax = hybridLocalShadowTMax(d, light.colorRadius.w);
}

#include "world/hybrid/common/ddgi_local_light.glsl"

// Incident radiance at the probe, before receiver albedo, exposure or tone mapping.
vec3 ddgiTrace(vec3 origin, vec3 dir, out float distanceHit, out vec3 localBounce, out DdgiReceiver receiver) {
    localBounce = vec3(0);
    receiver = DdgiReceiver(vec3(0), vec3(0), vec3(0));
    DdgiHit hit;
    bool found = ddgiFindSurface(origin, dir, DDGI_TRACE_RANGE, DDGI_TRANSPORT, hit);
    distanceHit = hit.distanceHit;
    float rain = clamp(ubo.fogColorAndRain.a, 0.0, 1.0);
    if (!found) {
        if (dir.y < 0.0) return vec3(0.0);
        vec3 horizon = mix(ubo.fogColorAndRain.rgb * 0.55, vec3(0.24, 0.27, 0.31), rain);
        vec3 zenith = mix(vec3(0.08, 0.17, 0.38), vec3(0.15, 0.18, 0.22), rain);
        return hit.transmission * mix(horizon, zenith, clamp(dir.y, 0.0, 1.0));
    }

    vec3 n = dot(hit.outwardNormal, dir) > 0.0 ? -hit.outwardNormal : hit.outwardNormal;
    vec3 pos = origin + dir * hit.distanceHit + n * max(ubo.params0.x, 0.0001);
    receiver = DdgiReceiver(origin + dir * hit.distanceHit + n * 0.015, n, hit.transmission * hit.albedo);
    localBounce = hit.transmission * hit.albedo * HYBRID_LOCAL_INV_PI * ddgiLocalIrradiance(pos, n);
    vec3 irradiance = vec3(0);
    vec3 sunDir = ubo.sunDirAndIrradiance.xyz;
    float cosine = dot(n, sunDir);
    if (ubo.flags.z != 0u && cosine > 0.0) {
        float sun = ubo.sunDirAndIrradiance.w * (1.0 - 0.65 * rain) * cosine;
        irradiance += sun * ddgiVisibility(pos, sunDir, 512.0);
    }
    // Explicit emitters already supply direct lighting. Only their reflected contribution belongs here.
    return hit.transmission * hit.albedo * HYBRID_LOCAL_INV_PI * irradiance;
}

#endif
