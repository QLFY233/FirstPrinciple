#include "prism/render/hybrid_capture.hpp"

#include "hybrid_core/frame_contract.hpp"
#include "prism/gpu/gpu.hpp"
#include "prism/render/buffers.hpp"
#include "prism/render/chunks.hpp"
#include "prism/render/render_framework.hpp"
#include "prism/render/renderer.hpp"
#include "prism/render/textures.hpp"
#include "prism/render/world.hpp"
#include "prism/util/logging.hpp"

#include <glm/gtc/packing.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <set>

namespace {

using namespace hybrid_core::rlscene_v1;
using MaterialVertex = gpu::VertexFormat::PackedMaterialVertex;
using PBRVertex = gpu::VertexFormat::PBRVertex;

constexpr size_t kStagingBatchBytes = 16ull * 1024ull * 1024ull; // 16 MiB chunked GPU readback staging

inline float finiteOr(float v, float fallback = 0.0f) {
    return std::isfinite(v) ? v : fallback;
}

inline double finiteOrDouble(double v, double fallback = 0.0) {
    return std::isfinite(v) ? v : fallback;
}

inline uint8_t floatToUnorm8(float v) {
    if (!std::isfinite(v)) return 0u;
    const float c = std::clamp(v, 0.0f, 1.0f);
    return static_cast<uint8_t>(std::lround(c * 255.0f));
}

inline int floorBlockOrigin16(double coord) {
    const double safe = finiteOrDouble(coord, 0.0);
    return static_cast<int>(std::floor(safe / 16.0)) * 16;
}

inline bool sectionWithinRadius(int sx, int sy, int sz, const glm::dvec3 &center, double radiusBlocks) {
    const glm::dvec3 low(static_cast<double>(sx), static_cast<double>(sy), static_cast<double>(sz));
    const glm::dvec3 nearest = glm::clamp(center, low, low + 16.0);
    return glm::distance(nearest, center) <= radiusBlocks;
}

// Decodes Radiante's octahedral 2x snorm16 normal (exact inverse of gpu::Vertex::packNormal / unpackMaterialVertex).
bool decodeOctNormal(uint32_t packedNormal, glm::vec3 &outNormal) {
    if (packedNormal == 0x80008000u) return false;
    const glm::vec2 e = glm::unpackSnorm2x16(packedNormal);
    glm::vec3 n(e.x, e.y, 1.0f - std::abs(e.x) - std::abs(e.y));
    if (n.z < 0.0f) {
        const float ox = n.x;
        const float oy = n.y;
        n.x = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
        n.y = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
    }
    const float len = glm::length(n);
    if (!std::isfinite(len) || len <= 1e-6f) return false;
    outNormal = n / len;
    return true;
}

uint32_t classifyAlphaMode(uint32_t packedData, World::GeometryTypes geomType) {
    // Radiante alpha modes (native/src/shader/util/alpha_mode.glsl):
    // 0 = OPAQUE, 1 = CUTOUT, 2 = TRANSPARENT, 9..12 = STOCHASTIC/DECAL/ADDITIVE/GLASS_FROST.
    const uint32_t rawAlpha = (packedData >> gpu::Vertex::alphaModeShift) & 0xFu;
    if (rawAlpha == 1u) return kAlphaModeCutout;
    if (rawAlpha >= 2u || geomType == World::WORLD_TRANSPARENT) return kAlphaModeTranslucent;
    return kAlphaModeOpaque;
}

// Converts one Radiante PackedMaterialVertex + section-local position into a 64-byte RlSceneVertex.
// Stores the raw Radiante texture ID in `out.textureId` (or kInvalidTextureId if untextured); the caller
// later remaps raw texture IDs to dense manifest.textures indices.
void buildRlSceneVertex(const glm::vec3 &pos,
                        const MaterialVertex &mat,
                        World::GeometryTypes geomType,
                        RlSceneVertex &out,
                        uint32_t &outAlphaMode,
                        bool &outHasNormal) {
    out = RlSceneVertex{};
    out.pos[0] = finiteOr(pos.x, 0.0f);
    out.pos[1] = finiteOr(pos.y, 0.0f);
    out.pos[2] = finiteOr(pos.z, 0.0f);

    glm::vec3 n(0.0f, 1.0f, 0.0f);
    const bool hasNormalFlag = (mat.packedData & gpu::Vertex::useNormBit) != 0u;
    outHasNormal = hasNormalFlag && decodeOctNormal(mat.normal, n);
    out.normal[0] = n.x;
    out.normal[1] = n.y;
    out.normal[2] = n.z;

    out.uv[0] = finiteOr(mat.u, 0.0f);
    out.uv[1] = finiteOr(mat.v, 0.0f);

    const bool useColor = (mat.packedData & gpu::Vertex::useColorLayerBit) != 0u;
    out.colorRgba8 = useColor ? mat.color : 0xFFFFFFFFu;

    const bool useTexture = (mat.packedData & gpu::Vertex::useTextureBit) != 0u;
    out.textureId = useTexture ? (mat.textures & 0xFFFFu) : kInvalidTextureId;

    outAlphaMode = classifyAlphaMode(mat.packedData, geomType);

    uint32_t flags = 0u;
    if (useColor) flags |= kVertexFlagUseColorLayer;
    if (useTexture) flags |= kVertexFlagUseTexture;
    if (outHasNormal) flags |= kVertexFlagUseNormal;
    if (outAlphaMode == kAlphaModeCutout) flags |= kVertexFlagAlphaCutout;
    if (outAlphaMode == kAlphaModeTranslucent) flags |= kVertexFlagAlphaTranslucent;

    const bool isWater = (mat.packedData & gpu::Vertex::waterSurfaceBit) != 0u;
    const bool isFoliage =
        (mat.packedData & (gpu::Vertex::plantSurfaceBit | gpu::Vertex::leavesSurfaceBit | gpu::Vertex::thinSurfaceBit)) !=
        0u;
    const bool isUnlit = (mat.packedData & gpu::Vertex::unlitSurfaceBit) != 0u;
    const bool isLava = (mat.packedData & gpu::Vertex::lavaSurfaceBit) != 0u;
    const bool isGlassOrIce =
        (mat.packedData & (gpu::Vertex::glassSurfaceBit | gpu::Vertex::blendSurfaceBit | gpu::Vertex::frostSurfaceBit)) !=
        0u;
    const bool isGlowLight = (mat.packedData & gpu::Vertex::glowLightSurfaceBit) != 0u;

    float emission = (!isUnlit && std::isfinite(mat.albedoEmission) && mat.albedoEmission > 0.0f) ? mat.albedoEmission : 0.0f;
    if (isLava && emission <= 0.0f) emission = 1.0f;
    const bool isEmissive = !isUnlit && (emission > 0.0f || isGlowLight);

    if (isWater) flags |= kVertexFlagWater;
    if (isFoliage) flags |= kVertexFlagFoliage;
    if (isEmissive) flags |= kVertexFlagEmissive;

    out.packedFlags = flags;
    out.emission = emission;

    if (isEmissive) {
        out.materialId = 5u;
        out.roughness = 0.50f;
    } else if (isWater) {
        out.materialId = 3u;
        out.roughness = 0.08f;
    } else if (isGlassOrIce || outAlphaMode == kAlphaModeTranslucent) {
        out.materialId = 4u;
        out.roughness = 0.15f;
    } else if (isFoliage || outAlphaMode == kAlphaModeCutout) {
        out.materialId = 2u;
        out.roughness = 0.80f;
    } else {
        out.materialId = 1u;
        out.roughness = 0.85f;
    }

    if ((mat.packedData & gpu::Vertex::useLightBit) != 0u) {
        const bool overridden = (mat.packedData & gpu::Vertex::emissionOverrideBit) != 0u;
        const uint32_t rawBlock = overridden ? (mat.light & 0xFFu) : (mat.light & 0xFFFFu);
        const uint32_t rawSky = overridden ? ((mat.light >> 16u) & 0xFFu) : ((mat.light >> 16u) & 0xFFFFu);
        const bool scaled16 = rawBlock > 15u || rawSky > 15u;
        const uint32_t blockLight = std::min(15u, scaled16 ? (rawBlock >> 4u) : rawBlock);
        const uint32_t skyLight = std::min(15u, scaled16 ? (rawSky >> 4u) : rawSky);
        out.lightUvPacked = (blockLight & 0xFFFFu) | ((skyLight & 0xFFFFu) << 16u);
    } else {
        out.lightUvPacked = 0x000F0000u;
    }
    out.reserved = 0u;
}

// Fills missing vertex normals from triangle geometric normals so every exported vertex carries a valid unit normal.
void fillFallbackNormals(std::vector<RlSceneVertex> &vertices,
                         const std::vector<uint32_t> &indices,
                         const std::vector<uint8_t> &hasNormal) {
    if (indices.size() < 3 || vertices.size() != hasNormal.size()) return;
    for (size_t i = 0; i + 2 < indices.size(); i += 3) {
        const uint32_t i0 = indices[i + 0];
        const uint32_t i1 = indices[i + 1];
        const uint32_t i2 = indices[i + 2];
        if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size()) continue;
        if (hasNormal[i0] && hasNormal[i1] && hasNormal[i2]) continue;
        const glm::vec3 p0(vertices[i0].pos[0], vertices[i0].pos[1], vertices[i0].pos[2]);
        const glm::vec3 p1(vertices[i1].pos[0], vertices[i1].pos[1], vertices[i1].pos[2]);
        const glm::vec3 p2(vertices[i2].pos[0], vertices[i2].pos[1], vertices[i2].pos[2]);
        const glm::vec3 crossN = glm::cross(p1 - p0, p2 - p0);
        const float len = glm::length(crossN);
        const glm::vec3 gn = (std::isfinite(len) && len > 1e-8f) ? (crossN / len) : glm::vec3(0.0f, 1.0f, 0.0f);
        for (uint32_t idx : {i0, i1, i2}) {
            if (!hasNormal[idx]) {
                vertices[idx].normal[0] = gn.x;
                vertices[idx].normal[1] = gn.y;
                vertices[idx].normal[2] = gn.z;
            }
        }
    }
}

