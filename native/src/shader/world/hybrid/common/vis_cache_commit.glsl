#include "world/hybrid/common/hybrid_local_light.glsl"

layout(local_size_x = 64) in;
layout(std140, set = 0, binding = CLUSTER_BINDING) uniform HybridClusterUBOBlock {
#include "world/hybrid/common/cluster_ubo_fields.glsl"
} uCluster;
layout(std430, set = 0, binding = CACHE_BINDING) buffer HybridVisCacheBuffer {
    HybridVisCacheEntry entries[];
} uVisCache;

void main() {
    uint slot = gl_GlobalInvocationID.x;
    if (slot > uCluster.visCacheMask) return;
    uint staging = slot + uCluster.visCacheMask + 1u;
    HybridVisCacheEntry pending = uVisCache.entries[staging];
    if (pending.keyTag == 0u) return;

    // Publish only if all writers agree on both the key and the light epoch.
    uint epoch = pending.versionEpoch >> 16u;
    if (pending.lastFrame == ~pending.keyTag && (pending.versionEpoch & 0xffffu) == (~epoch & 0xffffu)) {
        uint version = hybridVisCacheVersionEpoch(uCluster.sceneVersion, epoch);
        uint checksum = hybridVisCacheChecksum10(pending.keyTag, version);
        uint value = (pending.packedVisConf & 0x1fffffu) | (1u << 21u) | (checksum << 22u);
        uVisCache.entries[slot] = HybridVisCacheEntry(pending.keyTag, value, uCluster.frameIndex, version);
    } else {
        // Reserve one deterministic winner, never a mixed visibility sample.
        // The zero valid bit keeps it a miss until a fresh trace is published.
        uVisCache.entries[slot] = HybridVisCacheEntry(pending.keyTag, 0u, uCluster.frameIndex,
                                                      uCluster.sceneVersion & 0xffffu);
    }
    uVisCache.entries[staging] = HybridVisCacheEntry(0u, 0u, 0u, 0u);
}
