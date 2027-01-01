#include "prism/render/chunks_internal.hpp"

// Packing a section's geometry and lights for the GPU (ChunkBuildData), on the thread that hands the section over.

namespace {

// ---- compact section geometry
//
// Section geometry goes to the GPU in a compact form of its own; entities keep the general layout. The address of a
// region in this form carries a tag in its lowest bit, free because every region is 8-byte aligned, and the shaders'
// loaders (util/vertex.glsl) read the compact form wherever they see it:
//   indices    16-bit when the geometry has at most 65535 vertices (tagged), otherwise 32-bit
//   positions  four halves per vertex, relative to the section origin (always tagged). Block geometry lies on a 1/16
//              grid, which half floats hold exactly over a section's range, so shared edges stay exactly shared.
//   materials  when every vertex shares its texture, flags, emission, overlay and glint (terrain always does): a
//              5-word header with those, then 5 words per vertex - normal, colour, u, v, light (tagged). Otherwise
//              40-byte PackedMaterialVertex records.
// A geometry with foliage that sways (a vertex with a wind code, util/wind.glsl) keeps its positions as four floats
// instead, untagged: x, y, z and the wind code, read as PositionVertex. The wind pass moves them every frame by a
// small, smoothly changing amount, which halves would round into visible steps. The same positions at rest follow
// the materials, for the pass to move them from.
// So does a geometry halves would press a layer flat in: one lifted a hair off the face it lies on (PBRVertexWriter's
// layerOffset), or just past the section's far edge, where halves are coarsest: the grass block's tinted sides stand
// 0.005 off its own (models/block/grass_block.json), and at that edge the two came out as a scatter of both.
// One buffer holds every geometry's indices, then every geometry's positions, then every geometry's materials, then
// the rest positions of the geometries that sway.

size_t alignTo8(size_t value) {
    return (value + 7) & ~size_t{7};
}

size_t alignTo16(size_t value) {
    return (value + 15) & ~size_t{15};
}

// The wind code Java gives a vertex (PBRVertex::postBase.x): 0 for one that stays put.
float windCodeOf(const PBRVertex &vertex) {
    const float code = vertex.postBase.x;
    return std::isfinite(code) && code > 0.0f ? code : 0.0f;
}

// Whether halves keep a position off the section's far edge, if it is past it.
bool heldByHalves(const glm::vec3 &position) {
    constexpr float kEdge = 16.0f;
    const auto held = [](float value) { return value <= kEdge || glm::unpackHalf1x16(glm::packHalf1x16(value)) > kEdge; };
    return held(position.x) && held(position.y) && held(position.z);
}

// Whether every vertex shares the fields the compact material header holds once for all of them.
bool sharesMaterial(std::span<const MaterialVertex> materials) {
    const MaterialVertex &first = materials.front();
    return std::all_of(materials.begin(), materials.end(), [&](const MaterialVertex &m) {
        return m.textures == first.textures && m.overlay == first.overlay && m.glintUV == first.glintUV &&
               m.packedData == first.packedData &&
               std::bit_cast<uint32_t>(m.albedoEmission) == std::bit_cast<uint32_t>(first.albedoEmission);
    });
}

// Writes the packed buffer front to back, padding included: staging memory is write-combined.
class PackedWriter {
  public:
    explicit PackedWriter(uint8_t *out) : out_(out) {}

    template <typename T>
    void put(T value) {
        std::memcpy(out_ + at_, &value, sizeof(T));
        at_ += sizeof(T);
    }
    void put(const void *bytes, size_t size) {
        std::memcpy(out_ + at_, bytes, size);
        at_ += size;
    }
    void padTo(size_t at) {
        std::memset(out_ + at_, 0, at - at_);
        at_ = at;
    }
    void align() {
        padTo(alignTo8(at_));
    }
    size_t at() const {
        return at_;
    }