bool unpackSectionFromGpuBytes(const uint8_t *buf,
                               size_t bufSize,
                               const std::vector<ChunkGeometryMeta> &metas,
                               std::vector<RlSceneVertex> &outVertices,
                               std::vector<uint32_t> &outIndices,
                               std::vector<uint32_t> &outSubmeshMetaTriples, // [vOff, vCnt, iOff, iCnt, alpha, gtype]
                               std::set<uint32_t> &outRawTexIds) {
    outVertices.clear();
    outIndices.clear();
    outSubmeshMetaTriples.clear();

    std::vector<uint8_t> hasNormal;
    for (const ChunkGeometryMeta &meta : metas) {
        if (meta.vertexCount == 0 || meta.indexCount == 0 || (meta.indexCount % 3u) != 0u) continue;

        const size_t idxElemSize = meta.shortIndices ? sizeof(uint16_t) : sizeof(uint32_t);
        const size_t idxBytes = static_cast<size_t>(meta.indexCount) * idxElemSize;
        const size_t posStride = meta.wide ? 16u : 8u;
        const size_t posBytes = static_cast<size_t>(meta.vertexCount) * posStride;
        const size_t matBytes = meta.compactMaterial ? (5u + static_cast<size_t>(meta.vertexCount) * 5u) * sizeof(uint32_t)
                                                     : static_cast<size_t>(meta.vertexCount) * sizeof(MaterialVertex);

        if (meta.indexOffset > bufSize || idxBytes > bufSize - meta.indexOffset) return false;
        if (meta.restPositionOffset > bufSize || posBytes > bufSize - meta.restPositionOffset) return false;
        if (meta.materialOffset > bufSize || matBytes > bufSize - meta.materialOffset) return false;

        const uint32_t baseVertex = static_cast<uint32_t>(outVertices.size());
        const uint32_t baseIndex = static_cast<uint32_t>(outIndices.size());
        outVertices.reserve(outVertices.size() + meta.vertexCount);
        hasNormal.reserve(hasNormal.size() + meta.vertexCount);
        outIndices.reserve(outIndices.size() + meta.indexCount);

        MaterialVertex compactHeader{};
        const uint8_t *matPtr = buf + meta.materialOffset;
        if (meta.compactMaterial) {
            uint32_t headerWords[5]{};
            std::memcpy(headerWords, matPtr, sizeof(headerWords));
            compactHeader.textures = headerWords[0];
            compactHeader.overlay = headerWords[1];
            compactHeader.glintUV = headerWords[2];
            compactHeader.albedoEmission = std::bit_cast<float>(headerWords[3]);
            compactHeader.packedData = headerWords[4];
        }

        uint32_t submeshAlphaMode = kAlphaModeOpaque;
        bool alphaSet = false;
        const uint8_t *posPtr = buf + meta.restPositionOffset;

        for (uint32_t v = 0; v < meta.vertexCount; ++v) {
            glm::vec3 pos(0.0f);
            if (meta.wide) {
                float p[3]{};
                std::memcpy(p, posPtr + static_cast<size_t>(v) * 16u, sizeof(p));
                pos = glm::vec3(p[0], p[1], p[2]);
            } else {
                uint32_t words[2]{};
                std::memcpy(words, posPtr + static_cast<size_t>(v) * 8u, sizeof(words));
                const glm::vec2 xy = glm::unpackHalf2x16(words[0]);
                const glm::vec2 zw = glm::unpackHalf2x16(words[1]);
                pos = glm::vec3(xy.x, xy.y, zw.x);
            }

            MaterialVertex mat{};
            if (meta.compactMaterial) {
                mat = compactHeader;
                uint32_t vWords[5]{};
                std::memcpy(vWords, matPtr + (5u + static_cast<size_t>(v) * 5u) * sizeof(uint32_t), sizeof(vWords));
                mat.normal = vWords[0];
                mat.color = vWords[1];
                mat.u = std::bit_cast<float>(vWords[2]);
                mat.v = std::bit_cast<float>(vWords[3]);
                mat.light = vWords[4];
            } else {
                std::memcpy(&mat, matPtr + static_cast<size_t>(v) * sizeof(MaterialVertex), sizeof(MaterialVertex));
            }

            RlSceneVertex dst{};
            uint32_t vAlpha = kAlphaModeOpaque;
            bool vHasNorm = false;
            buildRlSceneVertex(pos, mat, meta.geometryType, dst, vAlpha, vHasNorm);
            if (!alphaSet) {
                submeshAlphaMode = vAlpha;
                alphaSet = true;
            }
            if (dst.textureId != kInvalidTextureId) {
                outRawTexIds.insert(dst.textureId);
            }
            outVertices.push_back(dst);
            hasNormal.push_back(vHasNorm ? 1u : 0u);
        }

        const uint8_t *idxPtr = buf + meta.indexOffset;
        for (uint32_t i = 0; i < meta.indexCount; ++i) {
            uint32_t localIdx = 0u;
            if (meta.shortIndices) {
                uint16_t s = 0u;
                std::memcpy(&s, idxPtr + static_cast<size_t>(i) * sizeof(uint16_t), sizeof(uint16_t));
                localIdx = s;
            } else {
                std::memcpy(&localIdx, idxPtr + static_cast<size_t>(i) * sizeof(uint32_t), sizeof(uint32_t));
            }
            if (localIdx >= meta.vertexCount) return false;
            outIndices.push_back(baseVertex + localIdx);
        }

        outSubmeshMetaTriples.push_back(baseVertex);
        outSubmeshMetaTriples.push_back(meta.vertexCount);
        outSubmeshMetaTriples.push_back(baseIndex);
        outSubmeshMetaTriples.push_back(meta.indexCount);
        outSubmeshMetaTriples.push_back(submeshAlphaMode);
        outSubmeshMetaTriples.push_back(static_cast<uint32_t>(meta.geometryType));
    }

    fillFallbackNormals(outVertices, outIndices, hasNormal);
    return true;
}

