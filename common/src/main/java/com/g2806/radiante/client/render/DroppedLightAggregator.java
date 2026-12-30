package com.g2806.radiante.client.render;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Pure-logic Hybrid aggregator for glowing dropped {@code ItemEntity} stacks.
 *
 * <p>Instead of letting dozens or hundreds of dropped torches / glowstone stacks in a single block flood the local
 * lighting budget or jitter with the item bobbing animation, items are grouped strictly per
 * {@code (floor(x), floor(y), floor(z), rgb332)} cell so lights never merge across block walls or mix distinct hues.
 * Each group picks one live representative entity (retaining the previous frame's representative whenever it is still
 * present in the same group), anchors its proxy light at the stable physics coordinate
 * {@code (repX, repY + 0.25, repZ)}, caps brightness with gentle logarithmic saturation without multiplying by
 * {@code stack.getCount()}, and enforces an independent Top-{@value #MAX_DROPPED_PROXIES} distance quota with
 * {@value #PREV_SELECTED_HYSTERESIS}x hysteresis for previously selected groups.
 */
public final class DroppedLightAggregator {

    /** Maximum number of dropped-item proxy point lights emitted per frame in Hybrid. */
    public static final int MAX_DROPPED_PROXIES = 32;
    /** Distance multiplier advantage granted to groups already selected on the previous frame. */
    public static final float PREV_SELECTED_HYSTERESIS = 0.92f;
    private static final double PREV_SELECTED_HYSTERESIS_SQ =
        (double) PREV_SELECTED_HYSTERESIS * (double) PREV_SELECTED_HYSTERESIS;
    /** Fixed vertical offset above the item entity's physics feet coordinate (immune to render bobbing). */
    public static final double PROXY_Y_OFFSET = 0.25;
    /** Single-torch cast strength baseline (matches BedrockPointLights.CAST_STRENGTH without loading MC classes). */
    public static final float TORCH_BASE_STRENGTH = (2.0f / 25.5f * 11.0f) * 1.08f;
    /** Additional strength fraction per doubling of live items in the same block/color group. */
    public static final float SATURATION_PER_DOUBLING = 0.08f;
    /** Maximum multiplier over single-item base strength (and over TORCH_BASE_STRENGTH). */
    public static final float MAX_SATURATION_MULTIPLIER = 1.20f;
    /** Hard upper bound on any dropped-item proxy's emitted strength. */
    public static final float MAX_PROXY_STRENGTH = TORCH_BASE_STRENGTH * MAX_SATURATION_MULTIPLIER;

    private static final double INV_LN2 = 1.0 / Math.log(2.0);

    /** Strict per-block, per-quantized-color group identifier (never merges across block boundaries). */
    public record GroupKey(int blockX, int blockY, int blockZ, int colorBucket) {
    }

    /** Resolved proxy point light bound to a live representative entity for the current frame. */
    public record EmittedProxy(GroupKey key, int representativeEntityId, double x, double y, double z,
        int r, int g, int b, float strength, float radius, long emissionTint, int memberCount) {
    }

    private static final class GroupAccumulator {
        final GroupKey key;
        int memberCount;
        int repEntityId = Integer.MAX_VALUE;
        boolean keptPrevRep;
        double repX;
        double repY;
        double repZ;
        int repR;
        int repG;
        int repB;
        long repTint = -1L;
        float maxBaseStrength;
        float maxRadius;
        double effectiveDistSq;

        GroupAccumulator(GroupKey key) {
            this.key = key;
        }

        void add(int entityId, double physX, double physY, double physZ, int r, int g, int b,
            float baseStrength, float radius, long emissionTint, Integer prevRepId) {
            this.memberCount++;
            if (baseStrength > this.maxBaseStrength) {
                this.maxBaseStrength = baseStrength;
            }
            if (radius > this.maxRadius) {
                this.maxRadius = radius;
            }
            if (prevRepId != null && entityId == prevRepId.intValue()) {
                this.keptPrevRep = true;
                setRepresentative(entityId, physX, physY, physZ, r, g, b, emissionTint);
            } else if (!this.keptPrevRep && (this.memberCount == 1 || entityId < this.repEntityId)) {
                setRepresentative(entityId, physX, physY, physZ, r, g, b, emissionTint);
            }
        }

        private void setRepresentative(int entityId, double physX, double physY, double physZ,
            int r, int g, int b, long emissionTint) {
            this.repEntityId = entityId;
            this.repX = physX;
            this.repY = physY;
            this.repZ = physZ;
            this.repR = Math.clamp(r, 0, 255);
            this.repG = Math.clamp(g, 0, 255);
            this.repB = Math.clamp(b, 0, 255);
            this.repTint = emissionTint;
        }
    }

    private double cameraX;
    private double cameraY;
    private double cameraZ;
    private int rawCount;

    private final Map<GroupKey, GroupAccumulator> groups = new HashMap<>();
    private final Set<Integer> managedEntityIds = new HashSet<>();
    private final Map<Integer, EmittedProxy> emittedByEntity = new HashMap<>();
    private final List<EmittedProxy> emittedList = new ArrayList<>(MAX_DROPPED_PROXIES);
    private final GroupAccumulator[] topHeap = new GroupAccumulator[MAX_DROPPED_PROXIES];

    private Map<GroupKey, Integer> prevRepresentatives = new HashMap<>();
    private Map<GroupKey, Integer> nextRepresentatives = new HashMap<>();
    private Set<GroupKey> prevSelectedGroups = new HashSet<>();
    private Set<GroupKey> nextSelectedGroups = new HashSet<>();

    private int lastRawCount;
    private int lastGroupCount;
    private int lastEmittedCount;
    private int lastOverflowCount;

    /** Quantizes an 8-bit RGB colour into an 8-bit RGB332 bucket (3 bits R, 3 bits G, 2 bits B). */
    public static int quantizeRgb332(int r, int g, int b) {
        int cr = Math.clamp(r, 0, 255) >>> 5;
        int cg = Math.clamp(g, 0, 255) >>> 5;
        int cb = Math.clamp(b, 0, 255) >>> 6;
        return (cr << 5) | (cg << 2) | cb;
    }

    /**
     * Gentle logarithmic saturation for {@code memberCount} dropped items sharing one block/color group:
     * {@code min(base * min(1 + 0.08 * log2(memberCount), 1.20), TORCH_BASE_STRENGTH * 1.20)}.
     */
    public static float saturatedStrength(float baseStrength, int memberCount) {
        if (!(baseStrength > 0.0f) || memberCount <= 0) {
            return 0.0f;
        }
        float log2Count = memberCount == 1 ? 0.0f : (float) (Math.log(memberCount) * INV_LN2);
        float multiplier = Math.min(1.0f + SATURATION_PER_DOUBLING * log2Count, MAX_SATURATION_MULTIPLIER);
        return Math.min(baseStrength * multiplier, MAX_PROXY_STRENGTH);
    }

    /** Clears both current-frame and temporal hysteresis state (e.g. when leaving Hybrid or switching worlds). */
    public void clear() {
        this.groups.clear();
        this.managedEntityIds.clear();
        this.emittedByEntity.clear();
        this.emittedList.clear();
        this.prevRepresentatives.clear();
        this.nextRepresentatives.clear();
        this.prevSelectedGroups.clear();
        this.nextSelectedGroups.clear();
        this.rawCount = 0;
        this.lastRawCount = 0;
        this.lastGroupCount = 0;
        this.lastEmittedCount = 0;
        this.lastOverflowCount = 0;
    }

    /** Begins collecting dropped light items for a new frame relative to the camera's world position. */
    public void beginFrame(double cameraX, double cameraY, double cameraZ) {
        this.cameraX = cameraX;
        this.cameraY = cameraY;
        this.cameraZ = cameraZ;
        this.rawCount = 0;
        this.groups.clear();
        this.managedEntityIds.clear();
        this.emittedByEntity.clear();
        this.emittedList.clear();
    }

    /** Registers a live glowing dropped item entity using its stable physics coordinates (ignoring stack count). */
    public void addItem(int entityId, double physX, double physY, double physZ,
        int r, int g, int b, float baseStrength, float radius) {
        addItem(entityId, physX, physY, physZ, r, g, b, baseStrength, radius, -1L);
    }

    /**
     * Registers a live glowing dropped item entity using its stable physics coordinates and optional packed
     * emission tint. Duplicate entity IDs within the same frame are ignored.
     */
    public void addItem(int entityId, double physX, double physY, double physZ,
        int r, int g, int b, float baseStrength, float radius, long emissionTint) {
        if (!Double.isFinite(physX) || !Double.isFinite(physY) || !Double.isFinite(physZ)
            || !(baseStrength > 0.0f) || !(radius > 0.0f)) {
            return;
        }
        if (!this.managedEntityIds.add(entityId)) {
            return;
        }
        this.rawCount++;
        GroupKey key = new GroupKey((int) Math.floor(physX), (int) Math.floor(physY), (int) Math.floor(physZ),
            quantizeRgb332(r, g, b));
        GroupAccumulator acc = this.groups.get(key);
        if (acc == null) {
            acc = new GroupAccumulator(key);
            this.groups.put(key, acc);
        }
        acc.add(entityId, physX, physY, physZ, r, g, b, baseStrength, radius, emissionTint,
            this.prevRepresentatives.get(key));
    }

    /**
     * Finalizes the frame's proxy selection using a fixed-capacity Top-{@value #MAX_DROPPED_PROXIES} heap with
     * temporal hysteresis, updating representative history and diagnostic counters.
     */
    public void resolve() {
        this.emittedByEntity.clear();
        this.emittedList.clear();
        this.nextRepresentatives.clear();
        this.nextSelectedGroups.clear();

        this.lastRawCount = this.rawCount;
        this.lastGroupCount = this.groups.size();

        if (this.groups.isEmpty()) {
            this.lastEmittedCount = 0;
            this.lastOverflowCount = 0;
            swapTemporalState();
            return;
        }

        for (GroupAccumulator acc : this.groups.values()) {
            this.nextRepresentatives.put(acc.key, acc.repEntityId);
            double dx = acc.repX - this.cameraX;
            double dy = (acc.repY + PROXY_Y_OFFSET) - this.cameraY;
            double dz = acc.repZ - this.cameraZ;
            double distSq = dx * dx + dy * dy + dz * dz;
            acc.effectiveDistSq = this.prevSelectedGroups.contains(acc.key)
                ? distSq * PREV_SELECTED_HYSTERESIS_SQ
                : distSq;
        }

        if (this.groups.size() <= MAX_DROPPED_PROXIES) {
            for (GroupAccumulator acc : this.groups.values()) {
                emitGroup(acc);
            }
        } else {
            int heapSize = 0;
            for (GroupAccumulator acc : this.groups.values()) {
                if (heapSize < MAX_DROPPED_PROXIES) {
                    this.topHeap[heapSize] = acc;
                    siftUpWorst(heapSize);
                    heapSize++;
                } else if (isBetter(acc, this.topHeap[0])) {
                    this.topHeap[0] = acc;
                    siftDownWorst(0, heapSize);
                }
            }
            for (int i = 0; i < heapSize; i++) {
                emitGroup(this.topHeap[i]);
            }
            Arrays.fill(this.topHeap, 0, heapSize, null);
        }

        this.lastEmittedCount = this.emittedList.size();
        this.lastOverflowCount = Math.max(0, this.lastGroupCount - this.lastEmittedCount);
        swapTemporalState();
    }

    private void emitGroup(GroupAccumulator acc) {
        float strength = saturatedStrength(acc.maxBaseStrength, acc.memberCount);
        EmittedProxy proxy = new EmittedProxy(acc.key, acc.repEntityId,
            acc.repX, acc.repY + PROXY_Y_OFFSET, acc.repZ,
            acc.repR, acc.repG, acc.repB,
            strength, acc.maxRadius, acc.repTint, acc.memberCount);
        this.emittedList.add(proxy);
        this.emittedByEntity.put(acc.repEntityId, proxy);
        this.nextSelectedGroups.add(acc.key);
    }

    private void swapTemporalState() {
        Map<GroupKey, Integer> tmpRep = this.prevRepresentatives;
        this.prevRepresentatives = this.nextRepresentatives;
        this.nextRepresentatives = tmpRep;

        Set<GroupKey> tmpSel = this.prevSelectedGroups;
        this.prevSelectedGroups = this.nextSelectedGroups;
        this.nextSelectedGroups = tmpSel;
    }

    /** True when {@code a} should be preferred over {@code b} (closer effective distance, then lower entity ID). */
    private static boolean isBetter(GroupAccumulator a, GroupAccumulator b) {
        int cmp = Double.compare(a.effectiveDistSq, b.effectiveDistSq);
        if (cmp != 0) {
            return cmp < 0;
        }
        return a.repEntityId < b.repEntityId;
    }

    /** True when {@code a} is worse than {@code b} (so {@code a} belongs higher in the max-heap of worst kept). */
    private static boolean isWorse(GroupAccumulator a, GroupAccumulator b) {
        return isBetter(b, a);
    }

    private void siftUpWorst(int index) {
        GroupAccumulator value = this.topHeap[index];
        while (index > 0) {
            int parent = (index - 1) >>> 1;
            if (!isWorse(value, this.topHeap[parent])) {
                break;
            }
            this.topHeap[index] = this.topHeap[parent];
            index = parent;
        }
        this.topHeap[index] = value;
    }

    private void siftDownWorst(int index, int size) {
        GroupAccumulator value = this.topHeap[index];
        int half = size >>> 1;
        while (index < half) {
            int child = (index << 1) + 1;
            int right = child + 1;
            if (right < size && isWorse(this.topHeap[right], this.topHeap[child])) {
                child = right;
            }
            if (!isWorse(this.topHeap[child], value)) {
                break;
            }
            this.topHeap[index] = this.topHeap[child];
            index = child;
        }
        this.topHeap[index] = value;
    }

    /** True if {@code entityId} was registered as a glowing dropped item in the current frame. */
    public boolean isManagedEntity(int entityId) {
        return this.managedEntityIds.contains(entityId);
    }

    /** Returns the proxy light bound to {@code entityId} for this frame, or {@code null} if it is not an emitted representative. */
    public EmittedProxy proxyForEntity(int entityId) {
        return this.emittedByEntity.get(entityId);
    }

    /** Unmodifiable list of all proxy lights selected for emission in the current frame. */
    public List<EmittedProxy> emittedProxies() {
        return Collections.unmodifiableList(this.emittedList);
    }

    public int lastRawCount() {
        return this.lastRawCount;
    }

    public int lastGroupCount() {
        return this.lastGroupCount;
    }

    public int lastEmittedCount() {
        return this.lastEmittedCount;
    }

    public int lastOverflowCount() {
        return this.lastOverflowCount;
    }
}
