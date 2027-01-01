// Search completed entries only. A reserved slot has no valid sample, but
// still steers other keys to their alternate location on the next frame.
uint findVisCacheSlot(uvec2 h, out HybridVisCacheEntry entry) {
    uint mask = VIS_CLUSTER.visCacheMask;
    uint slot = h.x & mask;
    entry = uVisCache.entries[slot];
    if (entry.keyTag != 0u && entry.keyTag != h.y &&
        (entry.versionEpoch & 0xffffu) == (VIS_CLUSTER.sceneVersion & 0xffffu) &&
        VIS_CLUSTER.frameIndex - entry.lastFrame <= VIS_CLUSTER.visCacheMaxAge) {
        slot = (slot + (h.y | 1u)) & mask;
        entry = uVisCache.entries[slot];
    }
    return slot;
}

// Lighting reads the last completed table. Only the second half of the SSBO
// is writable during this dispatch. All four reductions commute.
void stageVisCacheEntry(uint slot, uint tag, uint versionEpoch, uint mask, vec3 visibility) {
    uint staging = slot + mask + 1u;
    // Track max(tag) and ~min(tag) so we can reserve a real key on collision.
    // sceneVersion is uniform across the dispatch, only the light epoch varies.
    atomicMax(uVisCache.entries[staging].keyTag, tag);
    atomicMax(uVisCache.entries[staging].lastFrame, ~tag);
    atomicOr(uVisCache.entries[staging].versionEpoch, (versionEpoch & 0xffff0000u) | (~versionEpoch >> 16u));

    // Choose one entire RGB sample. Rank by pixel rather than brightness.
    uvec2 pixel = gl_GlobalInvocationID.xy;
    uint rank = hybridHashU32(pixel.x ^ (pixel.y * 0x9e3779b1u) ^ tag);
    uint rgb = hybridPackVisCacheValue(visibility, tag, versionEpoch) & 0x1fffffu;
    atomicMax(uVisCache.entries[staging].packedVisConf, (rank << 21u) | rgb);
}