bool supportedTextureFormat(VkFormat fmt, size_t &outSrcTexelBytes, bool &outSrgb) {
    outSrgb = false;
    switch (fmt) {
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_B8G8R8A8_UNORM:
            outSrcTexelBytes = 4;
            return true;
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_SRGB:
            outSrcTexelBytes = 4;
            outSrgb = true;
            return true;
        case VK_FORMAT_R8_UNORM:
            outSrcTexelBytes = 1;
            return true;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            outSrcTexelBytes = 8;
            return true;
        default:
            return false;
    }
}

void convertToRgba8(VkFormat fmt, const uint8_t *src, size_t pixelCount, std::vector<uint8_t> &dst) {
    dst.resize(pixelCount * 4u);
    if (fmt == VK_FORMAT_R8G8B8A8_UNORM || fmt == VK_FORMAT_R8G8B8A8_SRGB) {
        std::memcpy(dst.data(), src, pixelCount * 4u);
    } else if (fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB) {
        for (size_t i = 0; i < pixelCount; ++i) {
            dst[i * 4u + 0u] = src[i * 4u + 2u];
            dst[i * 4u + 1u] = src[i * 4u + 1u];
            dst[i * 4u + 2u] = src[i * 4u + 0u];
            dst[i * 4u + 3u] = src[i * 4u + 3u];
        }
    } else if (fmt == VK_FORMAT_R8_UNORM) {
        for (size_t i = 0; i < pixelCount; ++i) {
            const uint8_t r = src[i];
            dst[i * 4u + 0u] = r;
            dst[i * 4u + 1u] = r;
            dst[i * 4u + 2u] = r;
            dst[i * 4u + 3u] = 255u;
        }
    } else if (fmt == VK_FORMAT_R16G16B16A16_SFLOAT) {
        for (size_t i = 0; i < pixelCount; ++i) {
            uint16_t h[4]{};
            std::memcpy(h, src + i * 8u, sizeof(h));
            dst[i * 4u + 0u] = floatToUnorm8(glm::unpackHalf1x16(h[0]));
            dst[i * 4u + 1u] = floatToUnorm8(glm::unpackHalf1x16(h[1]));
            dst[i * 4u + 2u] = floatToUnorm8(glm::unpackHalf1x16(h[2]));
            dst[i * 4u + 3u] = floatToUnorm8(glm::unpackHalf1x16(h[3]));
        }
    }
}

VkPipelineStageFlags2 textureReaderStages() {
    return VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | gpu::Device::tracingStages() | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
}

} // namespace

std::atomic<bool> HybridCapture::active_{false};

HybridCapture &HybridCapture::instance() {
    static HybridCapture capture;
    return capture;
}

void HybridCapture::resetSessionLocked() {
    if (framesFile_.is_open()) framesFile_.close();
    if (eventsFile_.is_open()) eventsFile_.close();
    recordedFrames_ = 0;
    capturedGeneration_ = 0;
    framesBytesWritten_ = 0;
    totalBytesWritten_ = 0;
    eventCount_ = 0;
    framesSha_.reset();
    eventsSha_.reset();
    buffers_.clear();
    textures_.clear();
    sections_.clear();
    rawTexIdToManifest_.clear();
    skippedRawTexIds_.clear();
    sectionRevisions_.clear();
    trackedSections_.clear();
    pendingEvents_.clear();
    pendingAbortReason_.clear();
}

void HybridCapture::failLocked(const std::string &reason) {
    resetSessionLocked();
    if (!stagingDir_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(stagingDir_, ec);
    }
    state_ = State::Failed;
    detail_ = reason;
    active_.store(false, std::memory_order_release);
    radiante::err() << "[HybridCapture] failed: " << reason << std::endl;
}

bool HybridCapture::startCapture(const std::string &name, int radiusBlocks, int frameCount) {
    const std::string safeName = sanitizeSceneId(name);
    const int clampedRadius = std::clamp(radiusBlocks, 16, 256);
    const int clampedFrames = std::clamp(frameCount, 1, 1800);

    std::scoped_lock lock(mutex_);
    if (state_ == State::Armed || state_ == State::Recording || inFrameWork_) {
        radiante::err() << "[HybridCapture] cannot start '" << safeName << "': capture already active" << std::endl;
        return false;
    }
    if (Renderer::folderPath.empty()) {
        detail_ = "renderer_folder_not_initialized";
        state_ = State::Failed;
        return false;
    }

    resetSessionLocked();
    sceneId_ = safeName;
    radiusBlocks_ = clampedRadius;
    targetFrames_ = static_cast<uint32_t>(clampedFrames);

    const std::filesystem::path capturesRoot = Renderer::folderPath / "captures";
    stagingDir_ = capturesRoot / (safeName + ".rlscene.tmp");
    finalDir_ = capturesRoot / (safeName + ".rlscene");

    std::error_code ec;
    std::filesystem::remove_all(stagingDir_, ec);
    ec.clear();
    std::filesystem::create_directories(stagingDir_ / "meshes", ec);
    if (!ec) std::filesystem::create_directories(stagingDir_ / "textures", ec);
    if (!ec) std::filesystem::create_directories(stagingDir_ / "cameras", ec);
    if (ec) {
        failLocked("create_staging_dir_failed");
        return false;
    }

    framesFile_.open(stagingDir_ / "cameras" / "frames.bin", std::ios::binary | std::ios::trunc);
    eventsFile_.open(stagingDir_ / "events.jsonl", std::ios::binary | std::ios::trunc);
    if (!framesFile_.is_open() || !eventsFile_.is_open()) {
        failLocked("open_output_streams_failed");
        return false;
    }

    importantUploadPending_.store(false, std::memory_order_relaxed);
    state_ = State::Armed;
    detail_ = "armed:" + safeName;
    active_.store(true, std::memory_order_release);

    radiante::out() << "[HybridCapture] armed id=" << safeName << " radius=" << clampedRadius
                    << " frames=" << clampedFrames << std::endl;
    return true;
}

void HybridCapture::cancel() {
    std::scoped_lock lock(mutex_);
    if (state_ != State::Armed && state_ != State::Recording) return;
    if (inFrameWork_) {
        pendingAbortReason_ = "cancelled";
        active_.store(false, std::memory_order_release);
        return;
    }
    failLocked("cancelled");
}

int HybridCapture::pollStatus(std::string &outDetail) {
    std::scoped_lock lock(mutex_);
    outDetail = detail_;
    switch (state_) {
        case State::Idle:
            return kStatusIdle;
        case State::Armed:
        case State::Recording:
            return kStatusRecording;
        case State::Done:
            state_ = State::Idle;
            detail_.clear();
            return kStatusDone;
        case State::Failed:
            state_ = State::Idle;
            detail_.clear();
            return kStatusFailed;
    }
    return kStatusIdle;
}

void HybridCapture::onWorldReset() {
    std::scoped_lock lock(mutex_);
    if (state_ != State::Armed && state_ != State::Recording) return;
    if (inFrameWork_) {
        if (pendingAbortReason_.empty()) pendingAbortReason_ = "dimension_or_world_reset";
        active_.store(false, std::memory_order_release);
        return;
    }
    failLocked("dimension_or_world_reset");
}

void HybridCapture::onChunkRemoved(int64_t slotId, uint64_t generation) {
    std::scoped_lock lock(mutex_);
    if (state_ != State::Recording || !pendingAbortReason_.empty()) return;
    if (generation != capturedGeneration_) return;
    if (trackedSections_.find(slotId) == trackedSections_.end()) return;

    // Coalesce multiple events for the same slot within a single frame: latest wins.
    for (auto it = pendingEvents_.begin(); it != pendingEvents_.end();) {
        if (it->slotId == slotId) {
            it = pendingEvents_.erase(it);
        } else {
            ++it;
        }
    }
    PendingEvent ev;
    ev.kind = PendingEvent::Kind::Remove;
    ev.slotId = slotId;
    pendingEvents_.push_back(std::move(ev));
}