  private:
    uint8_t *out_;
    size_t at_ = 0;
};

// One vertex of a geometry with whole positions: where it is and its wind code.
void putWidePosition(PackedWriter &writer, const PBRVertex &vertex) {
    writer.put(vertex.pos.x);
    writer.put(vertex.pos.y);
    writer.put(vertex.pos.z);
    writer.put(windCodeOf(vertex));
}

// Two triangles per quad of four vertices.
template <typename Index>
void putQuadIndices(PackedWriter &writer, uint32_t vertexCount) {
    for (uint32_t corner = 0; corner + 3 < vertexCount; corner += 4) {
        for (uint32_t offset : {0u, 1u, 2u, 2u, 3u, 0u}) writer.put(static_cast<Index>(corner + offset));
    }
}

void putPackedGeometry(const std::vector<std::vector<PBRVertex>> &vertices,
                       const std::vector<PackedRegions> &regions,
                       const std::vector<MaterialVertex> &materials,
                       size_t size,
                       uint8_t *out) {
    PackedWriter writer(out);
    for (const PackedRegions &region : regions) {
        assert(writer.at() == region.indexOffset);
        if (region.shortIndices) {
            putQuadIndices<uint16_t>(writer, region.vertexCount);
        } else {
            putQuadIndices<uint32_t>(writer, region.vertexCount);
        }
        writer.align();
    }
    for (size_t g = 0; g < regions.size(); g++) {
        if (regions[g].wide) writer.padTo(regions[g].positionOffset);
        assert(writer.at() == regions[g].positionOffset);
        for (const PBRVertex &vertex : vertices[g]) {
            if (regions[g].wide) {
                putWidePosition(writer, vertex);
                continue;
            }
            writer.put(glm::packHalf2x16(glm::vec2(vertex.pos.x, vertex.pos.y)));
            writer.put(glm::packHalf2x16(glm::vec2(vertex.pos.z, 0.0f)));
        }
        writer.align();
    }
    const MaterialVertex *material = materials.data();
    for (const PackedRegions &region : regions) {
        assert(writer.at() == region.materialOffset);
        if (region.compactMaterial) {
            writer.put(material->textures);
            writer.put(material->overlay);
            writer.put(material->glintUV);
            writer.put(material->albedoEmission);
            writer.put(material->packedData);
            for (uint32_t v = 0; v < region.vertexCount; v++) {
                const MaterialVertex &m = material[v];
                writer.put(m.normal);
                writer.put(m.color);
                writer.put(m.u);
                writer.put(m.v);
                writer.put(m.light);
            }
        } else {
            writer.put(material, region.vertexCount * sizeof(MaterialVertex));
        }
        material += region.vertexCount;
        writer.align();
    }
    for (size_t g = 0; g < regions.size(); g++) {
        if (!regions[g].windy) continue;
        writer.padTo(regions[g].restOffset);
        for (const PBRVertex &vertex : vertices[g]) putWidePosition(writer, vertex);
    }
    writer.padTo(size);
}

// A placed light's identity, from where it is: a section is rebuilt for every block changed in it, and counted from
// its quads' order the lights after the change became new ones, though they had not moved.
uint64_t placedLightId(const LightInfo &light, int64_t sectionId) {
    uint64_t id = 0xcbf29ce484222325ull;
    const auto mix = [&id](uint32_t value) { id = (id ^ value) * 0x100000001b3ull; };
    mix(static_cast<uint32_t>(sectionId));
    mix(static_cast<uint32_t>(light.kind));
    for (const glm::vec3 &p : {light.p0, light.p1, light.p2}) {
        for (int axis = 0; axis < 3; ++axis) mix(static_cast<uint32_t>(std::lround(p[axis] * 1024.0f)));
    }
    // The shaders compare the low half, which the multiplications leave the least mixed.
    return id ^ (id >> 32u);
}

// ---- Hybrid chunk local-light proxy reduction (independent of PT/Flux lightBuffer)

float hybridCpuLuma(const glm::vec3 &c) {
    return glm::dot(glm::max(c, glm::vec3(0.0f)), glm::vec3(0.2126f, 0.7152f, 0.0722f));
}

// Matches upstream glow_colour.glsl vptEmissiveColour (VPT_EMISSIVE_DESATURATION = -0.3).
glm::vec3 hybridEmissiveColor(const glm::vec3 &c) {
    const float luma = hybridCpuLuma(c);
    return glm::max(glm::mix(c, glm::vec3(luma), -0.3f), glm::vec3(0.0f));
}

int32_t floorDiv4(int32_t v) {
    return (v >= 0) ? (v >> 2) : -(((-v) + 3) >> 2);
}

uint8_t quantizeFaceDir6(const glm::vec3 &n) {
    const float ax = std::abs(n.x);
    const float ay = std::abs(n.y);
    const float az = std::abs(n.z);
    if (ax >= ay && ax >= az) return (n.x >= 0.0f) ? 0u : 1u;
    if (ay >= ax && ay >= az) return (n.y >= 0.0f) ? 2u : 3u;
    return (n.z >= 0.0f) ? 4u : 5u;
}

glm::vec3 canonicalFaceNormal(uint8_t dir) {
    switch (dir) {
        case 0u: return glm::vec3(1.0f, 0.0f, 0.0f);
        case 1u: return glm::vec3(-1.0f, 0.0f, 0.0f);
        case 2u: return glm::vec3(0.0f, 1.0f, 0.0f);
        case 3u: return glm::vec3(0.0f, -1.0f, 0.0f);
        case 4u: return glm::vec3(0.0f, 0.0f, 1.0f);
        case 5u: return glm::vec3(0.0f, 0.0f, -1.0f);
        default: return glm::vec3(0.0f, 1.0f, 0.0f);
    }
}

float computeProxyMaxRange(const glm::vec3 &baseRadiance,
                           hybrid_core::HybridLocalLightFalloff falloff,
                           float minRange,
                           float maxRange) {
    // Mirrors HybridModule's kHybridLocalLightGain = 7.5 so range culling aligns with runtime shading.
    constexpr float kGain = 7.5f;
    const float peak = std::max({baseRadiance.r, baseRadiance.g, baseRadiance.b}) * kGain;
    if (falloff == hybrid_core::HybridLocalLightFalloff::Beam) {
        return std::clamp(26.0f, minRange, maxRange);
    }
    if (falloff == hybrid_core::HybridLocalLightFalloff::Flame) {
        return std::clamp(11.0f * std::pow(std::max(peak, 0.05f), 0.35f), minRange, maxRange);
    }
    return std::clamp(std::sqrt(std::max(peak, 0.05f) / 0.015f), minRange, maxRange);
}

struct LavaTileAccum {
    int32_t tileX = 0;
    int32_t wy = 0;
    int32_t tileZ = 0;
    glm::vec3 totalRadiance{0.0f};
    glm::vec3 weightedLocalPos{0.0f};
    float powerWeightSum = 0.0f;
    uint32_t count = 0u;
};

struct FaceAccum {
    glm::vec3 boundsMin{1e9f};
    glm::vec3 boundsMax{-1e9f};
    glm::vec3 stdRadArea{0.0f};
    glm::vec3 exactRadArea{0.0f};
    float stdArea = 0.0f;
    float totalArea = 0.0f;
    glm::vec3 weightedPos{0.0f};
    glm::vec3 weightedNormal{0.0f};
    float weightSum = 0.0f;
};

struct BlockFacesAccum {
    int32_t bx = 0;
    int32_t by = 0;
    int32_t bz = 0;
    glm::vec3 bboxMin{1e9f};
    glm::vec3 bboxMax{-1e9f};
    std::array<FaceAccum, 6> faces{};
};

struct GridKey {
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
    bool operator==(const GridKey &other) const noexcept = default;
};

struct GridKeyHash {
    size_t operator()(const GridKey &k) const noexcept {
        uint64_t h = hybrid_core::hybridFnv1a64Init();
        h = hybrid_core::hybridFnv1a64Mix(h, static_cast<uint64_t>(static_cast<uint32_t>(k.x)));
        h = hybrid_core::hybridFnv1a64Mix(h, static_cast<uint64_t>(static_cast<uint32_t>(k.y)));
        h = hybrid_core::hybridFnv1a64Mix(h, static_cast<uint64_t>(static_cast<uint32_t>(k.z)));
        return static_cast<size_t>(h);
    }
};

void reduceHybridChunkLights(const std::vector<LightInfo> &lights,
                             int32_t sectionX,
                             int32_t sectionY,
                             int32_t sectionZ,
                             const std::array<uint64_t, 64> &pointLightBlocks,
                             bool anyPointLight,
                             std::vector<HybridChunkLight> &out) {
    out.clear();
    if (lights.empty()) return;

    auto blockBitOf = [](const glm::vec3 &p) -> uint32_t {
        const glm::ivec3 b = glm::ivec3(glm::floor(p));
        return (static_cast<uint32_t>(b.x & 15) << 8u) | (static_cast<uint32_t>(b.y & 15) << 4u) |
               static_cast<uint32_t>(b.z & 15);
    };

    std::unordered_map<GridKey, LavaTileAccum, GridKeyHash> lavaTiles;
    std::unordered_map<GridKey, BlockFacesAccum, GridKeyHash> blockFaces;

    for (const LightInfo &light : lights) {
        if (light.area <= 1e-6f || std::max({light.radiance.r, light.radiance.g, light.radiance.b}) <= 1e-6f) {
            continue;
        }

        if (light.kind >= 1.5f) {
            // Point light (torch, lantern, candle, campfire, fire, end rod, beacon, light block, or lava top).
            if (light.normal.y > 0.5f) {
                // Lava top point light: merge into world-space 4x4 grid tile (wx >> 2, wy, wz >> 2).
                const int32_t wx = sectionX + static_cast<int32_t>(std::floor(light.p0.x));
                const int32_t wy = sectionY + static_cast<int32_t>(std::floor(light.p0.y - 0.2f));
                const int32_t wz = sectionZ + static_cast<int32_t>(std::floor(light.p0.z));
                const int32_t tx = floorDiv4(wx);
                const int32_t tz = floorDiv4(wz);
                const GridKey key{tx, wy, tz};
                LavaTileAccum &tile = lavaTiles[key];
                if (tile.count == 0u) {
                    tile.tileX = tx;
                    tile.wy = wy;
                    tile.tileZ = tz;
                }
                const float power = std::max(hybridCpuLuma(light.radiance), 1e-5f);
                tile.totalRadiance += glm::max(light.radiance, glm::vec3(0.0f));
                tile.weightedLocalPos += light.p0 * power;
                tile.powerWeightSum += power;
                tile.count++;
            } else {
                // Non-lava point light: preserve 1:1 with zero kMaxCopies replication.
                const int32_t wx = sectionX + static_cast<int32_t>(std::floor(light.p0.x));
                const int32_t wy = sectionY + static_cast<int32_t>(std::floor(light.p0.y));
                const int32_t wz = sectionZ + static_cast<int32_t>(std::floor(light.p0.z));
                const glm::vec3 frac = light.p0 - glm::floor(light.p0);
                const uint32_t subKey =
                    (static_cast<uint32_t>(std::clamp(static_cast<int>(frac.x * 16.0f), 0, 15)) << 8u) |
                    (static_cast<uint32_t>(std::clamp(static_cast<int>(frac.y * 16.0f), 0, 15)) << 4u) |
                    static_cast<uint32_t>(std::clamp(static_cast<int>(frac.z * 16.0f), 0, 15));

                const bool isBeam = light.normal.z > 0.5f;
                glm::vec3 dir(0.0f);
                float shapeParam = 0.0f;
                auto falloff = hybrid_core::HybridLocalLightFalloff::Flame;
                const auto rodX = static_cast<uint8_t>(hybrid_core::HybridLightSourceTag::EndRodX);
                const auto rodZ = static_cast<uint8_t>(hybrid_core::HybridLightSourceTag::EndRodZ);
                if (light.hybridSourceTag >= rodX && light.hybridSourceTag <= rodZ) {
                    // Omni emitter. The axis and half-length only define the shadow endpoint.
                    dir[light.hybridSourceTag - rodX] = 1.0f;
                    shapeParam = 0.5f;
                } else if (isBeam) {
                    const glm::vec3 delta = light.p1 - light.p0;
                    const float len = glm::length(delta);
                    if (len > 1e-4f) {
                        dir = delta / len;
                        shapeParam = 14.0f;
                        falloff = hybrid_core::HybridLocalLightFalloff::Beam;
                    }
                }
                const glm::vec3 baseRad = glm::max(light.radiance, glm::vec3(0.0f));
                const float emitRadius = (light.normal.x > 0.0f) ? std::clamp(light.normal.x, 0.03f, 0.45f) : 0.115f;

                HybridChunkLight proxy{};
                proxy.localPos = light.p0;
                proxy.maxRange = computeProxyMaxRange(baseRad, falloff, 6.0f, isBeam ? 28.0f : 18.0f);
                proxy.radiance = baseRad;
                proxy.emitRadius = emitRadius;
                proxy.dir = dir;
                proxy.shapeParam = shapeParam;
                proxy.worldBlockPos = glm::ivec3(wx, wy, wz);
                proxy.faceDir = 6u;
                proxy.stableId = hybrid_core::hybridBlockLightStableId(
                    wx, wy, wz, static_cast<uint32_t>(hybrid_core::HybridLocalLightKind::BlockPointLight), subKey);
                proxy.kind = hybrid_core::HybridLocalLightKind::BlockPointLight;
                proxy.falloff = falloff;
                proxy.flags = 0u;
                out.push_back(proxy);
            }
            continue;
        }

        // Emissive block face triangle (kind == 0.0f or 1.0f).
        const glm::vec3 centroid = (light.p0 + light.p1 + light.p2) / 3.0f;
        const float nLen = glm::length(light.normal);
        const glm::vec3 unitN = (nLen > 1e-6f) ? (light.normal / nLen) : glm::vec3(0.0f, 1.0f, 0.0f);
        const uint8_t faceDir = quantizeFaceDir6(unitN);
        // Step slightly inward along -normal so faces on +X/+Y/+Z integer boundaries stay inside their own block.
        const glm::ivec3 localBlock = glm::ivec3(glm::floor(centroid - unitN * 0.01f));
        if (anyPointLight) {
            // Quantize the owning block before looking up its point light. A rod's positive end
            // lies on the next cell boundary and otherwise creates a second emissive proxy.
            const uint32_t block = blockBitOf(glm::vec3(localBlock));
            if ((pointLightBlocks[block >> 6u] >> (block & 63u)) & 1ull) continue;
        }
        const GridKey bKey{localBlock.x, localBlock.y, localBlock.z};

        BlockFacesAccum &blk = blockFaces[bKey];
        if (blk.bboxMin.x > 1e8f) {
            blk.bx = localBlock.x;
            blk.by = localBlock.y;
            blk.bz = localBlock.z;
        }
        blk.bboxMin = glm::min(blk.bboxMin, glm::min(light.p0, glm::min(light.p1, light.p2)));
        blk.bboxMax = glm::max(blk.bboxMax, glm::max(light.p0, glm::max(light.p1, light.p2)));

        FaceAccum &face = blk.faces[faceDir];
        face.boundsMin = glm::min(face.boundsMin, glm::min(light.p0, glm::min(light.p1, light.p2)));
        face.boundsMax = glm::max(face.boundsMax, glm::max(light.p0, glm::max(light.p1, light.p2)));
        const glm::vec3 rad = glm::max(light.radiance, glm::vec3(0.0f));
        if (light.kind > 0.5f) {
            face.exactRadArea += rad * light.area;
        } else {
            face.stdRadArea += rad * light.area;
            face.stdArea += light.area;
        }
        face.totalArea += light.area;
        const float w = std::max(hybridCpuLuma(rad) * light.area, 1e-7f);
        face.weightedPos += centroid * w;
        face.weightedNormal += unitN * w;
        face.weightSum += w;
    }

    // Emit 4x4 merged lava proxies (power centroid + total power conserved).
    for (const auto &[_, tile] : lavaTiles) {
        if (tile.count == 0u || tile.powerWeightSum <= 1e-6f) continue;
        const glm::vec3 localPos = tile.weightedLocalPos / tile.powerWeightSum;
        const float rEmit = std::clamp(0.45f * std::sqrt(static_cast<float>(tile.count)), 0.15f, 1.4f);
        HybridChunkLight proxy{};
        proxy.localPos = localPos;
        proxy.maxRange =
            computeProxyMaxRange(tile.totalRadiance, hybrid_core::HybridLocalLightFalloff::InvSq, 8.0f, 24.0f);
        proxy.radiance = tile.totalRadiance;
        proxy.emitRadius = rEmit;
        proxy.dir = glm::vec3(0.0f);
        proxy.shapeParam = 0.0f;
        proxy.worldBlockPos = glm::ivec3(tile.tileX * 4, tile.wy, tile.tileZ * 4);
        proxy.faceDir = 2u;
        proxy.stableId = hybrid_core::hybridBlockLightStableId(
            tile.tileX * 4, tile.wy, tile.tileZ * 4,
            static_cast<uint32_t>(hybrid_core::HybridLocalLightKind::LavaMergedProxy), 0u);
        proxy.kind = hybrid_core::HybridLocalLightKind::LavaMergedProxy;
        proxy.falloff = hybrid_core::HybridLocalLightFalloff::InvSq;
        proxy.flags = 0u;
        out.push_back(proxy);
    }

    // Emit block face proxies or merged omni cube proxies (>=4 glowing faces with small color difference).
    for (const auto &[_, blk] : blockFaces) {
        std::array<glm::vec3, 6> facePowers{};
        std::array<bool, 6> faceActive{};
        uint32_t activeCount = 0u;
        glm::vec3 sumPower(0.0f);
        glm::vec3 sumChroma(0.0f);

        for (uint8_t d = 0u; d < 6u; ++d) {
            const FaceAccum &f = blk.faces[d];
            if (f.weightSum <= 1e-7f || f.totalArea <= 1e-6f) continue;
            glm::vec3 power(0.0f);
            if (f.stdArea > 1e-6f) {
                const float boost = std::clamp(std::sqrt(0.5f / std::max(f.stdArea, 1e-4f)), 1.0f, 5.0f);
                power += hybridEmissiveColor(f.stdRadArea) * (2.4f * boost);
            }
            if (std::max({f.exactRadArea.r, f.exactRadArea.g, f.exactRadArea.b}) > 1e-6f) {
                power += hybridEmissiveColor(f.exactRadArea) * 14.0f;
            }
            const float luma = hybridCpuLuma(power);
            if (luma <= 1e-6f) continue;
            facePowers[d] = power;
            faceActive[d] = true;
            activeCount++;
            sumPower += power;
            sumChroma += power / luma;
        }
        if (activeCount == 0u) continue;

        // A cube against three walls only contributes three quads. Treat it like the same
        // cube in open space: separate one-sided centers lose all light at grazing contact.
        // Require one full outer face on each axis so trim and inset models stay directional.
        bool cornerCube = activeCount == 3u;
        if (cornerCube) {
            const glm::vec3 center = glm::vec3(blk.bx, blk.by, blk.bz) + glm::vec3(0.5f);
            for (uint8_t axis = 0; axis < 3; ++axis) {
                const uint8_t d = 2 * axis + (faceActive[2 * axis] ? 0 : 1);
                const FaceAccum &f = blk.faces[d];
                // Masked emission leaves holes and shifts the radiance centroid. Use the
                // occupied span in both tangents and require the outer block plane.
                const glm::vec3 span = f.boundsMax - f.boundsMin;
                const float plane = center[axis] + canonicalFaceNormal(d)[axis] * 0.5f;
                if (!faceActive[d] || span[(axis + 1) % 3] < 0.75f || span[(axis + 2) % 3] < 0.75f ||
                    std::abs(f.boundsMin[axis] - plane) > 0.01f || std::abs(f.boundsMax[axis] - plane) > 0.01f) {
                    cornerCube = false;
                    break;
                }
            }
        }
        bool canMergeOmni = activeCount >= 4u || cornerCube;
        if (canMergeOmni) {
            const glm::vec3 meanChroma = sumChroma / static_cast<float>(activeCount);
            for (uint8_t d = 0u; d < 6u; ++d) {
                if (!faceActive[d]) continue;
                const float luma = std::max(hybridCpuLuma(facePowers[d]), 1e-5f);
                const glm::vec3 chroma = facePowers[d] / luma;
                if (glm::length(chroma - meanChroma) > 0.35f) {
                    canMergeOmni = false;
                    break;
                }
            }
        }

        const int32_t wx = sectionX + blk.bx;
        const int32_t wy = sectionY + blk.by;
        const int32_t wz = sectionZ + blk.bz;

        if (canMergeOmni) {
            const glm::vec3 extent = glm::max(blk.bboxMax - blk.bboxMin, glm::vec3(0.0f));
            const float maxExtent = std::max({extent.x, extent.y, extent.z});
            const bool isFullBlock = maxExtent >= 0.75f;
            const glm::vec3 center =
                isFullBlock ? glm::vec3(static_cast<float>(blk.bx) + 0.5f, static_cast<float>(blk.by) + 0.5f,
                                        static_cast<float>(blk.bz) + 0.5f)
                            : 0.5f * (blk.bboxMin + blk.bboxMax);
            // Full-block level-15 emitters (glowstone, sea lantern, redstone lamp) project ~2.5-3 faces toward
            // nearby surfaces; normalize by activeCount * 0.35 so they match Bedrock RTX relative to a level-14 torch.
            const glm::vec3 omniRadiance = sumPower / std::max(static_cast<float>(activeCount) * 0.35f, 1.0f);
            const float rEmit = isFullBlock ? 0.55f : std::clamp(0.5f * maxExtent, 0.12f, 0.45f);

            HybridChunkLight proxy{};
            proxy.localPos = center;
            proxy.maxRange =
                computeProxyMaxRange(omniRadiance, hybrid_core::HybridLocalLightFalloff::InvSq, 6.0f, 18.0f);
            proxy.radiance = omniRadiance;
            proxy.emitRadius = rEmit;
            proxy.dir = glm::vec3(0.0f);
            proxy.shapeParam = 0.0f;
            proxy.worldBlockPos = glm::ivec3(wx, wy, wz);
            proxy.faceDir = 6u;
            proxy.stableId = hybrid_core::hybridBlockLightStableId(
                wx, wy, wz, static_cast<uint32_t>(hybrid_core::HybridLocalLightKind::BlockFaceProxy), 6u);
            proxy.kind = hybrid_core::HybridLocalLightKind::BlockFaceProxy;
            proxy.falloff = hybrid_core::HybridLocalLightFalloff::InvSq;
            proxy.flags = 0u;
            out.push_back(proxy);
        } else {
            for (uint8_t d = 0u; d < 6u; ++d) {
                if (!faceActive[d]) continue;
                const FaceAccum &f = blk.faces[d];
                const float nLen = glm::length(f.weightedNormal);
                const glm::vec3 n = (nLen > 1e-6f) ? (f.weightedNormal / nLen) : canonicalFaceNormal(d);
                const glm::vec3 pos = (f.weightedPos / f.weightSum) + n * 0.04f;
                const float rEmit = std::clamp(0.35f * std::sqrt(std::max(f.totalArea, 0.01f)), 0.06f, 0.35f);

                HybridChunkLight proxy{};
                proxy.localPos = pos;
                proxy.maxRange =
                    computeProxyMaxRange(facePowers[d], hybrid_core::HybridLocalLightFalloff::AreaFace, 6.0f, 18.0f);
                proxy.radiance = facePowers[d];
                proxy.emitRadius = rEmit;
                proxy.dir = n;
                proxy.shapeParam = 0.0f;
                proxy.worldBlockPos = glm::ivec3(wx, wy, wz);
                proxy.faceDir = d;
                proxy.stableId = hybrid_core::hybridBlockLightStableId(
                    wx, wy, wz, static_cast<uint32_t>(hybrid_core::HybridLocalLightKind::BlockFaceProxy), d);
                proxy.kind = hybrid_core::HybridLocalLightKind::BlockFaceProxy;
                proxy.falloff = hybrid_core::HybridLocalLightFalloff::AreaFace;
                proxy.flags = hybrid_core::kHybridLightFlagOneSidedFace;
                out.push_back(proxy);
            }
        }
    }
}

} // namespace

