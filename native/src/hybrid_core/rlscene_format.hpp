#pragma once

// Header-only binary format contract for `.rlscene` v1 (`renderlab.scene/1`).
// Shared by BOTH `hybrid_core`/`renderlab` (reader/validator/replay) and
// `prismrt` (`HybridCapture` exporter) with zero external dependencies so the
// two sides can never drift on byte offsets, endianness, or flag encodings.

#include <array>
#include <bit>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace hybrid_core::rlscene_v1 {

inline constexpr const char *kSchema = "renderlab.scene/1";
inline constexpr uint32_t kMajorVersion = 1u;

inline constexpr uint32_t kVertexStrideBytes = 64u;
inline constexpr uint32_t kFrameRecordBytes = 256u;
inline constexpr uint32_t kInvalidTextureId = 0xFFFFFFFFu;

// Packed flags matching Radiante's PackedMaterialVertex / Hybrid material bits.
inline constexpr uint32_t kVertexFlagUseColorLayer = 1u << 0u;
inline constexpr uint32_t kVertexFlagUseTexture = 1u << 1u;
inline constexpr uint32_t kVertexFlagUseNormal = 1u << 2u;
inline constexpr uint32_t kVertexFlagAlphaCutout = 1u << 8u;
inline constexpr uint32_t kVertexFlagAlphaTranslucent = 1u << 9u;
inline constexpr uint32_t kVertexFlagWater = 1u << 12u;
inline constexpr uint32_t kVertexFlagFoliage = 1u << 13u;
inline constexpr uint32_t kVertexFlagEmissive = 1u << 14u;

inline constexpr uint32_t kFrameFlagSunEnabled = 1u << 0u;
inline constexpr uint32_t kFrameFlagHistoryReset = 1u << 1u;

// Alpha mode constants for submeshes.
inline constexpr uint32_t kAlphaModeOpaque = 0u;
inline constexpr uint32_t kAlphaModeCutout = 1u;
inline constexpr uint32_t kAlphaModeTranslucent = 2u;

// Pure-numeric local light contract mirror constants (must match local_light_contract.hpp).
inline constexpr uint32_t kLightKindBlockFace = 0u;
inline constexpr uint32_t kLightKindBlockPoint = 1u;
inline constexpr uint32_t kLightKindHeldMain = 2u;
inline constexpr uint32_t kLightKindHeldOff = 3u;
inline constexpr uint32_t kLightKindMovingEntity = 4u;
inline constexpr uint32_t kLightKindDroppedItem = 5u;
inline constexpr uint32_t kLightKindLavaMerged = 6u;
inline constexpr uint32_t kLightKindMax = 6u;

inline constexpr uint32_t kLightFalloffFlame = 0u;
inline constexpr uint32_t kLightFalloffInvSq = 1u;
inline constexpr uint32_t kLightFalloffAreaFace = 2u;
inline constexpr uint32_t kLightFalloffBeam = 3u;
inline constexpr uint32_t kLightFalloffMax = 3u;

inline constexpr uint32_t kLightFlagHeldPriority = 1u << 4u;
inline constexpr uint32_t kLightFlagPrevSelected = 1u << 5u;
inline constexpr uint32_t kLightFlagOneSidedFace = 1u << 6u;
inline constexpr uint32_t kLightFlagSkipPlayerShadow = 1u << 7u;
inline constexpr uint32_t kLightFlagsAllowedMask = 0xF0u;

// Safety caps for scene validation and capture.
inline constexpr uint64_t kMaxSingleBufferBytes = 512ull * 1024ull * 1024ull; // 512 MiB
inline constexpr uint64_t kMaxTotalSceneBytes = 2ull * 1024ull * 1024ull * 1024ull; // 2 GiB
inline constexpr uint32_t kMaxTextureDim = 16384u;

// Tightly packed 64-byte section-local vertex shared between Raster G-buffer and BLAS.
// Position sits at byte offset 0 so VK_KHR_acceleration_structure reads directly from
// the exact same vertex VkBuffer with stride = 64.
struct RlSceneVertex {
    float pos[3]{0.0f, 0.0f, 0.0f};        // 0..11   section-local block coords
    float normal[3]{0.0f, 1.0f, 0.0f};     // 12..23  unit world-space normal
    float uv[2]{0.0f, 0.0f};               // 24..31  top-left texture UV
    uint32_t colorRgba8 = 0xFFFFFFFFu;     // 32..35  R|(G<<8)|(B<<16)|(A<<24)
    uint32_t textureId = kInvalidTextureId;// 36..39  index into manifest.textures
    uint32_t materialId = 1u;              // 40..43  >= 1 for valid geometry
    uint32_t packedFlags = 0u;             // 44..47  kVertexFlag* bits
    float roughness = 0.85f;               // 48..51  [0..1]
    float emission = 0.0f;                 // 52..55  [0..inf)
    uint32_t lightUvPacked = 0x000F0000u;  // 56..59  low16=blockLight, high16=skyLight
    uint32_t reserved = 0u;                // 60..63
};

