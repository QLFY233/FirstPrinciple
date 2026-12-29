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

struct RlEvent {
    uint32_t frame = 0;
    uint32_t seq = 0;
    std::string op; // "section.patch", "section.remove", "weather.set"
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
    std::vector<rlscene_v1::RlFrameRecord> frames;
    std::vector<RlEvent> events;
    uint64_t totalBytes = 0;
};

// Strictly validates a `.rlscene` v1 directory (schema, paths, sizes, overflows, SHA-256,
// vertex/index integrity, finite camera/frame records, monotonic events.jsonl).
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

nlohmann::json toJson(const RlValidationReport &report);

} // namespace hybrid_core
