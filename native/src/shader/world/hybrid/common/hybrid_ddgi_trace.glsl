// Game TLAS geometry is addressed via WorldPrepare tables. The atlas and probe scheduling
// match RenderLab, but this path uses the actual packed chunk/entity streams and bindless maps.
layout(std430, set = 0, binding = 35) readonly buffer TextureMappingBuffer {
    TextureMapping mapping;
} textureMapping;

const uint DDGI_SHADOW = 3u;

HybridDecodedMaterial ddgiDecodeMaterial(uint flags, uint texId, vec2 uv, vec4 tint, vec3 n,
                                         vec3 viewDir, vec3 e1, vec3 e2, vec2 duv1, vec2 duv2) {
    bool textured = (flags & HYBRID_SURF_USE_TEXTURE) != 0u && texId < 4096u;
    vec4 texel = vec4(1.0);
    TextureMapEntry maps = TextureMapEntry(-1, -1, 0, -1);
    if (textured) {
        texel = textureLod(uTextures[nonuniformEXT(texId)], uv, 0.0);
        maps = textureMapping.mapping.entries[texId];
    }
    vec3 rgb = srgbToLinear(texel.rgb);
    if ((flags & HYBRID_SURF_USE_COLOR) != 0u) rgb *= srgbToLinear(tint.rgb);
    bool spec = maps.specular >= 0 && maps.specular < 4096;
    bool normal = maps.normal >= 0 && maps.normal < 4096;
    bool mer = maps.rawMer >= 0 && maps.rawMer < 4096;
    vec4 s = spec ? textureLod(uTextures[nonuniformEXT(maps.specular)], uv, 0.0) : vec4(0);
    vec4 nm = normal ? textureLod(uTextures[nonuniformEXT(maps.normal)], uv, 0.0) : vec4(0);
    vec4 m = mer ? textureLod(uTextures[nonuniformEXT(maps.rawMer)], uv, 0.0) : vec4(0);
    return hybridDecodeMaterial(rgb, texel.a, s, nm, m, spec, normal, mer, 0.0, flags, 1u, 1.0,
                                skyUBO.skyType, n, viewDir, e1, e2, duv1, duv2);
}

// Process committed hits front-to-back. Unordered query candidates could tint a wall
// with glass behind it. Only transport needs the complete material and mapped normal.
bool ddgiGameSurface(vec3 origin, vec3 dir, float maxT, uint mode, out DdgiHit hit, out vec3 shadingN) {
    hit = DdgiHit(maxT, -dir, vec3(0.0), vec3(1.0));
    shadingN = -dir;
    vec3 waterTint = vec3(1.0);
    float waterT = maxT;
    uint transSteps = 0u;
    float minT = 0.0001;
    for (uint layer = 0u; layer < 16u; ++layer) {
        if (minT >= maxT) return false;
        rayQueryEXT rq;
        rayQueryInitializeEXT(rq, uTopLevelAS, gl_RayFlagsOpaqueEXT, uint(WORLD_MASK), origin, minT, dir, maxT);
        while (rayQueryProceedEXT(rq)) {}
        if (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) return false;
        float t = rayQueryGetIntersectionTEXT(rq, true);
        minT = t + 0.0001;
        uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
        uint geom = uBlasOffsets.offsets[instance] + rayQueryGetIntersectionGeometryIndexEXT(rq, true);
        if ((uIndexAddrs.addrs[geom] & ~kCompactAddressTag) == 0ul ||
            (uMaterialAddrs.addrs[geom] & ~kCompactAddressTag) == 0ul) break;
        uint i0, i1, i2, flags, texId;
        loadCandidateIndices(geom, rayQueryGetIntersectionPrimitiveIndexEXT(rq, true), i0, i1, i2);
        vec2 bc = rayQueryGetIntersectionBarycentricsEXT(rq, true);
        vec3 bary = vec3(1.0 - bc.x - bc.y, bc);
        vec2 uv, duv1, duv2;
        vec4 tint;
        loadCandidateMaterial(geom, i0, i1, i2, bary, flags, texId, uv, tint, duv1, duv2);

        uint alpha = (flags >> HYBRID_SURF_ALPHA_SHIFT) & 0xfu;
        if (alpha == ALPHA_MODE_ADDITIVE || alpha == ALPHA_MODE_GLASS_FROST) continue;
        bool pane = (flags & (HYBRID_SURF_GLASS | HYBRID_SURF_BLEND | HYBRID_SURF_WATER)) != 0u ||
                    alpha == ALPHA_MODE_TRANSPARENT;
        // A two-sided cutout or translucent sheet cannot establish containment. Conversely
        // interpolation must not borrow untinted light through a pane even if transport can.
        if (mode == DDGI_OCCUPANCY && (pane || alpha != ALPHA_MODE_OPAQUE)) continue;
        if (mode == DDGI_INTERPOLATION && pane) return true;
        bool colored = (hybridUBO.lightingFlags & HYBRID_LIGHTING_FLAG_TRANSPARENT_SUN_SHADOWS) != 0u;
        float previousWaterT = waterT;
        if (!hybridShadowSurface(geom, i0, i1, i2, flags, texId, uv, tint, dir, t,
                                 rayQueryGetIntersectionObjectRayDirectionEXT(rq, true), colored,
                                 hit.transmission, waterTint, waterT, transSteps)) {
            // Ordered traversal only changes the nearest water distance once.
            if (waterT < previousWaterT) hit.transmission *= waterTint;
            continue;
        }
        if (mode == DDGI_INTERPOLATION || mode == DDGI_SHADOW) return true;

        vec3 p0, p1, p2;
        if (!loadCandidatePositions(geom, i0, i1, i2, p0, p1, p2)) break;
        mat3 linear = mat3(rayQueryGetIntersectionObjectToWorldEXT(rq, true));
        vec3 e1 = linear * (p1 - p0);
        vec3 e2 = linear * (p2 - p0);
        vec3 winding = cross(e1, e2);
        if (dot(winding, winding) < 1e-16) break;
        hit.outwardNormal = normalize(winding);
        hit.distanceHit = t;
        if (mode == DDGI_OCCUPANCY) return true;

        vec3 n = dot(dir, hit.outwardNormal) > 0.0 ? -hit.outwardNormal : hit.outwardNormal;
        HybridDecodedMaterial mat = ddgiDecodeMaterial(flags, texId, uv, tint, n, -dir, e1, e2, duv1, duv2);
        shadingN = mat.normal;
        hit.albedo = mat.albedo * (1.0 - mat.metallic);
        return true;
    }
    // Missing geometry or exhausted layer budget is never proof of visibility.
    hit.transmission = vec3(0.0);
    hit.distanceHit = min(minT, maxT);
    hit.outwardNormal = dir;
    return true;
}

