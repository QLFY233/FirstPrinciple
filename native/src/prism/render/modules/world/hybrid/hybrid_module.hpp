#pragma once

#include "common/shared.hpp"
#include "hybrid_core/frame_contract.hpp"
#include "hybrid_core/local_light_contract.hpp"
#include "prism/all_extern.hpp"
#include "prism/gpu/gpu.hpp"
#include "prism/render/modules/world/world_module.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

class Framework;
class FrameworkContext;
class WorldPipeline;
struct WorldPipelineContext;
class WorldPrepare;
struct WorldPrepareContext;
struct HybridModuleContext;

// Windows Vulkan Hybrid world renderer: rasterizes solid and cutout Minecraft chunks directly from
// Chunk1::geometryBuffer via zero-copy buffer device addresses into a compact G-buffer, then shades
// the visible surface with hardware Ray Query sun shadows over WorldPrepare's TLAS and writes the
// five upstream output images consumed by FSR3 / DLSS SR / XeSS / ToneMapping / PostRender.
class HybridModule : public WorldModule, public SharedObject<HybridModule> {
    friend HybridModuleContext;

  public:
    constexpr static std::string_view NAME = "render_pipeline.module.hybrid.name";
    constexpr static uint32_t inputImageNum = 0;
    constexpr static uint32_t outputImageNum = 5;

    enum Output : uint32_t {
        Radiance = 0,        // VK_FORMAT_R16G16B16A16_SFLOAT
        LinearDepth = 1,     // VK_FORMAT_R16_SFLOAT
        FirstHitDepth = 2,   // VK_FORMAT_R16_SFLOAT
        MotionVector = 3,    // VK_FORMAT_R16G16_SFLOAT
        NormalRoughness = 4, // VK_FORMAT_R16G16B16A16_SFLOAT
    };

    HybridModule();

    void init(std::shared_ptr<Framework> framework, std::shared_ptr<WorldPipeline> worldPipeline);

    bool setOrCreateInputImages(std::vector<std::shared_ptr<gpu::DeviceLocalImage>> &images,
                                std::vector<VkFormat> &formats,
                                uint32_t frameIndex) override;
    bool setOrCreateOutputImages(std::vector<std::shared_ptr<gpu::DeviceLocalImage>> &images,
                                 std::vector<VkFormat> &formats,
                                 uint32_t frameIndex) override;

    void setAttributes(int attributeCount, std::vector<std::string> &attributeKVs) override;
    bool setRuntimeAttribute(const std::string &key, const std::string &value) override;

    void build() override;
    std::vector<std::shared_ptr<WorldModuleContext>> &contexts() override;

    void bindTexture(std::shared_ptr<gpu::Sampler> sampler,
                     std::shared_ptr<gpu::DeviceLocalImage> image,
                     int index) override;

    void preClose() override;

  private:
    struct Frame {
        std::array<std::shared_ptr<gpu::DeviceLocalImage>, outputImageNum> outputs{};

        // Internal G-buffer & forward transparent attachments.
        std::shared_ptr<gpu::DeviceLocalImage> albedoEmission;
        std::shared_ptr<gpu::DeviceLocalImage> normalRoughness;
        std::shared_ptr<gpu::DeviceLocalImage> materialId;
        std::shared_ptr<gpu::DeviceLocalImage> dynamicMotion;
        std::shared_ptr<gpu::DeviceLocalImage> depth;
        std::shared_ptr<gpu::Framebuffer> framebuffer;

        std::shared_ptr<gpu::DeviceLocalImage> opaqueRadiance;
        std::shared_ptr<gpu::DeviceLocalImage> transAccum;
        std::shared_ptr<gpu::DeviceLocalImage> transModulate;
        std::shared_ptr<gpu::DeviceLocalImage> transRefract;
        std::shared_ptr<gpu::Framebuffer> transparentFramebuffer;

        // Per-frame uniforms, entity draw SSBO & descriptor tables.
        std::shared_ptr<gpu::HostVisibleBuffer> gbufferFrameUbo;
        std::shared_ptr<gpu::HostVisibleBuffer> entityDrawBuffer;
        size_t entityDrawCapacity = 0;
        std::shared_ptr<gpu::HostVisibleBuffer> lightingUbo;
        // Clustered local-lighting buffers (M4a-1).
        std::shared_ptr<gpu::HostVisibleBuffer> localLightsBuffer;
        std::shared_ptr<gpu::DeviceLocalBuffer> clusterGridBuffer;
        uint32_t clusterGridCapacity = 0u;
        std::shared_ptr<gpu::HostVisibleBuffer> clusterUboBuffer;
        std::shared_ptr<gpu::HostVisibleBuffer> localStatsBuffer;
        bool localStatsPendingReadback = false;
        std::shared_ptr<gpu::DescriptorTable> gbufferTable;
        std::shared_ptr<gpu::DescriptorTable> clusterTable;
        std::shared_ptr<gpu::DescriptorTable> lightingTable;
        std::shared_ptr<gpu::DescriptorTable> transparentTable;
        std::shared_ptr<gpu::DescriptorTable> compositeTable;
        VkBuffer boundTextureMappingBuffer = VK_NULL_HANDLE;
        std::array<VkBuffer, 4> boundGeometryTables{};
    };