void HybridCapture::onChunkSwapIn(int64_t slotId,
                                  int x,
                                  int y,
                                  int z,
                                  uint64_t generation,
                                  bool important,
                                  const std::vector<World::GeometryTypes> &geometryTypes,
                                  const std::vector<std::vector<PBRVertex>> &vertices) {
    if (important) {
        importantUploadPending_.store(true, std::memory_order_release);
    }

    bool shouldRecord = false;
    bool wasTracked = false;
    {
        std::scoped_lock lock(mutex_);
        if (state_ != State::Recording || !pendingAbortReason_.empty()) return;
        if (generation != capturedGeneration_) return;
        wasTracked = trackedSections_.find(slotId) != trackedSections_.end();
        const bool inRadius = sectionWithinRadius(x, y, z, captureCenterPos_, static_cast<double>(radiusBlocks_));
        shouldRecord = wasTracked || inRadius;
    }
    if (!shouldRecord) return;

    // Convert CPU PBRVertex quads outside HybridCapture::mutex_.
    PendingEvent ev;
    ev.slotId = slotId;
    ev.originBlocks[0] = x;
    ev.originBlocks[1] = y;
    ev.originBlocks[2] = z;

    std::vector<uint8_t> hasNormal;
    for (size_t g = 0; g < vertices.size(); ++g) {
        const auto &geomVerts = vertices[g];
        const uint32_t vCount = static_cast<uint32_t>(geomVerts.size());
        const uint32_t quadCount = vCount / 4u;
        if (quadCount == 0) continue;

        const World::GeometryTypes gType = g < geometryTypes.size() ? geometryTypes[g] : World::WORLD_SOLID;
        const uint32_t baseVertex = static_cast<uint32_t>(ev.vertices.size());
        const uint32_t baseIndex = static_cast<uint32_t>(ev.indices.size());
        const uint32_t usedVerts = quadCount * 4u;
        const uint32_t idxCount = quadCount * 6u;

        ev.vertices.reserve(ev.vertices.size() + usedVerts);
        hasNormal.reserve(hasNormal.size() + usedVerts);
        ev.indices.reserve(ev.indices.size() + idxCount);

        uint32_t submeshAlpha = kAlphaModeOpaque;
        bool alphaSet = false;
        for (uint32_t v = 0; v < usedVerts; ++v) {
            const PBRVertex &src = geomVerts[v];
            const MaterialVertex mat = gpu::Vertex::makeMaterialVertex(src);
            RlSceneVertex dst{};
            uint32_t vAlpha = kAlphaModeOpaque;
            bool vHasNorm = false;
            buildRlSceneVertex(src.pos, mat, gType, dst, vAlpha, vHasNorm);
            if (!alphaSet) {
                submeshAlpha = vAlpha;
                alphaSet = true;
            }
            ev.vertices.push_back(dst);
            hasNormal.push_back(vHasNorm ? 1u : 0u);
        }

        for (uint32_t q = 0; q < quadCount; ++q) {
            const uint32_t corner = baseVertex + q * 4u;
            ev.indices.push_back(corner + 0u);
            ev.indices.push_back(corner + 1u);
            ev.indices.push_back(corner + 2u);
            ev.indices.push_back(corner + 2u);
            ev.indices.push_back(corner + 3u);
            ev.indices.push_back(corner + 0u);
        }

        ev.submeshes.push_back(SubmeshRecord{
            .vertexOffset = baseVertex,
            .vertexCount = usedVerts,
            .indexOffset = baseIndex,
            .indexCount = idxCount,
            .alphaMode = submeshAlpha,
            .geometryType = static_cast<uint32_t>(gType),
        });
    }

    if (ev.indices.empty()) {
        if (!wasTracked) return;
        ev.kind = PendingEvent::Kind::Remove;
        ev.vertices.clear();
        ev.submeshes.clear();
    } else {
        ev.kind = PendingEvent::Kind::Patch;
        fillFallbackNormals(ev.vertices, ev.indices, hasNormal);
    }

    std::scoped_lock lock(mutex_);
    if (state_ != State::Recording || !pendingAbortReason_.empty() || generation != capturedGeneration_) return;
    for (auto it = pendingEvents_.begin(); it != pendingEvents_.end();) {
        if (it->slotId == slotId) {
            it = pendingEvents_.erase(it);
        } else {
            ++it;
        }
    }
    pendingEvents_.push_back(std::move(ev));
}

bool HybridCapture::writeBinaryFile(const std::string &bufferId,
                                    const std::filesystem::path &relPath,
                                    const std::string &kind,
                                    const std::string &format,
                                    uint32_t stride,
                                    uint64_t count,
                                    const void *data,
                                    size_t bytes,
                                    std::string &outSha256,
                                    std::string &outError) {
    if (bytes > kMaxSingleBufferBytes) {
        outError = "single_buffer_cap_exceeded:" + relPath.generic_string();
        return false;
    }
    if (totalBytesWritten_ + bytes > kMaxTotalSceneBytes) {
        outError = "total_scene_cap_exceeded";
        return false;
    }

    const std::filesystem::path fullPath = stagingDir_ / relPath;
    std::ofstream out(fullPath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        outError = "open_file_failed:" + relPath.generic_string();
        return false;
    }
    if (bytes > 0) {
        out.write(static_cast<const char *>(data), static_cast<std::streamsize>(bytes));
        if (!out.good()) {
            outError = "write_file_failed:" + relPath.generic_string();
            return false;
        }
    }
    out.close();

    outSha256 = InlineSha256::hashBytesHex(data, bytes);
    totalBytesWritten_ += bytes;

    buffers_.push_back(BufferRecord{
        .id = bufferId,
        .path = relPath.generic_string(),
        .kind = kind,
        .format = format,
        .offset = 0,
        .stride = stride,
        .count = count,
        .byteLength = bytes,
        .sha256 = outSha256,
    });
    return true;
}

