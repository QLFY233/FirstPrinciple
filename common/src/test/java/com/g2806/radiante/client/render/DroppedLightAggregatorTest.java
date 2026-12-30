package com.g2806.radiante.client.render;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertTrue;

import org.junit.jupiter.api.Test;

/** Unit tests for Hybrid's dropped-item local light aggregator (pure Java, no Minecraft bootstrap required). */
class DroppedLightAggregatorTest {

    private static final float TORCH = DroppedLightAggregator.TORCH_BASE_STRENGTH;
    private static final float RADIUS = 0.115f;

    @Test
    void sameBlockItemsMergeIntoSingleGroupWithCappedSaturationAndIgnoreStackCount() {
        DroppedLightAggregator agg = new DroppedLightAggregator();

        // 1 item in block (10, 64, -5): baseline strength (1.0x), independent of whether stackCount is 1 or 64.
        agg.beginFrame(0.0, 64.0, 0.0);
        agg.addItem(100, 10.3, 64.0, -4.7, 255, 127, 76, TORCH, RADIUS);
        agg.resolve();

        assertEquals(1, agg.lastRawCount());
        assertEquals(1, agg.lastGroupCount());
        assertEquals(1, agg.lastEmittedCount());
        assertEquals(0, agg.lastOverflowCount());
        DroppedLightAggregator.EmittedProxy single = agg.proxyForEntity(100);
        assertNotNull(single);
        assertEquals(TORCH, single.strength(), 1e-5f);
        assertEquals(1, single.memberCount());

        // Simulating stackCount=64 yields identical input (aggregator never multiplies by stack count).
        float expectedSingle = DroppedLightAggregator.saturatedStrength(TORCH, 1);
        assertEquals(TORCH, expectedSingle, 1e-6f);

        // 16 items in the same block: 1 group, capped at 1.20x TORCH_BASE_STRENGTH.
        agg.beginFrame(0.0, 64.0, 0.0);
        for (int i = 0; i < 16; i++) {
            agg.addItem(200 + i, 10.1 + (i % 4) * 0.2, 64.0, -4.9 + (i / 4) * 0.2, 255, 127, 76, TORCH, RADIUS);
        }
        agg.resolve();

        assertEquals(16, agg.lastRawCount());
        assertEquals(1, agg.lastGroupCount());
        assertEquals(1, agg.lastEmittedCount());
        assertEquals(0, agg.lastOverflowCount());
        DroppedLightAggregator.EmittedProxy group16 = agg.emittedProxies().get(0);
        assertEquals(16, group16.memberCount());
        assertEquals(TORCH * 1.20f, group16.strength(), 1e-5f);

        // 128 items in the same block: still 1 group, strictly capped at 1.20x (identical to 16).
        agg.beginFrame(0.0, 64.0, 0.0);
        for (int i = 0; i < 128; i++) {
            agg.addItem(1000 + i, 10.05 + (i % 8) * 0.1, 64.0, -4.95 + ((i / 8) % 8) * 0.1, 255, 127, 76, TORCH,
                RADIUS);
        }
        agg.resolve();

        assertEquals(128, agg.lastRawCount());
        assertEquals(1, agg.lastGroupCount());
        assertEquals(1, agg.lastEmittedCount());
        assertEquals(0, agg.lastOverflowCount());
        DroppedLightAggregator.EmittedProxy group128 = agg.emittedProxies().get(0);
        assertEquals(128, group128.memberCount());
        assertEquals(TORCH * 1.20f, group128.strength(), 1e-5f);
        assertTrue(group128.strength() <= DroppedLightAggregator.MAX_PROXY_STRENGTH + 1e-6f);

        // Verify gentle intermediate logarithmic steps (2 -> 1.08x, 4 -> 1.16x).
        assertEquals(TORCH * 1.08f, DroppedLightAggregator.saturatedStrength(TORCH, 2), 1e-5f);
        assertEquals(TORCH * 1.16f, DroppedLightAggregator.saturatedStrength(TORCH, 4), 1e-5f);
    }

