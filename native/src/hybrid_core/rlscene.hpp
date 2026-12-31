#pragma once

#include "hybrid_core/rlscene_format.hpp"
#include "hybrid_core/types.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

struct RlBufferDesc {
    std::string id;
    std::string path;
    std::string kind;
    std::string format;
    uint64_t offset = 0;
    uint64_t stride = 0;
    uint64_t count = 0;
    uint64_t byteLength = 0;
    std::string sha256;
};

struct RlTextureData {
    uint32_t id = 0;
    std::string name;
    uint32_t width = 0;
    uint32_t height = 0;
    std::string format;
    std::string path;
    std::string sha256;
    std::vector<uint8_t> rgba8;
};

struct RlSectionData {
    std::string id;
    std::array<double, 3> originBlocks{0.0, 0.0, 0.0};
    std::string vertexBufferId;
    std::string indexBufferId;
    uint32_t revision = 0;
    uint32_t alphaMode = rlscene_v1::kAlphaModeOpaque;
    std::vector<rlscene_v1::RlSceneVertex> vertices;
    std::vector<uint32_t> indices;
};

struct RlLocalLight {
    uint64_t id = 0;
    std::array<double, 3> position{0.0, 0.0, 0.0}; // world coords (double precision)
    std::array<float, 3> color{1.0f, 1.0f, 1.0f};  // linear RGB luminous intensity
    float range = 0.0f;
    float radius = 0.1f;
    bool hasDirection = false;
    std::array<float, 3> direction{0.0f, 0.0f, 0.0f};
    float shape = 0.0f;
    uint32_t kind = rlscene_v1::kLightKindBlockPoint;
    uint32_t falloff = rlscene_v1::kLightFalloffFlame;
    uint32_t flags = 0u;
    float priorityBias = 1.0f;
};

struct RlEvent {
    uint32_t frame = 0;
    uint32_t seq = 0;
    std::string op; // "section.patch", "section.remove", "weather.set", "light.upsert", "light.remove"
    std::string sectionId;

    // For "section.patch"
    bool hasOriginBlocks = false;
    std::array<double, 3> originBlocks{0.0, 0.0, 0.0};
    std::string vertexBufferId;
    std::string indexBufferId;
    uint32_t revision = 0;
    uint32_t alphaMode = rlscene_v1::kAlphaModeOpaque;
    std::vector<rlscene_v1::RlSceneVertex> vertices;
    std::vector<uint32_t> indices;

    // For "weather.set"
    bool hasRain = false;
    float rain = 0.0f;
    bool hasSunEnabled = false;
    bool sunEnabled = true;
    bool hasSunDirection = false;
    std::array<float, 3> sunDirection{0.51f, 0.56f, 0.65f};
    bool hasSkyType = false;
    uint32_t skyType = 0;

    // For "light.upsert" / "light.remove"
    bool hasLight = false;
    RlLocalLight light{};
    uint64_t lightId = 0;
};

struct RlWeatherState {
    float rain = 0.0f;
    bool sunEnabled = true;
    uint32_t skyType = 0;
};

struct RlSceneManifestSummary {
    std::string schema;
    uint32_t majorVersion = 0;
    std::string id;
    std::string sourceKind;
    std::array<double, 3> worldOriginBlocks{0.0, 0.0, 0.0};
    double frameDt = 1.0 / 60.0;
    uint32_t frameSeed = 0;
    uint32_t frameFirst = 0;
    uint32_t frameLast = 0;
    RlWeatherState weather{};
};

struct RlValidationReport {
    bool valid = false;
    ExitCode exitCode = ExitCode::InvalidArgsOrScene;
    std::string sceneDir;
    RlSceneManifestSummary manifest;
    uint32_t bufferCount = 0;
    uint32_t textureCount = 0;
    uint32_t initialSectionCount = 0;
    uint32_t initialLightCount = 0;
    uint32_t frameCount = 0;
    uint32_t eventCount = 0;
    uint64_t totalVerifiedBytes = 0;
    uint64_t totalInitialVertices = 0;
    uint64_t totalInitialTriangles = 0;
    std::string errorMessage;
};

struct RlScene {
    std::string sceneDir;
    RlSceneManifestSummary manifest;
    std::vector<RlBufferDesc> buffers;
    std::vector<RlTextureData> textures;
    std::vector<RlSectionData> initialSections;
    std::vector<RlLocalLight> initialLights;
    std::vector<rlscene_v1::RlFrameRecord> frames;
    std::vector<RlEvent> events;
    uint64_t totalBytes = 0;
};

// Pure-numeric local light JSON serialization and strict validation helpers (no scene labels allowed).
nlohmann::json toRlLocalLightJson(const RlLocalLight &light);
bool parseRlLocalLightJson(const nlohmann::json &j,
                           RlLocalLight &out,
                           std::string &errorOut,
                           bool allowEventEnvelopeKeys = false);

// Strictly validates a `.rlscene` v1 directory (schema, paths, sizes, overflows, SHA-256,
// vertex/index integrity, optional pure-numeric lights, finite camera/frame records, monotonic events.jsonl).
bool validateRlScene(const std::string &sceneDir,
                     RlValidationReport &reportOut,
                     std::string &errorOut);

// Strictly validates and loads a `.rlscene` v1 directory into memory for replay.
bool loadRlScene(const std::string &sceneDir,
                 RlScene &sceneOut,
                 std::string &errorOut);

// Generates a deterministic procedural `.rlscene` v1 fixture directory (default 180 frames, 1280x720)
// with 2 textures, 2 initial sections (room + off-camera sun-occluding pillar), smooth camera motion,
// and events.jsonl removing the pillar at frame 60 and patching it back at frame 120.
bool generateProceduralRlSceneFixture(const std::string &outDir,
                                      uint32_t numFrames,
                                      std::string &errorOut);

// Generates a label-free, pure-numeric M4a local-light `.rlscene` v1 acceptance fixture (default 80 frames,
// 1280x720) covering: (1) single-wall dual-room isolation, (2) first-frame light.upsert / move / wall open /
// wall close / light.remove, (3) off-camera light entering cluster with shadow, and (4) 17-light same-cluster
// overflow stress test with one high-priority light (priority_bias = 10000).
bool generateM4aLocalLightFixture(const std::string &outDir,
                                  uint32_t numFrames,
                                  std::string &errorOut);

// Sixteen equal phases isolating diffuse bounce, window transmission, sky, single-wall
// isolation, light changes and camera translation. The default sequence has 256 frames.
bool generateM5DdgiFixture(const std::string &outDir, uint32_t numFrames, std::string &errorOut);

nlohmann::json toJson(const RlValidationReport &report);

} // namespace hybrid_core
