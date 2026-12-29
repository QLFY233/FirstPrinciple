#pragma once

#include "common/shared.hpp"
#include "hybrid_core/rlscene_format.hpp"
#include "prism/render/world.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Framework;

// Captures real Minecraft chunk sections, textures, per-frame camera/sky records, and live section edits into a
// standalone `.rlscene` v1 (`renderlab.scene/1`) directory under `<radiante>/captures/` for offline RenderLab replay.
// Inert (a single atomic check) unless explicitly armed via dev automation or the dev-gated `/radiante hybrid` command.
class HybridCapture {
  public:
    // Status codes returned to Java (HybridCaptureProxy.STATUS_*).
    static constexpr int kStatusIdle = 0;
    static constexpr int kStatusRecording = 1;
    static constexpr int kStatusDone = 2;
    static constexpr int kStatusFailed = -1;

    static HybridCapture &instance();

    // Fast path checked on chunk hooks and each frame; zero locking while idle.
    static bool isActive() noexcept {
        return active_.load(std::memory_order_acquire);
    }

    // Arms a new capture session. Returns false if another capture is already active or staging setup fails.
    bool startCapture(const std::string &name, int radiusBlocks, int frameCount);
    // Cancels an active capture and removes its staging directory.
    void cancel();
    // Polls status (kStatusIdle / kStatusRecording / kStatusDone / kStatusFailed); terminal states reset to Idle.
    int pollStatus(std::string &outDetail);

    // Called from Framework::renderFrame right after performQueuedUpload() while recreateMtx_ is held.
    void onFrame(Framework &framework, uint32_t outputWidth, uint32_t outputHeight);

    // Called from Chunks::swapIn (under chunks.mutex_) with live CPU PBRVertex geometry before staging is dropped.
    void onChunkSwapIn(int64_t slotId,
                       int x,
                       int y,
                       int z,
                       uint64_t generation,
                       bool important,
                       const std::vector<World::GeometryTypes> &geometryTypes,
                       const std::vector<std::vector<gpu::VertexFormat::PBRVertex>> &vertices);
    // Called from Chunks::invalidateChunk and Chunks::relocateChunk (under chunks.mutex_).
    void onChunkRemoved(int64_t slotId, uint64_t generation);
    // Called from Chunks::reset, Chunks::close, and Framework::close.
    void onWorldReset();

  private:
    enum class State : int {
        Idle = 0,
        Armed = 1,
        Recording = 2,
        Done = 3,
        Failed = 4,
    };

    struct SubmeshRecord {
        uint32_t vertexOffset = 0;
        uint32_t vertexCount = 0;
        uint32_t indexOffset = 0;
        uint32_t indexCount = 0;
        uint32_t alphaMode = hybrid_core::rlscene_v1::kAlphaModeOpaque;
        uint32_t geometryType = 0;
    };

    struct BufferRecord {
        std::string id;
        std::string path;
        std::string kind;
        std::string format;
        uint64_t offset = 0;
        uint32_t stride = 0;
        uint64_t count = 0;
        uint64_t byteLength = 0;
        std::string sha256;
    };

    struct TextureRecord {
        uint32_t id = 0;
        uint32_t sourceId = 0;
        std::string name;
        std::string bufferId;
        std::string path;
        uint32_t width = 0;
        uint32_t height = 0;
        std::string format;
        bool srgb = false;
        uint64_t byteLength = 0;
        std::string sha256;
    };

    struct SectionRecord {
        std::string id;
        int64_t slotId = 0;
        uint32_t revision = 1;
        uint32_t alphaMode = hybrid_core::rlscene_v1::kAlphaModeOpaque;
        int originBlocks[3]{0, 0, 0};
        std::string vertexBufferId;
        std::string indexBufferId;
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
        std::vector<SubmeshRecord> submeshes;
    };

    struct PendingEvent {
        enum class Kind { Patch, Remove };
        Kind kind = Kind::Remove;
        int64_t slotId = 0;
        int originBlocks[3]{0, 0, 0};
        std::vector<hybrid_core::rlscene_v1::RlSceneVertex> vertices;
        std::vector<uint32_t> indices;
        std::vector<SubmeshRecord> submeshes;
    };

    HybridCapture() = default;
    ~HybridCapture() = default;
    HybridCapture(const HybridCapture &) = delete;
    HybridCapture &operator=(const HybridCapture &) = delete;

    void resetSessionLocked();
    void failLocked(const std::string &reason);
    bool writeBinaryFile(const std::string &bufferId,
                         const std::filesystem::path &relPath,
                         const std::string &kind,
                         const std::string &format,
                         uint32_t stride,
                         uint64_t count,
                         const void *data,
                         size_t bytes,
                         std::string &outSha256,
                         std::string &outError);
    bool captureTexture(Framework &framework,
                        uint32_t rawTexId,
                        uint32_t &outManifestIndex,
                        std::string &outError);
    bool writeSectionFiles(int64_t slotId,
                           uint32_t revision,
                           const int originBlocks[3],
                           std::vector<hybrid_core::rlscene_v1::RlSceneVertex> &vertices,
                           const std::vector<uint32_t> &indices,
                           const std::vector<SubmeshRecord> &submeshes,
                           Framework &framework,
                           SectionRecord &outSection,
                           std::string &outError);
    void appendEventLine(const std::string &jsonLine);
    bool finalizeCapture(std::string &outError);

    static std::atomic<bool> active_;
    // Set when an important chunk build swaps in (whose upload sits in the current frame's unsubmitted command buffer);
    // Frame 0 defers by one frame so the GPU copy is guaranteed completed before readback.
    std::atomic<bool> importantUploadPending_{false};

    // Leaf lock: never acquire Chunks::mutex_, Textures::mutex_, or Framework::recreateMtx_ while holding mutex_.
    mutable std::mutex mutex_;
    State state_ = State::Idle;
    std::string detail_;
    bool inFrameWork_ = false;
    std::string pendingAbortReason_;

    std::string sceneId_;
    int radiusBlocks_ = 48;
    uint32_t targetFrames_ = 180;
    uint32_t recordedFrames_ = 0;
    uint64_t capturedGeneration_ = 0;
    glm::dvec3 captureCenterPos_{0.0};
    int worldOriginBlocks_[3]{0, 0, 0};

    uint32_t firstFrameSeed_ = 0;
    uint32_t firstFrameWidth_ = 1280;
    uint32_t firstFrameHeight_ = 720;
    uint32_t initialSkyType_ = 0;
    bool initialSunEnabled_ = true;
    float initialRainGradient_ = 0.0f;
    float initialThunderGradient_ = 0.0f;
    float initialWindStrength_ = 0.0f;
    float initialWindWeather_ = 1.0f;

    std::filesystem::path stagingDir_;
    std::filesystem::path finalDir_;
    std::ofstream framesFile_;
    std::ofstream eventsFile_;
    hybrid_core::rlscene_v1::InlineSha256 framesSha_;
    hybrid_core::rlscene_v1::InlineSha256 eventsSha_;
    uint64_t framesBytesWritten_ = 0;
    uint64_t totalBytesWritten_ = 0;
    uint64_t eventCount_ = 0;

    std::vector<BufferRecord> buffers_;
    std::vector<TextureRecord> textures_;
    std::vector<SectionRecord> sections_;
    std::unordered_map<uint32_t, uint32_t> rawTexIdToManifest_;
    std::unordered_set<uint32_t> skippedRawTexIds_;
    std::unordered_map<int64_t, uint32_t> sectionRevisions_;
    std::unordered_set<int64_t> trackedSections_;
    std::vector<PendingEvent> pendingEvents_;
};