void ChunkBuildData::buildLights(const Emission *emission,
                                 const std::shared_ptr<gpu::VMA> &vma,
                                 const std::shared_ptr<gpu::Device> &device) {
    lightBuffer = nullptr;
    lightCount = 0;
    hybridLights.clear();
    if (!collectEmission || emission == nullptr) return;

    std::vector<LightInfo> lights;
    std::unordered_map<uint32_t, Emission::TextureOccupancy> occupancy;
    for (uint32_t g = 0; g < geometryCount(); g++) {
        collectEmissiveQuadLights(*emission, vertices[g], id, g, occupancy, lights);
    }
    if (lights.empty()) return;

    // A block with one of Bedrock's point lights (a torch, a lantern) casts its light through that alone: the glowing
    // texels of its flame stay off the list. As candidates they outnumbered the point light twenty to one, so most
    // surfaces picked a speck of flame and the light on the floor around a torch set down was grainy where the same
    // torch held, a single light, was clean. Their share of the light is in the point light's strength instead
    // (BedrockPointLights.CAST_STRENGTH).
    auto blockOf = [](const glm::vec3 &p) {
        const glm::ivec3 b = glm::ivec3(glm::floor(p));
        return (static_cast<uint32_t>(b.x & 15) << 8) | (static_cast<uint32_t>(b.y & 15) << 4) |
               static_cast<uint32_t>(b.z & 15);
    };
    std::array<uint64_t, 64> pointLightBlocks{};
    bool anyPointLight = false;
    for (const LightInfo &light : lights) {
        if (light.kind < 1.5f) continue;
        const uint32_t block = blockOf(light.p0);
        pointLightBlocks[block >> 6] |= 1ull << (block & 63u);
        anyPointLight = true;
    }

    // Build reduced Hybrid local-light proxies BEFORE PT/Flux's kMaxCopies replication (lightBuffer stays untouched).
    reduceHybridChunkLights(lights, x, y, z, pointLightBlocks, anyPointLight, hybridLights);

    std::vector<PackedLightData> packed;
    packed.reserve(lights.size());
    const glm::vec3 origin(x, y, z);
    for (LightInfo &light : lights) {
        light.stableID = placedLightId(light, id);
        if (light.area <= 1e-6f || std::max({light.radiance.r, light.radiance.g, light.radiance.b}) <= 1e-6f) continue;
        if (anyPointLight && light.kind < 1.5f) {
            const uint32_t block = blockOf((light.p0 + light.p1 + light.p2) / 3.0f);
            if ((pointLightBlocks[block >> 6] >> (block & 63u)) & 1ull) continue;
        }
        packed.push_back(packLightAt(light, origin));
    }
    if (packed.empty()) return;

    // A shader picks a light of a section's list at random, each as likely as the next. Beside the hundreds of
    // glowing texels of a nether portal a torch was one among hundreds, all but never picked, and the floor around it
    // stayed dark. Each point light is listed that many times over, up to about as many entries as the rest, each
    // with its share of the light: the same light in all, picked as often as the others together.
    const auto isPoint = [](const PackedLightData &light) { return light.radiance.w > 1.5f; };
    const auto others = static_cast<size_t>(std::count_if(packed.begin(), packed.end(), std::not_fn(isPoint)));
    const size_t points = packed.size() - others;
    if (points > 0 && others > points) {
        constexpr size_t kMaxCopies = 64;
        const size_t copies = std::min((others + points - 1) / points, kMaxCopies);
        const size_t count = packed.size();
        packed.reserve(others + points * copies);
        for (size_t i = 0; i < count; i++) {
            if (!isPoint(packed[i])) continue;
            const glm::vec4 radiance = packed[i].radiance;
            packed[i].radiance = glm::vec4(glm::vec3(radiance) / static_cast<float>(copies), radiance.w);
            for (size_t copy = 1; copy < copies; copy++) packed.push_back(packed[i]);
        }
    }

    lightCount = static_cast<uint32_t>(packed.size());
    const size_t bytes = packed.size() * sizeof(PackedLightData);
    lightBuffer = gpu::DeviceLocalBuffer::create(vma, device, persistStaging(), bytes,
                                                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                 0, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 16);
    lightBuffer->uploadToStagingBuffer(packed.data(), bytes, 0);
}