static_assert(sizeof(RlSceneVertex) == kVertexStrideBytes, "RlSceneVertex must be 64 bytes");
static_assert(offsetof(RlSceneVertex, pos) == 0, "RlSceneVertex::pos must be at offset 0");
static_assert(offsetof(RlSceneVertex, normal) == 12);
static_assert(offsetof(RlSceneVertex, uv) == 24);
static_assert(offsetof(RlSceneVertex, colorRgba8) == 32);
static_assert(offsetof(RlSceneVertex, textureId) == 36);
static_assert(offsetof(RlSceneVertex, materialId) == 40);
static_assert(offsetof(RlSceneVertex, packedFlags) == 44);
static_assert(offsetof(RlSceneVertex, roughness) == 48);
static_assert(offsetof(RlSceneVertex, emission) == 52);
static_assert(offsetof(RlSceneVertex, lightUvPacked) == 56);
static_assert(offsetof(RlSceneVertex, reserved) == 60);

// Tightly packed 256-byte per-frame camera + sky record stored in `cameras/frames.bin`.
// `cameraViewMat` is camera-relative rotation (no world translation), `cameraProjMat`
// is Vulkan [0,1] Y-down projection, and `cameraPos` is double-precision world coords.
struct RlFrameRecord {
    uint32_t frameIndex = 0u;              // 0..3
    uint32_t seed = 0u;                    // 4..7
    uint32_t width = 1280u;                // 8..11
    uint32_t height = 720u;                // 12..15
    double cameraPos[3]{0.0, 0.0, 0.0};    // 16..39
    float cameraViewMat[16]{};             // 40..103  column-major 4x4
    float cameraProjMat[16]{};             // 104..167 column-major 4x4
    float cameraJitter[2]{0.0f, 0.0f};     // 168..175
    float gameTime = 0.0f;                 // 176..179
    float rainGradient = 0.0f;             // 180..183
    float sunDirection[3]{0.51f, 0.56f, 0.65f}; // 184..195 unit vector toward sun
    uint32_t skyType = 0u;                 // 196..199
    float windTime = 0.0f;                 // 200..203
    float windStrength = 0.0f;             // 204..207
    float windWeather = 0.0f;              // 208..211
    float exposure = 1.0f;                 // 212..215
    float fogColor[4]{0.6f, 0.72f, 0.88f, 1.0f}; // 216..231
    float fogStart = 64.0f;                // 232..235
    float fogEnd = 256.0f;                 // 236..239
    uint32_t flags = kFrameFlagSunEnabled; // 240..243
    uint32_t reserved[3]{0u, 0u, 0u};      // 244..255
};

static_assert(sizeof(RlFrameRecord) == kFrameRecordBytes, "RlFrameRecord must be 256 bytes");
static_assert(offsetof(RlFrameRecord, cameraPos) == 16);
static_assert(offsetof(RlFrameRecord, cameraViewMat) == 40);
static_assert(offsetof(RlFrameRecord, cameraProjMat) == 104);
static_assert(offsetof(RlFrameRecord, sunDirection) == 184);
static_assert(offsetof(RlFrameRecord, flags) == 240);

