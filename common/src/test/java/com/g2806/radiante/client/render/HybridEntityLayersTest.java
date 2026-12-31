package com.g2806.radiante.client.render;

import static org.junit.jupiter.api.Assertions.assertEquals;

import org.junit.jupiter.api.Test;

class HybridEntityLayersTest {
    @Test
    void onlySlimeShellMovesToForwardPass() {
        assertEquals("hybrid_slime_shell",
            HybridEntityLayers.slimeGroup("Entity", PBRVertexWriter.ALPHA_MODE_TRANSPARENT));
        assertEquals("Entity", HybridEntityLayers.slimeGroup("Entity", PBRVertexWriter.ALPHA_MODE_CUTOUT));
        assertEquals("Entity", HybridEntityLayers.slimeGroup("Entity", PBRVertexWriter.ALPHA_MODE_OPAQUE));
        assertEquals("text", HybridEntityLayers.slimeGroup("text", PBRVertexWriter.ALPHA_MODE_TRANSPARENT));
    }

    @Test
    void particlesNeverCastInHybridAndOnlyNonGlowingQuadsCastInOtherRenderers() {
        for (int glowing : new int[]{0, 4, 8}) {
            assertEquals(8, HybridEntityLayers.nonCastingVertices(true, 8, glowing));
            assertEquals(glowing, HybridEntityLayers.nonCastingVertices(false, 8, glowing));
        }
    }
}
