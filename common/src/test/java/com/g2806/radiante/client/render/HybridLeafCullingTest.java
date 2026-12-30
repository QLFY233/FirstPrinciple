package com.g2806.radiante.client.render;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertTrue;

import java.util.HashMap;
import java.util.Map;
import org.junit.jupiter.api.Test;

/** Unit tests for Hybrid's fixed two-layer leaf canopy culling rules. */
class HybridLeafCullingTest {

    private static final int[] DX = {0, 0, 0, 0, -1, 1};
    private static final int[] DY = {-1, 1, 0, 0, 0, 0};
    private static final int[] DZ = {0, 0, -1, 1, 0, 0};

    private static final int[][] AXES = {
        {HybridLeafCulling.DOWN, HybridLeafCulling.UP},
        {HybridLeafCulling.NORTH, HybridLeafCulling.SOUTH},
        {HybridLeafCulling.WEST, HybridLeafCulling.EAST},
    };

    private record KeptFace(int planeX, int planeY, int planeZ, int axis, boolean positive, boolean doubleSided) {
    }

    private enum TestBlock {
        AIR, LOG, GLASS, STONE, LEAF
    }

    private static int axisOf(int dir) {
        return dir / 2;
    }

    private static int[] masksFor(boolean[][][] leaves, int x, int y, int z) {
        int neighbor = 0;
        int front2 = 0;
        for (int dir = 0; dir < 6; dir++) {
            int nx = x + DX[dir];
            int ny = y + DY[dir];
            int nz = z + DZ[dir];
            if (isLeaf(leaves, nx, ny, nz)) {
                neighbor |= 1 << dir;
                if (isLeaf(leaves, x + 2 * DX[dir], y + 2 * DY[dir], z + 2 * DZ[dir])) {
                    front2 |= 1 << dir;
                }
            }
        }
        return new int[] {neighbor, front2};
    }

    private static boolean isLeaf(boolean[][][] leaves, int x, int y, int z) {
        if (x < 0 || y < 0 || z < 0 || x >= leaves.length || y >= leaves[0].length || z >= leaves[0][0].length) {
            return false;
        }
        return leaves[x][y][z];
    }

    /**
     * Simulates compiling a 1D run of {@code thickness} contiguous leaf blocks along each axis and returns the kept
     * faces keyed by their world plane coordinate along that axis.
     */
    private static Map<Integer, KeptFace> keptFacesAlongAxis(int thickness, int axis) {
        int negDir = AXES[axis][0];
        int posDir = AXES[axis][1];
        boolean[] line = new boolean[thickness + 4];
        int start = 2;
        for (int i = 0; i < thickness; i++) {
            line[start + i] = true;
        }
        Map<Integer, KeptFace> kept = new HashMap<>();
        for (int i = 0; i < thickness; i++) {
            int idx = start + i;
            boolean negBack = line[idx + 1];
            boolean negFront = line[idx - 1];
            boolean negFront2 = line[idx - 2];
            int neighborMask = (negFront ? (1 << negDir) : 0) | (negBack ? (1 << posDir) : 0);
            int front2Mask = (negFront2 ? (1 << negDir) : 0) | (line[idx + 2] ? (1 << posDir) : 0);
            int cull = HybridLeafCulling.cullMask(neighborMask, front2Mask);
            int dbl = HybridLeafCulling.doubleSidedMask(neighborMask, front2Mask);
            assertEquals(0, cull & dbl, "a culled face must never be marked double-sided");

            if ((cull & (1 << negDir)) == 0) {
                int plane = i;
                KeptFace face = new KeptFace(axis == 2 ? plane : 0, axis == 0 ? plane : 0, axis == 1 ? plane : 0,
                    axis, false, (dbl & (1 << negDir)) != 0);
                assertFalse(kept.containsKey(plane), "duplicate coplanar face at plane " + plane);
                kept.put(plane, face);
            }
            if ((cull & (1 << posDir)) == 0) {
                int plane = i + 1;
                KeptFace face = new KeptFace(axis == 2 ? plane : 0, axis == 0 ? plane : 0, axis == 1 ? plane : 0,
                    axis, true, (dbl & (1 << posDir)) != 0);
                assertFalse(kept.containsKey(plane), "duplicate coplanar face at plane " + plane);
                kept.put(plane, face);
            }
        }
        return kept;
    }