void ChunkBuildData::packGeometry(const std::shared_ptr<gpu::VMA> &vma, const std::shared_ptr<gpu::Device> &device) {
    if (vertices.empty()) return;

    // The micromaps of the cut-out geometries come first: quads one cannot describe move to a geometry of their own,
    // with the same type and hit group, which is then packed like the others (opacity_micromaps.hpp).
    micromaps = nullptr;
    if (gpu::opacityMicromapsEnabled()) {
        std::vector<bool> cutout(vertices.size());
        for (size_t g = 0; g < vertices.size(); g++) cutout[g] = geometryTypes[g] != World::WORLD_SOLID;
        micromaps = omm::bakeSection(vertices, cutout, device->opacityMicromapMaxSubdivisionLevel(),
                                     [this](size_t source, std::vector<PBRVertex> &&quads) {
                                         geometryTypes.push_back(geometryTypes[source]);
                                         geometryGroupNames.push_back(geometryGroupNames[source]);
                                         vertices.push_back(std::move(quads));
                                     });
    }

    // The material records are made once: the layout needs to know which geometries share one, the writer the records.
    size_t vertexTotal = 0;
    for (const auto &geometry : vertices) vertexTotal += geometry.size();
    std::vector<MaterialVertex> materials;
    materials.reserve(vertexTotal);
    for (const auto &geometry : vertices) {
        for (const PBRVertex &vertex : geometry) materials.push_back(gpu::Vertex::makeMaterialVertex(vertex));
    }

    regions.assign(vertices.size(), {});
    size_t size = 0;
    for (size_t g = 0; g < regions.size(); g++) {
        PackedRegions &region = regions[g];
        region.vertexCount = static_cast<uint32_t>(vertices[g].size());
        region.indexCount = region.vertexCount / 4 * 6;
        region.shortIndices = region.vertexCount <= kMaxShortIndexedVertices;
        region.indexOffset = size;
        size = alignTo8(size + size_t{region.indexCount} * (region.shortIndices ? 2 : 4));
    }
    size_t first = 0;
    for (size_t g = 0; g < regions.size(); g++) {
        PackedRegions &region = regions[g];
        region.windy = std::any_of(vertices[g].begin(), vertices[g].end(),
                                   [](const PBRVertex &vertex) { return windCodeOf(vertex) > 0.0f; });
        const auto own = std::span(materials).subspan(first, region.vertexCount);
        region.wide = region.windy ||
                      std::any_of(own.begin(), own.end(),
                                  [](const MaterialVertex &vertex) {
                                      return (vertex.packedData & gpu::Vertex::layerSurfaceBit) != 0;
                                  }) ||
                      !std::all_of(vertices[g].begin(), vertices[g].end(),
                                   [](const PBRVertex &vertex) { return heldByHalves(vertex.pos); });
        first += region.vertexCount;
        if (region.wide) size = alignTo16(size);
        region.positionOffset = size;
        size = alignTo8(size + size_t{region.vertexCount} * (region.wide ? 16 : 8));
    }
    first = 0;
    for (PackedRegions &region : regions) {
        region.compactMaterial = sharesMaterial({materials.data() + first, region.vertexCount});
        region.materialOffset = size;
        size = alignTo8(size + (region.compactMaterial ? (5 + size_t{region.vertexCount} * 5) * sizeof(uint32_t) :
                                                         size_t{region.vertexCount} * sizeof(MaterialVertex)));
        first += region.vertexCount;
    }
    for (PackedRegions &region : regions) {
        if (!region.windy) continue;
        region.restOffset = size = alignTo16(size);
        size += size_t{region.vertexCount} * 16;
    }
    // The micromap inputs of the cut-out geometries follow (opacity_micromaps.hpp): states, triangle array and the
    // per-triangle indices, read by the micromap and structure builds only.
    const size_t packedSize = size;
    if (micromaps != nullptr) size = micromaps->layout(size);
    size = std::max<size_t>(size, 16);

    // One buffer per section holds all of its geometry. Sections used to share buffers with the rest of their build
    // batch, so rebuilding one left the whole batch's memory alive until every section in it was rebuilt too, and
    // video memory crept up over a long session.
    constexpr VkBufferUsageFlags kGeometryUsage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                                  VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                                  VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (micromaps != nullptr) {
        // The micromap build reads from 256-byte aligned addresses, laid out from the buffer's start.
        geometryBuffer = gpu::DeviceLocalBuffer::create(
            vma, device, persistStaging(), size,
            kGeometryUsage | VK_BUFFER_USAGE_MICROMAP_BUILD_INPUT_READ_ONLY_BIT_EXT, 0,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 256);
    } else {
        geometryBuffer = gpu::DeviceLocalBuffer::create(vma, device, persistStaging(), size, kGeometryUsage);
    }
    const size_t geometryEnd = micromaps != nullptr ? packedSize : size;
    if (persistStaging()) {
        auto *out = static_cast<uint8_t *>(geometryBuffer->mappedPtr());
        putPackedGeometry(vertices, regions, materials, geometryEnd, out);
        if (micromaps != nullptr) micromaps->write(out);
        geometryBuffer->flushStagingBuffer();
    } else {
        std::vector<uint8_t> bytes(size);
        putPackedGeometry(vertices, regions, materials, geometryEnd, bytes.data());
        if (micromaps != nullptr) micromaps->write(bytes.data());
        geometryBuffer->uploadToStagingBuffer(bytes.data(), size, 0);
    }
    Chunks::devBytes[0] += size;
    micromapInputs = nullptr;
    if (micromaps != nullptr) {
        // The micromap inputs' share of the buffer, counted while a slot holds it.
        struct Footprint {
            explicit Footprint(uint64_t counted) : bytes(counted) {
                omm::stats().inputBytesLive.fetch_add(bytes, std::memory_order_relaxed);
            }
            Footprint(const Footprint &) = delete;
            Footprint &operator=(const Footprint &) = delete;
            ~Footprint() {
                omm::stats().inputBytesLive.fetch_sub(bytes, std::memory_order_relaxed);
            }
            uint64_t bytes;
        };
        micromapInputs = std::make_shared<Footprint>(size - packedSize);
    }

    const VkDeviceAddress base = geometryBuffer->bufferAddress();
    indexAddresses.clear();
    positionAddresses.clear();
    materialAddresses.clear();
    windRegions.clear();
    for (const PackedRegions &region : regions) {
        indexAddresses.push_back((base + region.indexOffset) | (region.shortIndices ? kCompactTag : 0));
        positionAddresses.push_back((base + region.positionOffset) | (region.wide ? 0 : kCompactTag));
        materialAddresses.push_back((base + region.materialOffset) | (region.compactMaterial ? kCompactTag : 0));
        if (region.windy) {
            windRegions.push_back({base + region.positionOffset, base + region.restOffset, region.vertexCount});
        }
    }
}