bool HybridCapture::captureTexture(Framework &framework,
                                   uint32_t rawTexId,
                                   uint32_t &outManifestIndex,
                                   std::string &outError) {
    if (auto it = rawTexIdToManifest_.find(rawTexId); it != rawTexIdToManifest_.end()) {
        outManifestIndex = it->second;
        return true;
    }
    if (skippedRawTexIds_.find(rawTexId) != skippedRawTexIds_.end()) {
        outManifestIndex = kInvalidTextureId;
        return true;
    }
    // Match m1c_gbuffer.frag descriptor array limit (uTextures[64]).
    if (textures_.size() >= 64u) {
        skippedRawTexIds_.insert(rawTexId);
        outManifestIndex = kInvalidTextureId;
        return true;
    }

    auto textures = Renderer::instance().textures();
    if (textures == nullptr) {
        skippedRawTexIds_.insert(rawTexId);
        outManifestIndex = kInvalidTextureId;
        return true;
    }
    auto image = textures->texture(rawTexId);
    if (image == nullptr) {
        skippedRawTexIds_.insert(rawTexId);
        outManifestIndex = kInvalidTextureId;
        return true;
    }

    const uint32_t width = image->width();
    const uint32_t height = image->height();
    const VkFormat format = image->vkFormat();
    size_t srcTexelBytes = 0;
    bool isSrgb = false;
    if (width == 0 || height == 0 || width > kMaxTextureDim || height > kMaxTextureDim ||
        !supportedTextureFormat(format, srcTexelBytes, isSrgb) ||
        image->state().layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        skippedRawTexIds_.insert(rawTexId);
        outManifestIndex = kInvalidTextureId;
        return true;
    }

    const uint64_t pixelCount = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    const uint64_t srcBytes = pixelCount * static_cast<uint64_t>(srcTexelBytes);
    const uint64_t rgbaBytes = pixelCount * 4ull;
    if (srcBytes > kMaxSingleBufferBytes || rgbaBytes > kMaxSingleBufferBytes) {
        outError = "texture_exceeds_single_buffer_cap";
        return false;
    }

    auto device = framework.device();
    auto vma = framework.vma();
    auto staging =
        gpu::HostVisibleBuffer::create(vma, device, static_cast<size_t>(srcBytes), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    auto cmd = gpu::CommandBuffer::create(device, framework.mainCommandPool());
    auto fence = gpu::Fence::create(device);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};

    cmd->begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    cmd->sync({{image, gpu::ImageUsage::TransferSrc, VK_PIPELINE_STAGE_2_TRANSFER_BIT}});
    vkCmdCopyImageToBuffer(cmd->vkCommandBuffer(), image->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           staging->vkBuffer(), 1, &region);
    cmd->sync({{image, gpu::ImageUsage::Sampled, textureReaderStages()}});
    cmd->memoryBarrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                       VK_ACCESS_2_HOST_READ_BIT);
    cmd->end();

    cmd->submitMainQueueIndividual(device, fence);
    const VkResult waitRes = vkWaitForFences(device->vkDevice(), 1, &fence->vkFence(), VK_TRUE, UINT64_MAX);
    if (waitRes != VK_SUCCESS) {
        gpu::diagnostics::onResult(waitRes, device->mainVkQueue(), device->secondaryQueue());
        outError = "texture_readback_fence_failed";
        return false;
    }

    staging->downloadFromBuffer();
    std::vector<uint8_t> rgbaPixels;
    convertToRgba8(format, static_cast<const uint8_t *>(staging->mappedPtr()), static_cast<size_t>(pixelCount),
                   rgbaPixels);

    const std::string texName = "tex_" + std::to_string(rawTexId);
    const std::filesystem::path relPath = std::filesystem::path("textures") / (texName + ".rgba8");
    // Minecraft block/entity atlases carry sRGB-encoded RGBA8 texels even when stored as R8G8B8A8_UNORM.
    const std::string texFormat = "rgba8_srgb";
    std::string sha256;
    if (!writeBinaryFile(texName, relPath, "texture", texFormat, 4u, pixelCount, rgbaPixels.data(), rgbaPixels.size(),
                         sha256, outError)) {
        return false;
    }

    const uint32_t manifestIdx = static_cast<uint32_t>(textures_.size());
    textures_.push_back(TextureRecord{
        .id = manifestIdx,
        .sourceId = rawTexId,
        .name = texName,
        .bufferId = texName,
        .path = relPath.generic_string(),
        .width = width,
        .height = height,
        .format = texFormat,
        .srgb = isSrgb,
        .byteLength = rgbaPixels.size(),
        .sha256 = sha256,
    });
    rawTexIdToManifest_[rawTexId] = manifestIdx;
    outManifestIndex = manifestIdx;
    return true;
}

bool HybridCapture::writeSectionFiles(int64_t slotId,
                                      uint32_t revision,
                                      const int originBlocks[3],
                                      std::vector<RlSceneVertex> &vertices,
                                      const std::vector<uint32_t> &indices,
                                      const std::vector<SubmeshRecord> &submeshes,
                                      Framework &framework,
                                      SectionRecord &outSection,
                                      std::string &outError) {
    // Remap raw Radiante texture IDs to dense manifest.textures indices, capturing newly seen textures lazily.
    for (RlSceneVertex &v : vertices) {
        if (v.textureId == kInvalidTextureId) continue;
        uint32_t mapped = kInvalidTextureId;
        if (!captureTexture(framework, v.textureId, mapped, outError)) return false;
        v.textureId = mapped;
    }

    const uint64_t vBytes = static_cast<uint64_t>(vertices.size()) * kVertexStrideBytes;
    const uint64_t iBytes = static_cast<uint64_t>(indices.size()) * sizeof(uint32_t);
    if (vBytes > kMaxSingleBufferBytes || iBytes > kMaxSingleBufferBytes) {
        outError = "section_buffer_cap_exceeded";
        return false;
    }

    std::vector<uint8_t> encodedVerts(static_cast<size_t>(vBytes));
    for (size_t i = 0; i < vertices.size(); ++i) {
        encodeRlSceneVertex(vertices[i], encodedVerts.data() + i * kVertexStrideBytes);
    }

    std::vector<uint8_t> encodedIndices(static_cast<size_t>(iBytes));
    for (size_t i = 0; i < indices.size(); ++i) {
        detail::writeU32LE(encodedIndices.data() + i * sizeof(uint32_t), indices[i]);
    }

    const std::string secId = "sec_" + std::to_string(slotId);
    const std::string stem = secId + "_r" + std::to_string(revision);
    const std::string vBufId = stem + "_vbuf";
    const std::string iBufId = stem + "_ibuf";
    const std::filesystem::path vRel = std::filesystem::path("meshes") / (stem + ".vbuf");
    const std::filesystem::path iRel = std::filesystem::path("meshes") / (stem + ".ibuf");

    std::string vSha;
    std::string iSha;
    if (!writeBinaryFile(vBufId, vRel, "vertex", "rl_scene_vertex_v1", kVertexStrideBytes, vertices.size(),
                         encodedVerts.data(), encodedVerts.size(), vSha, outError)) {
        return false;
    }
    if (!writeBinaryFile(iBufId, iRel, "index", "uint32", sizeof(uint32_t), indices.size(), encodedIndices.data(),
                         encodedIndices.size(), iSha, outError)) {
        return false;
    }

    uint32_t dominantAlpha = kAlphaModeOpaque;
    if (!submeshes.empty()) {
        dominantAlpha = submeshes.front().alphaMode;
        for (const SubmeshRecord &s : submeshes) {
            if (s.alphaMode == kAlphaModeOpaque) {
                dominantAlpha = kAlphaModeOpaque;
                break;
            }
        }
    }

    outSection = SectionRecord{
        .id = secId,
        .slotId = slotId,
        .revision = revision,
        .alphaMode = dominantAlpha,
        .originBlocks = {originBlocks[0], originBlocks[1], originBlocks[2]},
        .vertexBufferId = vBufId,
        .indexBufferId = iBufId,
        .vertexCount = static_cast<uint32_t>(vertices.size()),
        .indexCount = static_cast<uint32_t>(indices.size()),
        .submeshes = submeshes,
    };
    return true;
}

void HybridCapture::appendEventLine(const std::string &jsonLine) {
    const std::string line = jsonLine + "\n";
    eventsFile_.write(line.data(), static_cast<std::streamsize>(line.size()));
    eventsSha_.update(line.data(), line.size());
    totalBytesWritten_ += line.size();
    eventCount_++;
}