    @Test
    void singleThickKeepsOnlyOuterFaces() {
        for (int axis = 0; axis < 3; axis++) {
            Map<Integer, KeptFace> kept = keptFacesAlongAxis(1, axis);
            assertEquals(2, kept.size(), "thickness 1 keeps 2 outer faces and 0 internal faces");
            assertFalse(kept.get(0).doubleSided());
            assertFalse(kept.get(0).positive());
            assertFalse(kept.get(1).doubleSided());
            assertTrue(kept.get(1).positive());
        }
    }

    @Test
    void twoThickSharesSingleDoubleSidedMiddlePlane() {
        for (int axis = 0; axis < 3; axis++) {
            Map<Integer, KeptFace> kept = keptFacesAlongAxis(2, axis);
            assertEquals(3, kept.size(), "thickness 2 keeps 2 outer faces + exactly 1 shared middle face");
            assertFalse(kept.get(0).doubleSided());
            assertTrue(kept.get(1).doubleSided(), "middle plane must be rendered double-sided");
            assertTrue(kept.get(1).positive(), "canonical shared face belongs to positive axis direction");
            assertFalse(kept.get(2).doubleSided());
        }
    }

    @Test
    void threeThickKeepsOuterAndTwoDistinctSecondLayerFaces() {
        for (int axis = 0; axis < 3; axis++) {
            Map<Integer, KeptFace> kept = keptFacesAlongAxis(3, axis);
            assertEquals(4, kept.size(), "thickness 3 keeps 2 outer faces + 2 non-coplanar second-layer faces");
            assertFalse(kept.get(0).positive());
            assertFalse(kept.get(0).doubleSided());
            assertFalse(kept.get(1).positive(), "left second-layer face points outward (-d)");
            assertFalse(kept.get(1).doubleSided());
            assertTrue(kept.get(2).positive(), "right second-layer face points outward (+d)");
            assertFalse(kept.get(2).doubleSided());
            assertTrue(kept.get(3).positive());
            assertFalse(kept.get(3).doubleSided());
        }
    }

    @Test
    void fourAndDeeperCullAllInteriorPlanesBeyondSecondLayer() {
        for (int thickness : new int[] {4, 5, 8, 16}) {
            for (int axis = 0; axis < 3; axis++) {
                Map<Integer, KeptFace> kept = keptFacesAlongAxis(thickness, axis);
                assertEquals(4, kept.size(), "thickness " + thickness + " keeps only outer + second layer per side");
                assertTrue(kept.containsKey(0));
                assertTrue(kept.containsKey(1));
                assertTrue(kept.containsKey(thickness - 1));
                assertTrue(kept.containsKey(thickness));
                assertFalse(kept.get(1).positive());
                assertTrue(kept.get(thickness - 1).positive());
                for (KeptFace face : kept.values()) {
                    assertFalse(face.doubleSided());
                }
            }
        }
    }

    @Test
    void mixedNonLeafNeighborsActAsOuterBoundaries() {
        TestBlock[] row = {TestBlock.LOG, TestBlock.LEAF, TestBlock.LEAF, TestBlock.GLASS};
        // Log | Leaf | Leaf | Glass is a 2-thick leaf run: positive face kept double-sided, negative face culled.
        boolean leftBack = row[0] == TestBlock.LEAF;
        boolean leftFront = row[2] == TestBlock.LEAF;
        boolean leftFront2 = row[3] == TestBlock.LEAF;
        assertFalse(HybridLeafCulling.shouldCullFace(leftBack, leftFront, leftFront2, true));
        assertTrue(HybridLeafCulling.isSharedTwoThickFace(leftBack, leftFront, leftFront2, true));

        boolean rightBack = row[3] == TestBlock.LEAF;
        boolean rightFront = row[1] == TestBlock.LEAF;
        boolean rightFront2 = row[0] == TestBlock.LEAF;
        assertTrue(HybridLeafCulling.shouldCullFace(rightBack, rightFront, rightFront2, false));
        assertFalse(HybridLeafCulling.isSharedTwoThickFace(rightBack, rightFront, rightFront2, false));

        // Leaf adjacent to log/stone/air on the front side always keeps its outer face.
        for (TestBlock nonLeaf : new TestBlock[] {TestBlock.AIR, TestBlock.LOG, TestBlock.GLASS, TestBlock.STONE}) {
            boolean front = nonLeaf == TestBlock.LEAF;
            assertFalse(HybridLeafCulling.shouldCullFace(true, front, true, true));
            assertFalse(HybridLeafCulling.shouldCullFace(true, front, true, false));
            assertFalse(HybridLeafCulling.isSharedTwoThickFace(true, front, true, true));
            assertFalse(HybridLeafCulling.isSharedTwoThickFace(true, front, true, false));
        }
    }