bool ddgiFindSurface(vec3 origin, vec3 dir, float maxT, uint mode, out DdgiHit hit) {
    vec3 unused;
    return ddgiGameSurface(origin, dir, maxT, mode, hit, unused);
}

// Binary occlusion for probe interpolation candidates. WORLD_SOLID opaque hits and
// OMM-resolved cutouts resolve in hardware without invoking this candidate helper.
bool ddgiGameInterpolationBlocker(rayQueryEXT rq) {
    uint instance = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
    uint geom = uBlasOffsets.offsets[instance] + rayQueryGetIntersectionGeometryIndexEXT(rq, false);
    if ((uIndexAddrs.addrs[geom] & ~kCompactAddressTag) == 0ul ||
        (uMaterialAddrs.addrs[geom] & ~kCompactAddressTag) == 0ul) return true;
    uint primId = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
    uint flags, texId;
    loadCandidateMaterialHeader(geom, primId, flags, texId);
    uint alphaMode = (flags >> HYBRID_SURF_ALPHA_SHIFT) & 0xfu;
    if (alphaMode == ALPHA_MODE_ADDITIVE || alphaMode == ALPHA_MODE_GLASS_FROST) return false;
    bool pane = (flags & (HYBRID_SURF_GLASS | HYBRID_SURF_BLEND | HYBRID_SURF_WATER)) != 0u ||
                alphaMode == ALPHA_MODE_TRANSPARENT;
    if (pane || alphaMode == ALPHA_MODE_OPAQUE) return true;

    bool useTexture = (flags & HYBRID_SURF_USE_TEXTURE) != 0u && texId < 4096u;
    bool useColor = (flags & HYBRID_SURF_USE_COLOR) != 0u;
    vec2 uv;
    float vertexAlpha;
    vec2 bc = rayQueryGetIntersectionBarycentricsEXT(rq, false);
    loadCandidateAlphaInputs(geom, primId, vec3(1.0 - bc.x - bc.y, bc), useTexture, useColor, uv, vertexAlpha);
    vec4 texel = useTexture ? textureLod(uTextures[nonuniformEXT(texId)], uv, 0.0) : vec4(1.0);
    float alpha = clamp(texel.a * vertexAlpha, 0.0, 1.0);
    if (alphaMode == ALPHA_MODE_DECAL) {
        return decalAlpha(alpha, texel.rgb) >= 0.05;
    }
    return alpha >= CUTOUT_ALPHA_THRESHOLD;
}

