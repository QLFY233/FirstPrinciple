// Lighting reads the last completed table. Only the second half of the SSBO
// is writable during this dispatch. All four reductions commute.
void stageVisCacheEntry(uint slot, uint tag, uint versionEpoch, uint mask, vec3 visibility) {
    uint staging = slot + mask + 1u;
    // OR both a key and its inverse so the commit pass detects disagreements.
    // sceneVersion is uniform across the dispatch, only the light epoch varies.
    atomicOr(uVisCache.entries[staging].keyTag, tag);
    atomicOr(uVisCache.entries[staging].lastFrame, ~tag);
    atomicOr(uVisCache.entries[staging].versionEpoch, (versionEpoch & 0xffff0000u) | (~versionEpoch >> 16u));

    // Choose one entire RGB sample. Rank by pixel rather than brightness.
    uvec2 pixel = gl_GlobalInvocationID.xy;
    uint rank = hybridHashU32(pixel.x ^ (pixel.y * 0x9e3779b1u) ^ tag);
    uint rgb = hybridPackVisCacheValue(visibility, tag, versionEpoch) & 0x1fffffu;
    atomicMax(uVisCache.entries[staging].packedVisConf, (rank << 21u) | rgb);
}