void ChunkBuildData::defineTriangles(gpu::BlasBuild &build,
                                     const std::shared_ptr<gpu::Device> &device,
                                     const std::shared_ptr<gpu::VMA> &vma) {
    const VkDeviceAddress base = geometryBuffer->bufferAddress();
    // A micromap of its own for each structure build: one placed for a build that never ran (a batch that failed to
    // submit and is built again) would be referenced unbuilt.
    micromapBuild = nullptr;
    if (micromaps != nullptr) {
        micromapBuild = gpu::MicromapBuild::create(device, vma, base + micromaps->statesOffset,
                                                   base + micromaps->trianglesOffset, micromaps->usage);
    }
    for (size_t g = 0; g < regions.size(); g++) {
        const PackedRegions &region = regions[g];
        gpu::OpacityMicromapAttachment attachment;
        const gpu::OpacityMicromapAttachment *micromap = nullptr;
        if (micromapBuild != nullptr && micromaps->geometries[g].used) {
            attachment.build = micromapBuild;
            attachment.indices = base + micromaps->geometries[g].indexOffset;
            attachment.usage = micromaps->geometries[g].usage;
            micromap = &attachment;
        }
        build.triangles(base + region.positionOffset,
                        region.wide ? VK_FORMAT_R32G32B32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT,
                        region.wide ? 16 : 8, region.vertexCount,
                        base + region.indexOffset, region.shortIndices ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32,
                        region.indexCount, geometryTypes[g] == World::WORLD_SOLID, micromap);
    }
}

void ChunkBuildData::releaseStaging() {
    if (geometryBuffer != nullptr) geometryBuffer->releaseStaging();
    if (lightBuffer != nullptr) lightBuffer->releaseStaging();
}