bool HybridCapture::finalizeCapture(std::string &outError) {
    framesFile_.flush();
    eventsFile_.flush();
    const bool streamsOk = framesFile_.good() && eventsFile_.good();
    framesFile_.close();
    eventsFile_.close();
    if (!streamsOk) {
        outError = "stream_flush_failed";
        return false;
    }

    const std::string framesShaHex = framesSha_.finalHex();
    (void)eventsSha_.finalHex();

    // Register cameras/frames.bin at the front of buffers list.
    BufferRecord framesBuf{
        .id = "cameras_frames",
        .path = "cameras/frames.bin",
        .kind = "frame_records",
        .format = "rl_frame_record_v1",
        .offset = 0,
        .stride = kFrameRecordBytes,
        .count = recordedFrames_,
        .byteLength = framesBytesWritten_,
        .sha256 = framesShaHex,
    };

    nlohmann::json manifest;
    manifest["schema"] = kSchema;
    manifest["majorVersion"] = kMajorVersion;
    manifest["id"] = sceneId_;
    manifest["source"] = {
        {"kind", "minecraft_capture"},
        {"generator", "radiante_hybrid_capture"},
        {"revision", kMajorVersion},
        {"minecraftVersion", "26.4.1"},
        {"radiusBlocks", radiusBlocks_},
        {"generation", capturedGeneration_},
    };
    manifest["units"] = {
        {"blockMeters", 1.0},
        {"up", "+Y"},
        {"uvOrigin", "top-left"},
    };
    manifest["worldOriginBlocks"] = {worldOriginBlocks_[0], worldOriginBlocks_[1], worldOriginBlocks_[2]};
    manifest["frame"] = {
        {"dt", 1.0 / 60.0},
        {"seed", firstFrameSeed_},
        {"first", 0u},
        {"last", recordedFrames_ > 0 ? recordedFrames_ - 1u : 0u},
        {"count", recordedFrames_},
        {"width", firstFrameWidth_},
        {"height", firstFrameHeight_},
    };
    manifest["camera"] = {
        {"framesBuffer", framesBuf.id},
    };
    manifest["weather"] = {
        {"rain", std::clamp(initialRainGradient_, 0.0f, 1.0f)},
        {"sunEnabled", initialSunEnabled_},
        {"skyType", initialSkyType_},
    };
    manifest["events"] = "events.jsonl";

    auto encodeBuf = [](const BufferRecord &b) {
        return nlohmann::json{
            {"id", b.id},         {"path", b.path},         {"kind", b.kind},       {"format", b.format},
            {"endian", "little"}, {"offset", b.offset},     {"stride", b.stride},   {"count", b.count},
            {"byteLength", b.byteLength},                   {"sha256", b.sha256},
        };
    };

    nlohmann::json buffersJson = nlohmann::json::array();
    buffersJson.push_back(encodeBuf(framesBuf));
    for (const BufferRecord &b : buffers_) buffersJson.push_back(encodeBuf(b));
    manifest["buffers"] = std::move(buffersJson);

    nlohmann::json texturesJson = nlohmann::json::array();
    for (const TextureRecord &t : textures_) {
        texturesJson.push_back({
            {"id", t.id},
            {"name", t.name},
            {"width", t.width},
            {"height", t.height},
            {"format", t.format},
            {"buffer", t.bufferId},
            {"path", t.path},
        });
    }
    manifest["textures"] = std::move(texturesJson);

    auto encodeSubmeshes = [](const std::vector<SubmeshRecord> &subs) {
        nlohmann::json arr = nlohmann::json::array();
        for (const SubmeshRecord &s : subs) {
            arr.push_back({
                {"vertexOffset", s.vertexOffset},
                {"vertexCount", s.vertexCount},
                {"indexOffset", s.indexOffset},
                {"indexCount", s.indexCount},
                {"alphaMode", s.alphaMode},
                {"geometryType", s.geometryType},
            });
        }
        return arr;
    };

    nlohmann::json sectionsJson = nlohmann::json::array();
    for (const SectionRecord &sec : sections_) {
        sectionsJson.push_back({
            {"id", sec.id},
            {"originBlocks", {sec.originBlocks[0], sec.originBlocks[1], sec.originBlocks[2]}},
            {"vertexBuffer", sec.vertexBufferId},
            {"indexBuffer", sec.indexBufferId},
            {"vertexCount", sec.vertexCount},
            {"indexCount", sec.indexCount},
            {"revision", sec.revision},
            {"alphaMode", sec.alphaMode},
            {"submeshes", encodeSubmeshes(sec.submeshes)},
        });
    }
    manifest["sections"] = std::move(sectionsJson);

    const std::string manifestText = manifest.dump(2) + "\n";
    {
        std::ofstream mf(stagingDir_ / "manifest.json", std::ios::binary | std::ios::trunc);
        if (!mf.is_open()) {
            outError = "open_manifest_failed";
            return false;
        }
        mf.write(manifestText.data(), static_cast<std::streamsize>(manifestText.size()));
        mf.flush();
        if (!mf.good()) {
            outError = "write_manifest_failed";
            return false;
        }
    }

    // Atomically swap <safeName>.rlscene.tmp into <safeName>.rlscene (safe on Windows when destination exists).
    std::error_code ec;
    const std::filesystem::path backupDir = finalDir_.parent_path() / (sceneId_ + ".rlscene.old");
    std::filesystem::remove_all(backupDir, ec);
    ec.clear();

    bool movedOld = false;
    if (std::filesystem::exists(finalDir_, ec)) {
        ec.clear();
        std::filesystem::rename(finalDir_, backupDir, ec);
        if (ec) {
            ec.clear();
            std::filesystem::remove_all(finalDir_, ec);
        } else {
            movedOld = true;
        }
    }

    ec.clear();
    std::filesystem::rename(stagingDir_, finalDir_, ec);
    if (ec) {
        if (movedOld) {
            std::error_code rbEc;
            std::filesystem::rename(backupDir, finalDir_, rbEc);
        }
        outError = "atomic_rename_failed";
        return false;
    }

    if (movedOld) {
        std::error_code rmEc;
        std::filesystem::remove_all(backupDir, rmEc);
    }
    return true;
}