bool ddgiInterpolationVisible(vec3 origin, vec3 dir, float maxT) {
    if (maxT <= 0.0001) return true;
    uint rayFlags = gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsSkipClosestHitShaderEXT;
    if (hybridUBO.hasGeometryTables == 0u) {
        rayFlags |= gl_RayFlagsOpaqueEXT;
    }
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, uTopLevelAS, rayFlags, uint(WORLD_MASK), origin, 0.0001, dir, maxT);
    uint candidates = 0u;
    bool blocked = false;
    bool overflow = false;
    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) != gl_RayQueryCandidateIntersectionTriangleEXT) continue;
        if (ddgiGameInterpolationBlocker(rq)) {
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

#define DDGI_CLUSTER uClusterUBO
#define DDGI_CLUSTERS uClusters.clusters
#define DDGI_LIGHTS uLocalLights.lights

mat4 ddgiViewProj() { return inverse(hybridUBO.rasterViewProjInv); }

// Use hard-shadow emitter endpoints from M4. Terminating a ray inside a luminous
// solid would hide glowstone and end rods from every probe.
void ddgiLightRay(HybridLocalLight light, vec3 dir, float d, out vec3 shadowDir, out float tMax) {
    shadowDir = dir;
    if (hybridLightKind(light) == HYBRID_LIGHT_KIND_BLOCK_FACE &&
        !hybridLightIsOneSided(light) && light.colorRadius.w >= 0.5) {
        vec3 a = abs(dir);
        int axis = a.x >= a.y && a.x >= a.z ? 0 : (a.y >= a.z ? 1 : 2);
        vec3 target = dir * d;
        target[axis] -= sign(dir[axis]) * 0.52;
        float dist = length(target);
        if (d >= 0.55) shadowDir = target / max(dist, 1e-5);
        tMax = d < 0.55 ? 0.0002 : max(dist - 0.015, 0.0002);
    } else if (hybridLightKind(light) == HYBRID_LIGHT_KIND_BLOCK_POINT &&
               hybridLightFalloffMode(light) == HYBRID_LIGHT_FALLOFF_FLAME && light.dirShape.w > 0.0) {
        vec3 halfSize = mix(vec3(0.0625), vec3(light.dirShape.w), abs(light.dirShape.xyz));
        vec3 exitT = halfSize / max(abs(dir), vec3(1e-6));
        tMax = max(d - min(exitT.x, min(exitT.y, exitT.z)) - 0.002, 0.0002);
    } else {
        tMax = hybridLocalShadowTMax(d, light.colorRadius.w);
    }
}

#include "world/hybrid/common/ddgi_local_light.glsl"

vec3 ddgiTrace(vec3 origin, vec3 dir, out float distanceHit, out vec3 localBounce, out DdgiReceiver receiver) {
    localBounce = vec3(0);
    receiver = DdgiReceiver(vec3(0), vec3(0), vec3(0));
    DdgiHit hit;
    vec3 n;
    bool found = ddgiGameSurface(origin, dir, DDGI_TRACE_RANGE, DDGI_TRANSPORT, hit, n);
    distanceHit = hit.distanceHit;
    vec3 sunDir = length(skyUBO.sunDirection) > 1e-6 ? normalize(skyUBO.sunDirection) : vec3(0.0, 1.0, 0.0);
    if (!found) {
        if (dir.y < 0.0) return vec3(0.0);
        return hit.transmission * hybridSkyRadiance(dir, skyUBO.baseColor, skyUBO.horizonColor, sunDir,
                                                    skyUBO.skyType, skyUBO.rainGradient, false);
    }
    if (all(lessThanEqual(hit.albedo, vec3(0.0)))) return vec3(0.0);

    vec3 geomN = dot(hit.outwardNormal, dir) > 0.0 ? -hit.outwardNormal : hit.outwardNormal;
    receiver = DdgiReceiver(origin + dir * hit.distanceHit + geomN * 0.015, n, hit.transmission * hit.albedo);
    vec3 pos = origin + dir * hit.distanceHit + geomN * clamp(hybridUBO.jitterAndBias.z, 0.0001, 0.002);
    localBounce = hit.transmission * hybridSanitizeRadiance(hit.albedo * HYBRID_INV_PI * ddgiLocalIrradiance(pos, n));
    bool moon = sunDir.y < -0.04;
    vec3 primary = moon ? -sunDir : sunDir;
    vec3 vis = vec3(0.0);
    if (skyUBO.skyType == 1u && dot(n, primary) > 0.0 && dot(geomN, primary) > 0.0) {
        vis = ddgiVisibility(pos, primary, max(hybridUBO.jitterAndBias.w, 0.001));
    }
    // Emitters already contribute to direct light. Bounce only the reflected diffuse
    // term, excluding self-emission, hemisphere fill and further probe feedback.
    return hit.transmission * hybridShadeSurface(hit.albedo, n, 0.0, sunDir, moon ? vec3(0.0) : vis,
        moon ? vis : vec3(0.0), vec3(0.0), skyUBO.baseColor, skyUBO.horizonColor, skyUBO.skyType, skyUBO.rainGradient,
        worldUBO.sunBrightness, worldUBO.moonBrightness, 1.0, 0.0, 0.0, true, vec4(0.0, 0.0, 0.0, 1.0));
}
