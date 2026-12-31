package com.g2806.radiante.client.render;

/** Raster group names consumed by HybridModule. Never send these to the PT or Flux hit group table. */
final class HybridEntityLayers {
    static final String PARTICLE = "hybrid_particle";

    private HybridEntityLayers() {
    }

    static int nonCastingVertices(boolean hybrid, int total, int glowing) {
        return hybrid ? total : glowing;
    }

    static String slimeGroup(String group, int alphaMode) {
        // Text modes share the alpha field. Keep name tags and other specialised groups intact.
        return group.equals("Entity") && alphaMode == PBRVertexWriter.ALPHA_MODE_TRANSPARENT
            ? "hybrid_slime_shell" : group;
    }
}