    @Test
    void adjacentBlocksNeverMergeAcrossWalls() {
        DroppedLightAggregator agg = new DroppedLightAggregator();
        agg.beginFrame(0.0, 64.0, 0.0);

        // Two torches only 0.02 blocks apart across the x=10 block boundary (e.g. opposite sides of a thin wall).
        agg.addItem(1, 9.99, 64.0, 5.5, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(2, 10.01, 64.0, 5.5, 255, 127, 76, TORCH, RADIUS);
        // Negative coordinate boundary check: -0.01 (floor -1) vs +0.01 (floor 0).
        agg.addItem(3, -0.01, 64.0, 5.5, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(4, 0.01, 64.0, 5.5, 255, 127, 76, TORCH, RADIUS);
        agg.resolve();

        assertEquals(4, agg.lastRawCount());
        assertEquals(4, agg.lastGroupCount());
        assertEquals(4, agg.lastEmittedCount());
        assertNotNull(agg.proxyForEntity(1));
        assertNotNull(agg.proxyForEntity(2));
        assertNotNull(agg.proxyForEntity(3));
        assertNotNull(agg.proxyForEntity(4));
        assertNotEquals(agg.proxyForEntity(1).key(), agg.proxyForEntity(2).key());
        assertNotEquals(agg.proxyForEntity(3).key(), agg.proxyForEntity(4).key());
    }

    @Test
    void differentColoursInSameBlockStaySeparateBuckets() {
        DroppedLightAggregator agg = new DroppedLightAggregator();
        agg.beginFrame(0.0, 64.0, 0.0);

        // Regular torch (warm orange) vs Soul torch (cyan) in the exact same block (3, 64, 3).
        agg.addItem(10, 3.4, 64.0, 3.4, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(11, 3.6, 64.0, 3.6, 0, 255, 255, TORCH, RADIUS);
        agg.resolve();

        assertEquals(2, agg.lastRawCount());
        assertEquals(2, agg.lastGroupCount());
        assertEquals(2, agg.lastEmittedCount());
        assertNotNull(agg.proxyForEntity(10));
        assertNotNull(agg.proxyForEntity(11));
        assertNotEquals(agg.proxyForEntity(10).key().colorBucket(), agg.proxyForEntity(11).key().colorBucket());
    }

    @Test
    void representativeIdStaysStableAndProxyIgnoresBobbingJitter() {
        DroppedLightAggregator agg = new DroppedLightAggregator();

        // Frame 1: entity 50 and 60 in block (2, 64, 2) -> smallest entityId 50 becomes representative.
        agg.beginFrame(0.0, 64.0, 0.0);
        agg.addItem(60, 2.7, 64.0, 2.7, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(50, 2.3, 64.0, 2.3, 255, 127, 76, TORCH, RADIUS);
        agg.resolve();

        DroppedLightAggregator.EmittedProxy frame1 = agg.proxyForEntity(50);
        assertNotNull(frame1);
        assertNull(agg.proxyForEntity(60));
        assertEquals(2.3, frame1.x(), 1e-9);
        assertEquals(64.25, frame1.y(), 1e-9);
        assertEquals(2.3, frame1.z(), 1e-9);

        // Frame 2: a lower entityId (10) drops into the same block; previous representative 50 is still alive so it stays!
        // Because addItem takes physics coordinates (never render bobbing Y), proxy Y remains locked at 64.25.
        agg.beginFrame(0.0, 64.0, 0.0);
        agg.addItem(10, 2.1, 64.0, 2.1, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(50, 2.3, 64.0, 2.3, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(60, 2.7, 64.0, 2.7, 255, 127, 76, TORCH, RADIUS);
        agg.resolve();

        DroppedLightAggregator.EmittedProxy frame2 = agg.proxyForEntity(50);
        assertNotNull(frame2, "previous representative must be retained while alive in the same group");
        assertNull(agg.proxyForEntity(10));
        assertEquals(2.3, frame2.x(), 1e-9);
        assertEquals(64.25, frame2.y(), 1e-9);
        assertEquals(2.3, frame2.z(), 1e-9);
        assertEquals(3, frame2.memberCount());

        // Frame 3: representative 50 is picked up -> smallest remaining entityId (10) immediately takes over.
        agg.beginFrame(0.0, 64.0, 0.0);
        agg.addItem(10, 2.1, 64.0, 2.1, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(60, 2.7, 64.0, 2.7, 255, 127, 76, TORCH, RADIUS);
        agg.resolve();

        assertNull(agg.proxyForEntity(50));
        assertNotNull(agg.proxyForEntity(10));
        assertEquals(64.25, agg.proxyForEntity(10).y(), 1e-9);
    }

    @Test
    void enforcesMaxQuota32TracksOverflowAndAppliesHysteresisAdvantage() {
        DroppedLightAggregator agg = new DroppedLightAggregator();

        // Frame 1: 31 close groups (distance <= 4.95), 1 group at distance 10.0 (id=100), and 8 farther groups (12..19).
        agg.beginFrame(0.0, 64.25, 0.0);
        for (int i = 0; i < 31; i++) {
            int bx = (i % 6) - 2;
            int bz = (i / 6) - 2;
            agg.addItem(i + 1, bx + 0.5, 64.0, bz + 0.5, 255, 127, 76, TORCH, RADIUS);
        }
        // 32nd group (id=100) at distance 10.0 (selected on Frame 1).
        agg.addItem(100, 10.0, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        // 8 farther groups (ids 201..208) at distances 12.0..19.0 (overflow on Frame 1).
        for (int j = 0; j < 8; j++) {
            agg.addItem(201 + j, 12.0 + j, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        }
        agg.resolve();

        assertEquals(40, agg.lastRawCount());
        assertEquals(40, agg.lastGroupCount());
        assertEquals(DroppedLightAggregator.MAX_DROPPED_PROXIES, agg.lastEmittedCount());
        assertEquals(8, agg.lastOverflowCount());
        assertNotNull(agg.proxyForEntity(100), "32nd closest group must be emitted on frame 1");
        assertNull(agg.proxyForEntity(201), "33rd group must overflow on frame 1");

        // Frame 2: contender (id=201) moves to distance 9.5 (< 10.0), still > 10.0 * 0.92 = 9.2 -> group 100 MUST win via 0.92x hysteresis!
        agg.beginFrame(0.0, 64.25, 0.0);
        for (int i = 0; i < 31; i++) {
            int bx = (i % 6) - 2;
            int bz = (i / 6) - 2;
            agg.addItem(i + 1, bx + 0.5, 64.0, bz + 0.5, 255, 127, 76, TORCH, RADIUS);
        }
        agg.addItem(100, 10.0, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(201, 9.5, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        for (int j = 1; j < 8; j++) {
            agg.addItem(201 + j, 12.0 + j, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        }
        agg.resolve();

        assertEquals(32, agg.lastEmittedCount());
        assertEquals(8, agg.lastOverflowCount());
        assertNotNull(agg.proxyForEntity(100), "previously selected group should hold its slot at 10.0 vs 9.5 (0.92x hysteresis -> 9.2)");
        assertNull(agg.proxyForEntity(201));

        // Frame 3: contender (id=201) moves to distance 8.9 (< 9.2) -> beats hysteresis and replaces group 100!
        agg.beginFrame(0.0, 64.25, 0.0);
        for (int i = 0; i < 31; i++) {
            int bx = (i % 6) - 2;
            int bz = (i / 6) - 2;
            agg.addItem(i + 1, bx + 0.5, 64.0, bz + 0.5, 255, 127, 76, TORCH, RADIUS);
        }
        agg.addItem(100, 10.0, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        agg.addItem(201, 8.9, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        for (int j = 1; j < 8; j++) {
            agg.addItem(201 + j, 12.0 + j, 64.0, 0.0, 255, 127, 76, TORCH, RADIUS);
        }
        agg.resolve();

        assertEquals(32, agg.lastEmittedCount());
        assertEquals(8, agg.lastOverflowCount());
        assertNotNull(agg.proxyForEntity(201), "contender closer than 0.92x must take the slot");
        assertNull(agg.proxyForEntity(100));
    }

    @Test
    void pickingUpLastItemZeroesOutImmediatelyOnNextFrame() {
        DroppedLightAggregator agg = new DroppedLightAggregator();

        agg.beginFrame(0.0, 64.0, 0.0);
        agg.addItem(77, 1.5, 64.0, 1.5, 255, 127, 76, TORCH, RADIUS);
        agg.resolve();
        assertEquals(1, agg.lastEmittedCount());
        assertTrue(agg.isManagedEntity(77));
        assertNotNull(agg.proxyForEntity(77));

        // Next frame: item 77 was picked up -> zero proxies, zero ghosting on the very first frame.
        agg.beginFrame(0.0, 64.0, 0.0);
        agg.resolve();
        assertEquals(0, agg.lastRawCount());
        assertEquals(0, agg.lastGroupCount());
        assertEquals(0, agg.lastEmittedCount());
        assertEquals(0, agg.lastOverflowCount());
        assertTrue(agg.emittedProxies().isEmpty());
        assertFalse(agg.isManagedEntity(77));
        assertNull(agg.proxyForEntity(77));
    }
}