    @Test
    void cullAndDoubleSidedAreAlwaysDisjoint() {
        boolean[] bools = {false, true};
        for (boolean back : bools) {
            for (boolean front : bools) {
                for (boolean front2 : bools) {
                    for (boolean pos : bools) {
                        boolean cull = HybridLeafCulling.shouldCullFace(back, front, front2, pos);
                        boolean dbl = HybridLeafCulling.isSharedTwoThickFace(back, front, front2, pos);
                        assertFalse(cull && dbl,
                            "back=" + back + " front=" + front + " front2=" + front2 + " pos=" + pos);
                        if (!front) {
                            assertFalse(cull, "outer face must always be kept");
                            assertFalse(dbl, "outer face is never a shared two-thick face");
                        }
                    }
                }
            }
        }
    }

    @Test
    void crossSectionBoundaryAndDirectionSymmetryHold() {
        // Place a 3D canopy spanning x in [14..18] (straddling section boundary x=16), y in [15..16] (straddling y=16),
        // and z in [13..17] (straddling z=16). Verify zero coplanar duplicate faces and identical results across
        // section boundaries.
        boolean[][][] world = new boolean[32][32][32];
        for (int x = 14; x <= 18; x++) {
            for (int y = 15; y <= 16; y++) {
                for (int z = 13; z <= 17; z++) {
                    world[x][y][z] = true;
                }
            }
        }
        Map<String, KeptFace> planes = new HashMap<>();
        int doubleSidedCount = 0;
        for (int x = 0; x < 32; x++) {
            for (int y = 0; y < 32; y++) {
                for (int z = 0; z < 32; z++) {
                    if (!world[x][y][z]) {
                        continue;
                    }
                    int[] masks = masksFor(world, x, y, z);
                    int cull = HybridLeafCulling.cullMask(masks[0], masks[1]);
                    int dbl = HybridLeafCulling.doubleSidedMask(masks[0], masks[1]);
                    assertEquals(0, cull & dbl);
                    for (int dir = 0; dir < 6; dir++) {
                        int bit = 1 << dir;
                        if ((cull & bit) != 0) {
                            continue;
                        }
                        int px = x + (DX[dir] > 0 ? 1 : 0);
                        int py = y + (DY[dir] > 0 ? 1 : 0);
                        int pz = z + (DZ[dir] > 0 ? 1 : 0);
                        int axis = axisOf(dir);
                        boolean pos = HybridLeafCulling.isPositive(dir);
                        boolean isDbl = (dbl & bit) != 0;
                        if (isDbl) {
                            doubleSidedCount++;
                        }
                        String key = px + "," + py + "," + pz + ":" + axis;
                        KeptFace face = new KeptFace(px, py, pz, axis, pos, isDbl);
                        KeptFace prev = planes.put(key, face);
                        assertEquals(null, prev, "duplicate face at " + key);
                    }
                }
            }
        }
        // Y has thickness 2 across all 5x5 = 25 columns -> exactly 25 double-sided shared middle faces at y=16.
        assertEquals(25, doubleSidedCount);
        // X (thickness 5) keeps 4 planes * (2 * 5) = 40 faces.
        // Y (thickness 2) keeps 3 planes * (5 * 5) = 75 faces.
        // Z (thickness 5) keeps 4 planes * (5 * 2) = 40 faces.
        assertEquals(40 + 75 + 40, planes.size());
    }
}