namespace detail {

inline void writeU32LE(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

inline uint32_t readU32LE(const uint8_t *src) {
    return static_cast<uint32_t>(src[0]) |
           (static_cast<uint32_t>(src[1]) << 8u) |
           (static_cast<uint32_t>(src[2]) << 16u) |
           (static_cast<uint32_t>(src[3]) << 24u);
}

inline void writeU64LE(uint8_t *dst, uint64_t v) {
    writeU32LE(dst, static_cast<uint32_t>(v & 0xFFFFFFFFull));
    writeU32LE(dst + 4, static_cast<uint32_t>((v >> 32u) & 0xFFFFFFFFull));
}

inline uint64_t readU64LE(const uint8_t *src) {
    return static_cast<uint64_t>(readU32LE(src)) |
           (static_cast<uint64_t>(readU32LE(src + 4)) << 32u);
}

inline void writeF32LE(uint8_t *dst, float f) {
    writeU32LE(dst, std::bit_cast<uint32_t>(f));
}

inline float readF32LE(const uint8_t *src) {
    return std::bit_cast<float>(readU32LE(src));
}

inline void writeF64LE(uint8_t *dst, double d) {
    writeU64LE(dst, std::bit_cast<uint64_t>(d));
}

inline double readF64LE(const uint8_t *src) {
    return std::bit_cast<double>(readU64LE(src));
}

} // namespace detail

inline void encodeRlSceneVertex(const RlSceneVertex &v, uint8_t out[kVertexStrideBytes]) {
    detail::writeF32LE(out + 0, v.pos[0]);
    detail::writeF32LE(out + 4, v.pos[1]);
    detail::writeF32LE(out + 8, v.pos[2]);
    detail::writeF32LE(out + 12, v.normal[0]);
    detail::writeF32LE(out + 16, v.normal[1]);
    detail::writeF32LE(out + 20, v.normal[2]);
    detail::writeF32LE(out + 24, v.uv[0]);
    detail::writeF32LE(out + 28, v.uv[1]);
    detail::writeU32LE(out + 32, v.colorRgba8);
    detail::writeU32LE(out + 36, v.textureId);
    detail::writeU32LE(out + 40, v.materialId);
    detail::writeU32LE(out + 44, v.packedFlags);
    detail::writeF32LE(out + 48, v.roughness);
    detail::writeF32LE(out + 52, v.emission);
    detail::writeU32LE(out + 56, v.lightUvPacked);
    detail::writeU32LE(out + 60, v.reserved);
}

inline RlSceneVertex decodeRlSceneVertex(const uint8_t in[kVertexStrideBytes]) {
    RlSceneVertex v{};
    v.pos[0] = detail::readF32LE(in + 0);
    v.pos[1] = detail::readF32LE(in + 4);
    v.pos[2] = detail::readF32LE(in + 8);
    v.normal[0] = detail::readF32LE(in + 12);
    v.normal[1] = detail::readF32LE(in + 16);
    v.normal[2] = detail::readF32LE(in + 20);
    v.uv[0] = detail::readF32LE(in + 24);
    v.uv[1] = detail::readF32LE(in + 28);
    v.colorRgba8 = detail::readU32LE(in + 32);
    v.textureId = detail::readU32LE(in + 36);
    v.materialId = detail::readU32LE(in + 40);
    v.packedFlags = detail::readU32LE(in + 44);
    v.roughness = detail::readF32LE(in + 48);
    v.emission = detail::readF32LE(in + 52);
    v.lightUvPacked = detail::readU32LE(in + 56);
    v.reserved = detail::readU32LE(in + 60);
    return v;
}

inline void encodeRlFrameRecord(const RlFrameRecord &r, uint8_t out[kFrameRecordBytes]) {
    detail::writeU32LE(out + 0, r.frameIndex);
    detail::writeU32LE(out + 4, r.seed);
    detail::writeU32LE(out + 8, r.width);
    detail::writeU32LE(out + 12, r.height);
    for (int i = 0; i < 3; ++i) detail::writeF64LE(out + 16 + i * 8, r.cameraPos[i]);
    for (int i = 0; i < 16; ++i) detail::writeF32LE(out + 40 + i * 4, r.cameraViewMat[i]);
    for (int i = 0; i < 16; ++i) detail::writeF32LE(out + 104 + i * 4, r.cameraProjMat[i]);
    detail::writeF32LE(out + 168, r.cameraJitter[0]);
    detail::writeF32LE(out + 172, r.cameraJitter[1]);
    detail::writeF32LE(out + 176, r.gameTime);
    detail::writeF32LE(out + 180, r.rainGradient);
    for (int i = 0; i < 3; ++i) detail::writeF32LE(out + 184 + i * 4, r.sunDirection[i]);
    detail::writeU32LE(out + 196, r.skyType);
    detail::writeF32LE(out + 200, r.windTime);
    detail::writeF32LE(out + 204, r.windStrength);
    detail::writeF32LE(out + 208, r.windWeather);
    detail::writeF32LE(out + 212, r.exposure);
    for (int i = 0; i < 4; ++i) detail::writeF32LE(out + 216 + i * 4, r.fogColor[i]);
    detail::writeF32LE(out + 232, r.fogStart);
    detail::writeF32LE(out + 236, r.fogEnd);
    detail::writeU32LE(out + 240, r.flags);
    for (int i = 0; i < 3; ++i) detail::writeU32LE(out + 244 + i * 4, r.reserved[i]);
}

inline RlFrameRecord decodeRlFrameRecord(const uint8_t in[kFrameRecordBytes]) {
    RlFrameRecord r{};
    r.frameIndex = detail::readU32LE(in + 0);
    r.seed = detail::readU32LE(in + 4);
    r.width = detail::readU32LE(in + 8);
    r.height = detail::readU32LE(in + 12);
    for (int i = 0; i < 3; ++i) r.cameraPos[i] = detail::readF64LE(in + 16 + i * 8);
    for (int i = 0; i < 16; ++i) r.cameraViewMat[i] = detail::readF32LE(in + 40 + i * 4);
    for (int i = 0; i < 16; ++i) r.cameraProjMat[i] = detail::readF32LE(in + 104 + i * 4);
    r.cameraJitter[0] = detail::readF32LE(in + 168);
    r.cameraJitter[1] = detail::readF32LE(in + 172);
    r.gameTime = detail::readF32LE(in + 176);
    r.rainGradient = detail::readF32LE(in + 180);
    for (int i = 0; i < 3; ++i) r.sunDirection[i] = detail::readF32LE(in + 184 + i * 4);
    r.skyType = detail::readU32LE(in + 196);
    r.windTime = detail::readF32LE(in + 200);
    r.windStrength = detail::readF32LE(in + 204);
    r.windWeather = detail::readF32LE(in + 208);
    r.exposure = detail::readF32LE(in + 212);
    for (int i = 0; i < 4; ++i) r.fogColor[i] = detail::readF32LE(in + 216 + i * 4);
    r.fogStart = detail::readF32LE(in + 232);
    r.fogEnd = detail::readF32LE(in + 236);
    r.flags = detail::readU32LE(in + 240);
    for (int i = 0; i < 3; ++i) r.reserved[i] = detail::readU32LE(in + 244 + i * 4);
    return r;
}

inline std::string sanitizeSceneId(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == '-' || c == '.') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    if (out.empty()) out = "scene";
    if (out.size() > 64) out.resize(64);
    return out;
}

