package com.g2806.radiante.client.render;

/**
 * Pure, zero-allocation decision logic for Hybrid's fixed two-layer leaf canopy culling.
 *
 * <p>Evaluated per leaf block along each of the six cardinal directions during section compilation, independent of
 * player position, view angle, or distance:
 * <ul>
 *   <li>Outer leaf faces (where the immediate neighbor is not leaves) are always kept.</li>
 *   <li>Shared faces between adjacent leaf blocks are kept when they form the second layer seen from the front side
 *       (the distance-2 neighbor is not leaves).</li>
 *   <li>When a leaf run along an axis is exactly two blocks thick (neither the block behind nor the distance-2 block
 *       ahead is leaves), both opposite second-layer faces lie on the same world plane. Only the positive-axis face
 *       is kept and marked double-sided so neither geometry nor shadows are duplicated.</li>
 *   <li>All deeper shared leaf faces are culled.</li>
 * </ul>
 */
final class HybridLeafCulling {

    /** Bit indices matching {@code net.minecraft.core.Direction.ordinal()}. */
    static final int DOWN = 0;
    static final int UP = 1;
    static final int NORTH = 2;
    static final int SOUTH = 3;
    static final int WEST = 4;
    static final int EAST = 5;

    private HybridLeafCulling() {
    }

    static int opposite(int dir) {
        return dir ^ 1;
    }

    static boolean isPositive(int dir) {
        return (dir & 1) != 0;
    }

    /**
     * Returns {@code true} if a leaf block's face along the queried direction should be culled.
     *
     * @param backIsLeaves whether the neighbor in the opposite direction is leaves
     * @param frontIsLeaves whether the immediate neighbor in the face direction is leaves
     * @param front2IsLeaves whether the neighbor two blocks away in the face direction is leaves
     * @param positiveDirection whether the face direction is positive along its axis (+X, +Y, or +Z)
     */
    static boolean shouldCullFace(boolean backIsLeaves, boolean frontIsLeaves, boolean front2IsLeaves,
        boolean positiveDirection) {
        if (!frontIsLeaves) {
            return false;
        }
        if (front2IsLeaves) {
            return true;
        }
        return !backIsLeaves && !positiveDirection;
    }

    /**
     * Returns {@code true} if a leaf block's face is the canonical single shared plane of a two-block-thick leaf run
     * along its axis, which must be rendered double-sided so it stays visible from both sides.
     */
    static boolean isSharedTwoThickFace(boolean backIsLeaves, boolean frontIsLeaves, boolean front2IsLeaves,
        boolean positiveDirection) {
        return frontIsLeaves && !backIsLeaves && !front2IsLeaves && positiveDirection;
    }

    /**
     * Computes the 6-bit cull mask for a leaf block from 6-bit immediate ({@code neighborLeavesMask}) and distance-2
     * ({@code front2LeavesMask}) leaf neighbor masks.
     */
    static int cullMask(int neighborLeavesMask, int front2LeavesMask) {
        int mask = 0;
        for (int dir = 0; dir < 6; dir++) {
            int bit = 1 << dir;
            if ((neighborLeavesMask & bit) == 0) {
                continue;
            }
            boolean back = (neighborLeavesMask & (1 << opposite(dir))) != 0;
            boolean front2 = (front2LeavesMask & bit) != 0;
            if (shouldCullFace(back, true, front2, isPositive(dir))) {
                mask |= bit;
            }
        }
        return mask;
    }

    /**
     * Computes the 6-bit double-sided mask for a leaf block from 6-bit immediate ({@code neighborLeavesMask}) and
     * distance-2 ({@code front2LeavesMask}) leaf neighbor masks. Every set bit corresponds to a kept face.
     */
    static int doubleSidedMask(int neighborLeavesMask, int front2LeavesMask) {
        int mask = 0;
        for (int dir = 0; dir < 6; dir++) {
            int bit = 1 << dir;
            if ((neighborLeavesMask & bit) == 0) {
                continue;
            }
            boolean back = (neighborLeavesMask & (1 << opposite(dir))) != 0;
            boolean front2 = (front2LeavesMask & bit) != 0;
            if (isSharedTwoThickFace(back, true, front2, isPositive(dir))) {
                mask |= bit;
            }
        }
        return mask;
    }
}
