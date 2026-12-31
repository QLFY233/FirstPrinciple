bool ddgiClosest(vec3 origin, vec3 dir, float maxT, out float distanceHit, out vec3 outwardNormal) {
    DdgiHit hit;
    bool found = ddgiFindSurface(origin, dir, maxT, DDGI_OCCUPANCY, hit);
    distanceHit = hit.distanceHit;
    outwardNormal = hit.outwardNormal;
    return found;
}

vec3 ddgiVisibility(vec3 origin, vec3 dir, float maxT) {
    DdgiHit hit;
    if (ddgiFindSurface(origin, dir, maxT, DDGI_SHADOW, hit)) return vec3(0.0);
    return hit.transmission;
}

// Screen-space clusters cover primary visibility only. A probe ray can hit an unmarked
// depth slice or a surface behind the camera even when there are active lights nearby.
bool ddgiLightCluster(vec3 pos, out HybridCluster cluster) {
    vec4 clip = ddgiViewProj() * vec4(pos, 1.0);
    if (clip.w <= 0.0 || any(greaterThanEqual(abs(clip.xy), vec2(clip.w)))) return false;
    float depth = -(DDGI_CLUSTER.rasterView * vec4(pos, 1.0)).z;
    if (depth < DDGI_CLUSTER.zNear || depth > DDGI_CLUSTER.zFar) return false;
    vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
    uvec2 tile = uvec2(uv * vec2(DDGI_CLUSTER.screenWidth, DDGI_CLUSTER.screenHeight)) / HYBRID_CLUSTER_TILE_SIZE;
    if (tile.x >= DDGI_CLUSTER.gridX || tile.y >= DDGI_CLUSTER.gridY || DDGI_CLUSTER.gridZ == 0u) return false;
    uint slice = hybridClusterSliceFromDepth(depth, DDGI_CLUSTER.zNear, DDGI_CLUSTER.logDepthScale,
                                             DDGI_CLUSTER.logDepthBias, DDGI_CLUSTER.gridZ);
    cluster = DDGI_CLUSTERS[(slice * DDGI_CLUSTER.gridY + tile.y) * DDGI_CLUSTER.gridX + tile.x];
    return cluster.count > 0u && cluster.count <= HYBRID_CLUSTER_MAX_LIGHTS;
}

vec3 ddgiLocalIrradiance(vec3 pos, vec3 normal) {
    uint count = min(DDGI_CLUSTER.activeLightCount, HYBRID_MAX_ACTIVE_LIGHTS);
    if (count == 0u || DDGI_CLUSTER.maxLocalRaysPerPx == 0u) return vec3(0.0);

    HybridCluster cluster;
    bool clustered = count > HYBRID_CLUSTER_MAX_LIGHTS && ddgiLightCluster(pos, cluster);
    uint candidates = clustered ? cluster.count : min(count, HYBRID_CLUSTER_MAX_LIGHTS);
    // Outside a populated cluster, rotate through a bounded subset of the M4 active list.
    uint first = count <= HYBRID_CLUSTER_MAX_LIGHTS ? 0u :
        hybridHashU32(gl_GlobalInvocationID.x ^ (gl_GlobalInvocationID.y * 0x9e3779b9u) ^ DDGI_CLUSTER.frameIndex) % count;
    float bestScore = 0.0;
    vec3 best = vec3(0.0);
    vec3 bestDir = vec3(0.0);
    float bestT = 0.0;
    for (uint i = 0u; i < candidates; ++i) {
        uint idx = clustered ? hybridUnpackClusterLightIndex(cluster.packedIdx, i) : (first + i) % count;
        if (idx >= count) continue;
        HybridLocalLight light = DDGI_LIGHTS[idx];
        vec3 delta = light.posRange.xyz - pos;
        float d = length(delta);
        if (d < 1e-4 || d >= light.posRange.w) continue;
        vec3 dir = delta / d;
        float cosine = dot(normal, dir);
        if (cosine <= 0.0) continue;
        float gain = cosine * hybridEvalLightEmitterDir(light, dir) * hybridLightRangeFade(d, light.posRange.w)
                   * hybridEvalLightFalloff(hybridLightFalloffMode(light), d, light.colorRadius.w);
        vec3 incident = max(light.colorRadius.rgb, vec3(0.0)) * gain;
        float score = hybridLocalLuma(incident) * max(light.priorityBias, 1e-3);
        if (score > bestScore) {
            bestScore = score;
            best = incident;
            ddgiLightRay(light, dir, d, bestDir, bestT);
        }
    }
    if (bestScore <= 0.0) return vec3(0.0);
    return best * ddgiVisibility(pos, bestDir, bestT);
}