// Self-contained FIPS 180-4 SHA-256 helper (usable in both hybrid_core and prismrt).
class InlineSha256 {
  public:
    InlineSha256() { reset(); }

    void reset() {
        h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        totalBytes_ = 0;
        bufLen_ = 0;
    }

    void update(const void *data, size_t len) {
        const auto *bytes = static_cast<const uint8_t *>(data);
        totalBytes_ += len;
        size_t i = 0;
        if (bufLen_ > 0) {
            while (i < len && bufLen_ < 64) {
                buf_[bufLen_++] = bytes[i++];
            }
            if (bufLen_ == 64) {
                transform(buf_.data());
                bufLen_ = 0;
            }
        }
        while (i + 64 <= len) {
            transform(bytes + i);
            i += 64;
        }
        while (i < len) {
            buf_[bufLen_++] = bytes[i++];
        }
    }

    std::string finalHex() {
        const uint64_t totalBits = totalBytes_ * 8ull;
        buf_[bufLen_++] = 0x80u;
        if (bufLen_ > 56) {
            while (bufLen_ < 64) buf_[bufLen_++] = 0u;
            transform(buf_.data());
            bufLen_ = 0;
        }
        while (bufLen_ < 56) buf_[bufLen_++] = 0u;
        for (int i = 7; i >= 0; --i) {
            buf_[bufLen_++] = static_cast<uint8_t>((totalBits >> (i * 8)) & 0xFFu);
        }
        transform(buf_.data());
        bufLen_ = 0;

        static constexpr char kHex[] = "0123456789abcdef";
        std::string out(64, '0');
        for (size_t i = 0; i < 8; ++i) {
            for (int j = 0; j < 8; ++j) {
                out[i * 8 + static_cast<size_t>(j)] = kHex[(h_[i] >> ((7 - j) * 4)) & 0xFu];
            }
        }
        return out;
    }

    static std::string hashBytesHex(const void *data, size_t len) {
        InlineSha256 h;
        h.update(data, len);
        return h.finalHex();
    }

  private:
    static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

    void transform(const uint8_t block[64]) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24u) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16u) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8u) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], hh = h_[7];

        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t temp1 = hh + S1 + ch + k[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;

            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += hh;
    }

    std::array<uint32_t, 8> h_{};
    uint64_t totalBytes_ = 0;
    std::array<uint8_t, 64> buf_{};
    size_t bufLen_ = 0;
};

} // namespace hybrid_core::rlscene_v1