    // Matches hybrid_entity_gbuffer.vert HybridEntityDraw (std430, 144 bytes).
    struct EntityDrawRecord {
        glm::vec4 modelRow0;
        glm::vec4 modelRow1;
        glm::vec4 modelRow2;
        glm::vec4 prevModelRow0;
        glm::vec4 prevModelRow1;
        glm::vec4 prevModelRow2;
        uint64_t indexAddr;
        uint64_t posAddr;
        uint64_t matAddr;
        uint64_t lastIndexAddr;
        uint64_t lastPosAddr;
        uint32_t flags;
        uint32_t pad0;
    };

    struct EntityDrawCmd {
        uint32_t drawIndex = 0;
        uint32_t indexCount = 0;
    };

    struct WindyChunkDrawCmd {
        uint64_t indexAddr = 0;
        uint64_t posAddr = 0;
        uint64_t matAddr = 0;
        uint32_t flags = 0;
        uint32_t sectionSlot = 0;
        uint32_t indexCount = 0;
        glm::vec4 sectionOffsetCamRel{0.0f};
    };

    void createRenderPass(const std::shared_ptr<gpu::Device> &device);
    void createFrameResources(Framework &framework);
    void createPipelines(const std::shared_ptr<gpu::Device> &device);
    void render(HybridModuleContext &context);

    uint32_t width_ = 0;
    uint32_t height_ = 0;

    std::atomic<bool> useJitter_{true};
    std::atomic<uint32_t> sunShadowMode_{static_cast<uint32_t>(hybrid_core::HybridSunShadowMode::RayQuery)};
    std::atomic<bool> transparentSunShadows_{true};
    std::atomic<float> caveAmbientBrightness_{1.0f};
    std::atomic<float> waterEffectStrength_{1.0f};
    std::atomic<uint32_t> debugView_{static_cast<uint32_t>(hybrid_core::HybridDebugView::Off)};
    std::atomic<uint32_t> maxLocalRaysPerPx_{hybrid_core::kHybridDefaultMaxLocalRaysPerPx};

    glm::mat4 prevRasterViewProj_{1.0f};
    glm::mat4 prevHandRasterViewProj_{1.0f};
    glm::mat4 prevCameraView_{1.0f};
    glm::dvec3 prevCameraPos_{0.0};
    float prevWindTime_ = 0.0f;
    float prevWindStrength_ = 0.0f;
    float prevWindWeather_ = 1.0f;
    bool hasPrevCamera_ = false;

    std::shared_ptr<WorldPrepare> worldPrepare_;
    std::shared_ptr<gpu::Sampler> gbufferSampler_;
    std::shared_ptr<gpu::Sampler> linearSampler_;
    std::shared_ptr<gpu::HostVisibleBuffer> defaultTextureMappingBuffer_;
    std::shared_ptr<gpu::HostVisibleBuffer> defaultDummySsbo_;
    std::shared_ptr<gpu::RenderPass> gbufferRenderPass_;
    std::shared_ptr<gpu::RenderPass> transparentRenderPass_;
    std::shared_ptr<gpu::GraphicsPipeline> gbufferPipeline_;
    std::shared_ptr<gpu::GraphicsPipeline> doubleSidedGBufferPipeline_;
    std::shared_ptr<gpu::GraphicsPipeline> windyGBufferPipeline_;
    std::shared_ptr<gpu::GraphicsPipeline> windyDoubleSidedGBufferPipeline_;
    std::shared_ptr<gpu::GraphicsPipeline> entityGBufferPipeline_;
    std::shared_ptr<gpu::GraphicsPipeline> handGBufferPipeline_;
    std::shared_ptr<gpu::GraphicsPipeline> transparentPipeline_;
    std::shared_ptr<gpu::ComputePipeline> lightClusterPipeline_;
    std::shared_ptr<gpu::ComputePipeline> lightingPipeline_;
    std::shared_ptr<gpu::ComputePipeline> transparentCompositePipeline_;

    std::vector<WindyChunkDrawCmd> doubleSidedChunkCmds_;
    std::vector<WindyChunkDrawCmd> windyChunkCmds_;
    std::vector<WindyChunkDrawCmd> windyDoubleSidedChunkCmds_;
    std::vector<WindyChunkDrawCmd> transparentChunkCmds_;
    std::vector<EntityDrawRecord> entityDrawsCpu_;
    std::vector<EntityDrawCmd> worldEntityCmds_;
    std::vector<EntityDrawCmd> handEntityCmds_;

    // Local-light assembly, hysteresis & async readback diagnostics state.
    uint32_t localLightSceneVersion_ = 0u;
    uint64_t lastChunksGeneration_ = ~0ull;
    std::unordered_set<uint64_t> prevActiveLightIds_;
    std::vector<hybrid_core::HybridLocalLight> activeLocalLightsCpu_;
    uint64_t localLightStatsFrameCounter_ = 0u;
    hybrid_core::HybridLocalLightStats lastReadbackStats_{};

    std::vector<Frame> frames_;
    std::vector<std::shared_ptr<WorldModuleContext>> contexts_;
};

struct HybridModuleContext : public WorldModuleContext, public SharedObject<HybridModuleContext> {
    std::weak_ptr<HybridModule> hybridModule;
    std::shared_ptr<WorldPrepareContext> worldPrepareContext;

    HybridModuleContext(std::shared_ptr<FrameworkContext> frameworkContext,
                        std::shared_ptr<WorldPipelineContext> worldPipelineContext,
                        std::shared_ptr<HybridModule> hybridModule);

    void render() override;
};