void HybridCapture::onFrame(Framework &framework, uint32_t outputWidth, uint32_t outputHeight) {
    if (!isActive()) return;

    Renderer &renderer = Renderer::instance();
    auto world = renderer.world();
    auto buffers = renderer.buffers();
    auto chunks = world != nullptr ? world->chunks() : nullptr;
    if (world == nullptr || buffers == nullptr || chunks == nullptr || !world->shouldRender()) {
        return;
    }

    // Read uniforms BEFORE touching HybridCapture::mutex_ (preserves leaf lock invariant).
    const gpu::Data::WorldUBO worldUbo = buffers->lastWrittenWorldUniform();
    const gpu::Data::SkyUBO skyUbo = buffers->lastWrittenSkyUniform();
    const uint32_t framesSinceTimeSet = buffers->framesSinceTimeSet();

    State currentState = State::Idle;
    int radiusBlocks = 48;
    {
        std::scoped_lock lock(mutex_);
        if (state_ != State::Armed && state_ != State::Recording) return;
        if (!pendingAbortReason_.empty()) {
            failLocked(pendingAbortReason_);
            return;
        }
        currentState = state_;
        radiusBlocks = radiusBlocks_;
        inFrameWork_ = true;
    }

    // Ensures inFrameWork_ is always cleared and any abort arriving mid-frame is applied cleanly.
    struct FrameWorkGuard {
        HybridCapture &self;
        ~FrameWorkGuard() {
            std::scoped_lock lock(self.mutex_);
            self.inFrameWork_ = false;
            if (!self.pendingAbortReason_.empty() &&
                (self.state_ == State::Armed || self.state_ == State::Recording)) {
                const std::string reason = self.pendingAbortReason_;
                self.failLocked(reason);
            }
        }
    } workGuard{*this};

    const VkExtent2D swapExtent = framework.swapchain()->vkExtent();
    const uint32_t rawW = outputWidth > 0 ? outputWidth : (swapExtent.width > 0 ? swapExtent.width : 1280u);
    const uint32_t rawH = outputHeight > 0 ? outputHeight : (swapExtent.height > 0 ? swapExtent.height : 720u);
    const uint32_t frameW = std::clamp(rawW, 1u, kMaxTextureDim);
    const uint32_t frameH = std::clamp(rawH, 1u, kMaxTextureDim);

    try {
        // ---- Frame 0: initial snapshot of occupied chunks within radius + referenced textures.
        if (currentState == State::Armed) {
            // If an important chunk swapped in since last frame, its GPU copy is still sitting in this frame's
            // unsubmitted upload command buffer: wait one frame so it executes before GPU readback.
            if (importantUploadPending_.exchange(false, std::memory_order_acq_rel)) {
                return;
            }

            const glm::dvec3 cameraPos(worldUbo.cameraPos.x, worldUbo.cameraPos.y, worldUbo.cameraPos.z);
            std::vector<ChunkSnapshotSlot> slots;
            const uint64_t gen = chunks->snapshotOccupiedWithin(cameraPos, static_cast<double>(radiusBlocks), slots);

            std::sort(slots.begin(), slots.end(),
                      [](const ChunkSnapshotSlot &a, const ChunkSnapshotSlot &b) { return a.id < b.id; });

            worldOriginBlocks_[0] = floorBlockOrigin16(cameraPos.x);
            worldOriginBlocks_[1] = floorBlockOrigin16(cameraPos.y);
            worldOriginBlocks_[2] = floorBlockOrigin16(cameraPos.z);
            firstFrameSeed_ = worldUbo.seed;
            firstFrameWidth_ = frameW;
            firstFrameHeight_ = frameH;
            initialSkyType_ = skyUbo.skyType;
            initialSunEnabled_ = skyUbo.skyType == 1u && glm::dot(skyUbo.sunDirection, skyUbo.sunDirection) > 1e-6f;
            initialRainGradient_ = finiteOr(skyUbo.rainGradient, 0.0f);
            initialThunderGradient_ = finiteOr(skyUbo.thunderGradient, 0.0f);
            initialWindStrength_ = finiteOr(worldUbo.windStrength, 0.0f);
            initialWindWeather_ = finiteOr(worldUbo.windWeather, 1.0f);

            struct DecodedSlot {
                int64_t slotId = 0;
                int origin[3]{0, 0, 0};
                std::vector<RlSceneVertex> vertices;
                std::vector<uint32_t> indices;
                std::vector<SubmeshRecord> submeshes;
            };

            std::vector<DecodedSlot> decodedSlots;
            decodedSlots.reserve(slots.size());
            std::set<uint32_t> referencedRawTexIds;

            // Chunked Vulkan GPU readback of geometryBuffers into a reusable host-visible staging buffer.
            if (!slots.empty()) {
                auto device = framework.device();
                auto vma = framework.vma();
                auto cmd = gpu::CommandBuffer::create(device, framework.mainCommandPool());
                auto fence = gpu::Fence::create(device);

                size_t stagingCap = kStagingBatchBytes;
                auto staging =
                    gpu::HostVisibleBuffer::create(vma, device, stagingCap, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

                struct CopyEntry {
                    size_t slotIndex = 0;
                    size_t dstOffset = 0;
                    size_t size = 0;
                };
                std::vector<CopyEntry> batch;

                auto flushBatch = [&](std::string &errOut) -> bool {
                    if (batch.empty()) return true;
                    vkResetFences(device->vkDevice(), 1, &fence->vkFence());
                    cmd->reset();
                    cmd->begin(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
                    cmd->memoryBarrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                    for (const CopyEntry &entry : batch) {
                        VkBufferCopy region{0, entry.dstOffset, entry.size};
                        vkCmdCopyBuffer(cmd->vkCommandBuffer(), slots[entry.slotIndex].geometryBuffer->vkBuffer(),
                                        staging->vkBuffer(), 1, &region);
                    }
                    cmd->memoryBarrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                       VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
                    cmd->end();

                    cmd->submitMainQueueIndividual(device, fence);
                    const VkResult waitRes = vkWaitForFences(device->vkDevice(), 1, &fence->vkFence(), VK_TRUE, UINT64_MAX);
                    if (waitRes != VK_SUCCESS) {
                        gpu::diagnostics::onResult(waitRes, device->mainVkQueue(), device->secondaryQueue());
                        errOut = "geometry_readback_fence_failed";
                        return false;
                    }

                    staging->downloadFromBuffer();
                    const auto *basePtr = static_cast<const uint8_t *>(staging->mappedPtr());
                    for (const CopyEntry &entry : batch) {
                        const ChunkSnapshotSlot &slot = slots[entry.slotIndex];
                        DecodedSlot decoded;
                        decoded.slotId = slot.id;
                        decoded.origin[0] = slot.x;
                        decoded.origin[1] = slot.y;
                        decoded.origin[2] = slot.z;

                        std::vector<uint32_t> flatSubmeshes;
                        if (!unpackSectionFromGpuBytes(basePtr + entry.dstOffset, entry.size, *slot.geometryMeta,
                                                       decoded.vertices, decoded.indices, flatSubmeshes,
                                                       referencedRawTexIds)) {
                            continue;
                        }
                        if (decoded.indices.empty()) continue;

                        for (size_t s = 0; s + 5 < flatSubmeshes.size(); s += 6) {
                            decoded.submeshes.push_back(SubmeshRecord{
                                .vertexOffset = flatSubmeshes[s + 0],
                                .vertexCount = flatSubmeshes[s + 1],
                                .indexOffset = flatSubmeshes[s + 2],
                                .indexCount = flatSubmeshes[s + 3],
                                .alphaMode = flatSubmeshes[s + 4],
                                .geometryType = flatSubmeshes[s + 5],
                            });
                        }
                        decodedSlots.push_back(std::move(decoded));
                    }
                    batch.clear();
                    return true;
                };

                size_t usedBytes = 0;
                std::string readbackErr;
                for (size_t i = 0; i < slots.size(); ++i) {
                    const ChunkSnapshotSlot &slot = slots[i];
                    if (slot.geometryBuffer == nullptr || slot.geometryMeta == nullptr || slot.geometryMeta->empty()) {
                        continue;
                    }
                    const size_t bufBytes = slot.geometryBuffer->size();
                    if (bufBytes == 0 || bufBytes > kMaxSingleBufferBytes) continue;

                    const size_t alignedUsed = (usedBytes + 15u) & ~size_t{15u};
                    if (!batch.empty() && alignedUsed + bufBytes > stagingCap) {
                        if (!flushBatch(readbackErr)) {
                            std::scoped_lock lock(mutex_);
                            failLocked(readbackErr);
                            return;
                        }
                        usedBytes = 0;
                    }
                    if (bufBytes > stagingCap) {
                        stagingCap = bufBytes;
                        staging =
                            gpu::HostVisibleBuffer::create(vma, device, stagingCap, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                    }
                    const size_t dstOffset = (usedBytes + 15u) & ~size_t{15u};
                    batch.push_back({i, dstOffset, bufBytes});
                    usedBytes = dstOffset + bufBytes;
                }
                if (!flushBatch(readbackErr)) {
                    std::scoped_lock lock(mutex_);
                    failLocked(readbackErr);
                    return;
                }
            }

            // Read back all unique textures referenced by Frame 0 sections in deterministic ascending ID order.
            std::string ioErr;
            for (uint32_t rawTexId : referencedRawTexIds) {
                uint32_t mappedIdx = kInvalidTextureId;
                if (!captureTexture(framework, rawTexId, mappedIdx, ioErr)) {
                    std::scoped_lock lock(mutex_);
                    failLocked(ioErr);
                    return;
                }
            }

            // Write Frame 0 sections (meshes/sec_<id>_r1.{vbuf,ibuf}).
            for (DecodedSlot &slot : decodedSlots) {
                SectionRecord secRec;
                if (!writeSectionFiles(slot.slotId, 1u, slot.origin, slot.vertices, slot.indices, slot.submeshes,
                                       framework, secRec, ioErr)) {
                    std::scoped_lock lock(mutex_);
                    failLocked(ioErr);
                    return;
                }
                sections_.push_back(std::move(secRec));
                sectionRevisions_[slot.slotId] = 1u;
                trackedSections_.insert(slot.slotId);
            }

            {
                std::scoped_lock lock(mutex_);
                if (!pendingAbortReason_.empty()) return;
                capturedGeneration_ = gen;
                captureCenterPos_ = cameraPos;
                pendingEvents_.clear();
                state_ = State::Recording;
                detail_ = "recording:" + sceneId_;
            }
            currentState = State::Recording;

            radiante::out() << "[HybridCapture] frame 0 snapshot id=" << sceneId_ << " sections=" << sections_.size()
                            << " textures=" << textures_.size() << " bytes=" << totalBytesWritten_ << std::endl;
        }

        // ---- Every frame 0 .. targetFrames_ - 1: flush live section events and append RlFrameRecord.
        if (currentState == State::Recording) {
            const uint32_t frameIdx = recordedFrames_;

            if (frameIdx > 0) {
                std::vector<PendingEvent> frameEvents;
                {
                    std::scoped_lock lock(mutex_);
                    if (!pendingAbortReason_.empty()) return;
                    frameEvents.swap(pendingEvents_);
                }

                uint32_t seq = 0;
                std::string ioErr;
                for (PendingEvent &ev : frameEvents) {
                    if (ev.kind == PendingEvent::Kind::Remove) {
                        bool wasTracked = false;
                        {
                            std::scoped_lock lock(mutex_);
                            wasTracked = trackedSections_.erase(ev.slotId) > 0;
                        }
                        if (!wasTracked) continue;
                        nlohmann::json line = {
                            {"frame", frameIdx},
                            {"seq", seq++},
                            {"op", "section.remove"},
                            {"id", "sec_" + std::to_string(ev.slotId)},
                        };
                        appendEventLine(line.dump());
                    } else {
                        const uint32_t nextRev = ++sectionRevisions_[ev.slotId];
                        SectionRecord secRec;
                        if (!writeSectionFiles(ev.slotId, nextRev, ev.originBlocks, ev.vertices, ev.indices,
                                               ev.submeshes, framework, secRec, ioErr)) {
                            std::scoped_lock lock(mutex_);
                            failLocked(ioErr);
                            return;
                        }
                        {
                            std::scoped_lock lock(mutex_);
                            trackedSections_.insert(ev.slotId);
                        }
                        nlohmann::json line = {
                            {"frame", frameIdx},
                            {"seq", seq++},
                            {"op", "section.patch"},
                            {"id", secRec.id},
                            {"originBlocks", {secRec.originBlocks[0], secRec.originBlocks[1], secRec.originBlocks[2]}},
                            {"vertexBuffer", secRec.vertexBufferId},
                            {"indexBuffer", secRec.indexBufferId},
                            {"vertexCount", secRec.vertexCount},
                            {"indexCount", secRec.indexCount},
                            {"revision", secRec.revision},
                            {"alphaMode", secRec.alphaMode},
                        };
                        appendEventLine(line.dump());
                    }
                }
            }

            if (totalBytesWritten_ + kFrameRecordBytes > kMaxTotalSceneBytes) {
                std::scoped_lock lock(mutex_);
                failLocked("total_scene_cap_exceeded");
                return;
            }

            RlFrameRecord rec{};
            rec.frameIndex = frameIdx;
            rec.seed = worldUbo.seed;
            rec.width = frameW;
            rec.height = frameH;
            rec.cameraPos[0] = finiteOrDouble(worldUbo.cameraPos.x, 0.0);
            rec.cameraPos[1] = finiteOrDouble(worldUbo.cameraPos.y, 0.0);
            rec.cameraPos[2] = finiteOrDouble(worldUbo.cameraPos.z, 0.0);
            auto copyMat4Finite = [](const glm::mat4 &m, float dst[16]) {
                const float *src = glm::value_ptr(m);
                bool allFinite = true;
                for (int k = 0; k < 16; ++k) {
                    if (!std::isfinite(src[k])) {
                        allFinite = false;
                        break;
                    }
                }
                if (allFinite) {
                    std::memcpy(dst, src, 16u * sizeof(float));
                } else {
                    const glm::mat4 id(1.0f);
                    std::memcpy(dst, glm::value_ptr(id), 16u * sizeof(float));
                }
            };
            // Undo RadianteRenderer.toRendererView's diag(-1, 1, -1) flip and normalize MC 26.4's reverse-Z
            // projection to standard Vulkan forward-Z [0, 1] so RenderLab offline replay matches in-game 1:1.
            const glm::mat4 rasterViewMat = hybrid_core::undoRadianteViewFlip(worldUbo.cameraEffectedViewMat);
            const glm::mat4 rasterProjMat = hybrid_core::normalizeVulkanForwardZProj(worldUbo.cameraProjMat);
            copyMat4Finite(rasterViewMat, rec.cameraViewMat);
            copyMat4Finite(rasterProjMat, rec.cameraProjMat);
            rec.cameraJitter[0] = finiteOr(worldUbo.cameraJitter.x, 0.0f);
            rec.cameraJitter[1] = finiteOr(worldUbo.cameraJitter.y, 0.0f);
            rec.gameTime = finiteOr(worldUbo.gameTime, 0.0f);
            rec.rainGradient = finiteOr(skyUbo.rainGradient, 0.0f);

            const float sunLen = glm::length(skyUbo.sunDirection);
            const bool hasSunDir = std::isfinite(sunLen) && sunLen > 1e-6f;
            if (hasSunDir) {
                const glm::vec3 sunUnit = skyUbo.sunDirection / sunLen;
                rec.sunDirection[0] = sunUnit.x;
                rec.sunDirection[1] = sunUnit.y;
                rec.sunDirection[2] = sunUnit.z;
            }
            rec.skyType = skyUbo.skyType;
            rec.windTime = finiteOr(worldUbo.windTime, 0.0f);
            rec.windStrength = finiteOr(worldUbo.windStrength, 0.0f);
            rec.windWeather = finiteOr(worldUbo.windWeather, 1.0f);
            rec.exposure = 1.0f;
            rec.fogColor[0] = finiteOr(worldUbo.fogColor.r, 0.6f);
            rec.fogColor[1] = finiteOr(worldUbo.fogColor.g, 0.72f);
            rec.fogColor[2] = finiteOr(worldUbo.fogColor.b, 0.88f);
            rec.fogColor[3] = finiteOr(worldUbo.fogColor.a, 1.0f);
            rec.fogStart = finiteOr(worldUbo.fogStart, 64.0f);
            rec.fogEnd = finiteOr(worldUbo.fogEnd, 256.0f);

            uint32_t frameFlags = 0u;
            // SkyType: 0 = none (Nether), 1 = Overworld, 2 = End.
            if (skyUbo.skyType == 1u && hasSunDir) frameFlags |= kFrameFlagSunEnabled;
            if (frameIdx == 0u || framesSinceTimeSet == 0u || skyUbo.biomeFogHeights.w > 0.5f) {
                frameFlags |= kFrameFlagHistoryReset;
            }
            rec.flags = frameFlags;

            uint8_t encodedFrame[kFrameRecordBytes]{};
            encodeRlFrameRecord(rec, encodedFrame);
            framesFile_.write(reinterpret_cast<const char *>(encodedFrame), kFrameRecordBytes);
            if (!framesFile_.good()) {
                std::scoped_lock lock(mutex_);
                failLocked("write_frame_record_failed");
                return;
            }
            framesSha_.update(encodedFrame, kFrameRecordBytes);
            framesBytesWritten_ += kFrameRecordBytes;
            totalBytesWritten_ += kFrameRecordBytes;
            recordedFrames_++;

            if (recordedFrames_ >= targetFrames_) {
                std::string finErr;
                if (!finalizeCapture(finErr)) {
                    std::scoped_lock lock(mutex_);
                    failLocked(finErr);
                    return;
                }

                const std::string summary = sceneId_ + ".rlscene (frames=" + std::to_string(recordedFrames_) +
                                            ", sections=" + std::to_string(sections_.size()) +
                                            ", textures=" + std::to_string(textures_.size()) +
                                            ", events=" + std::to_string(eventCount_) + ")";
                {
                    std::scoped_lock lock(mutex_);
                    resetSessionLocked();
                    state_ = State::Done;
                    detail_ = summary;
                    active_.store(false, std::memory_order_release);
                }
                radiante::out() << "[HybridCapture] completed " << summary << std::endl;
            }
        }
    } catch (const std::exception &e) {
        std::scoped_lock lock(mutex_);
        failLocked(std::string("exception:") + e.what());
    } catch (...) {
        std::scoped_lock lock(mutex_);
        failLocked("unknown_exception");
    }
}
