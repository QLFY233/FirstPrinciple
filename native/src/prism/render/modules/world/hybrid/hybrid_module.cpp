#include "prism/render/modules/world/hybrid/hybrid_module.hpp"

#include "prism/render/buffers.hpp"
#include "prism/render/chunks.hpp"
#include "prism/render/gpu_profiler.hpp"
#include "prism/render/modules/world/ray_tracing/submodules/world_prepare.hpp"
#include "prism/render/pipeline.hpp"
#include "prism/render/render_framework.hpp"
#include "prism/render/renderer.hpp"
#include "prism/render/world.hpp"
#include "prism/util/logging.hpp"

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>

namespace {

constexpr std::string_view kTrue = "render_pipeline.true";
constexpr std::string_view kFalse = "render_pipeline.false";

constexpr std::string_view kUseJitterAttribute = "render_pipeline.module.hybrid.attribute.use_jitter";
constexpr std::string_view kSunShadowModeAttribute = "render_pipeline.module.hybrid.attribute.sun_shadow_mode";
constexpr std::string_view kDebugViewAttribute = "render_pipeline.module.hybrid.attribute.debug_view";

constexpr uint32_t kMaxBindlessTextures = 4096u;
constexpr float kDefaultSunShadowBias = 0.03f;
constexpr float kDefaultMaxShadowDistance = 512.0f;

constexpr uint32_t kDrawFlagShortIndices = 1u << 0u;
constexpr uint32_t kDrawFlagWidePos = 1u << 1u;
constexpr uint32_t kDrawFlagCompactMat = 1u << 2u;

// Matches hybrid_gbuffer.vert HybridFrameUBO (std140).
struct HybridFrameUniforms {
    glm::mat4 rasterViewProj;
    glm::mat4 rasterView;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t pad0;
};
static_assert(sizeof(HybridFrameUniforms) == 144, "HybridFrameUniforms must match hybrid_gbuffer.vert");

// Matches hybrid_gbuffer.vert HybridDrawPushConstants.
struct HybridDrawPushConstants {
    uint64_t indexAddr;
    uint64_t posAddr;
    uint64_t matAddr;
    uint32_t flags;
    uint32_t sectionSlot;
    glm::vec4 sectionOffsetCamRel;
};
static_assert(sizeof(HybridDrawPushConstants) == 48, "HybridDrawPushConstants must match hybrid_gbuffer.vert");
static_assert(offsetof(HybridDrawPushConstants, sectionOffsetCamRel) == 32);

// Matches hybrid_lighting.comp HybridLightingUBO (std140).
struct HybridLightingUniforms {
    glm::mat4 rasterViewProjInv;
    glm::mat4 prevRasterViewProj;
    glm::mat4 rasterView;
    glm::vec4 cameraDelta;
    glm::vec4 jitterAndBias;
    uint32_t width;
    uint32_t height;
    uint32_t sunShadowMode;
    uint32_t debugView;
    uint32_t hasTlas;
    uint32_t hasPrevCamera;
    uint32_t pad0;
    uint32_t pad1;
};
static_assert(sizeof(HybridLightingUniforms) == 256, "HybridLightingUniforms must match hybrid_lighting.comp");

bool isDrawableTerrainGeometry(World::GeometryTypes type) noexcept {
    switch (type) {
        case World::WORLD_SOLID:
        case World::WORLD_TRANSPARENT:
        case World::WORLD_NO_REFLECT:
        case World::END_PORTAL:
        case World::END_GATE_WAY:
            return true;
        default:
            return false;
    }
}

std::shared_ptr<gpu::DescriptorTable> makeGBufferDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    return gpu::DescriptorTableBuilder{}
        .beginDescriptorLayoutSet()
        .beginDescriptorLayoutSetBinding()
        .defineDescriptorLayoutSetBinding({
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = kMaxBindlessTextures,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        })
        .endDescriptorLayoutSetBinding()
        .endDescriptorLayoutSet()
        .definePushConstant({
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
            .offset = 0,
            .size = sizeof(HybridDrawPushConstants),
        })
        .build(device);
}

std::shared_ptr<gpu::DescriptorTable> makeLightingDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    gpu::DescriptorTableBuilder builder;
    auto &bindings = builder.beginDescriptorLayoutSet().beginDescriptorLayoutSetBinding();

    bindings.defineDescriptorLayoutSetBinding({
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    for (uint32_t b = 1; b <= 4; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    for (uint32_t b = 5; b <= 9; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    for (uint32_t b = 10; b <= 13; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }

    bindings.endDescriptorLayoutSetBinding().endDescriptorLayoutSet();
    return builder.build(device);
}

} // namespace

// ---- HybridModule

HybridModule::HybridModule() = default;

void HybridModule::init(std::shared_ptr<Framework> framework, std::shared_ptr<WorldPipeline> worldPipeline) {
    WorldModule::init(framework, worldPipeline);
    frames_.resize(framework->swapchain()->imageCount());
    worldPrepare_ = WorldPrepare::create(framework);
}

bool HybridModule::setOrCreateInputImages(std::vector<std::shared_ptr<gpu::DeviceLocalImage>> &images,
                                          std::vector<VkFormat> &formats,
                                          uint32_t) {
    return images.size() == inputImageNum && formats.size() == inputImageNum;
}

bool HybridModule::setOrCreateOutputImages(std::vector<std::shared_ptr<gpu::DeviceLocalImage>> &images,
                                           std::vector<VkFormat> &formats,
                                           uint32_t frameIndex) {
    auto framework = framework_.lock();
    if (framework == nullptr || frameIndex >= frames_.size() || images.size() != outputImageNum ||
        formats.size() != outputImageNum) {
        return false;
    }

    std::optional<VkExtent2D> size;
    for (const auto &image : images) {
        if (image == nullptr) continue;
        if (!size.has_value()) {
            size = VkExtent2D{image->width(), image->height()};
        } else if (image->width() != size->width || image->height() != size->height) {
            return false;
        }
    }
    if (!size.has_value()) {
        size = framework->swapchain()->vkExtent();
    }
    if (size->width == 0u || size->height == 0u) return false;

    width_ = size->width;
    height_ = size->height;

    constexpr VkImageUsageFlags kOutputUsage =
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    Frame &frame = frames_[frameIndex];
    for (uint32_t i = 0; i < outputImageNum; ++i) {
        if (images[i] == nullptr) {
            images[i] = gpu::DeviceLocalImage::create(framework->device(), framework->vma(), false, width_, height_, 1,
                                                      formats[i], kOutputUsage);
        }
        frame.outputs[i] = images[i];
    }
    return true;
}

void HybridModule::setAttributes(int attributeCount, std::vector<std::string> &attributeKVs) {
    const size_t pairs = std::min(static_cast<size_t>(std::max(attributeCount, 0)), attributeKVs.size() / 2);
    const auto valueOf = [&](std::string_view key) -> const std::string * {
        for (size_t i = pairs; i-- > 0;) {
            if (attributeKVs[2 * i] == key) return &attributeKVs[2 * i + 1];
        }
        return nullptr;
    };

    bool useJitter = true;
    hybrid_core::HybridSunShadowMode sunShadowMode = hybrid_core::HybridSunShadowMode::RayQuery;
    hybrid_core::HybridDebugView debugView = hybrid_core::HybridDebugView::Off;

    if (const std::string *v = valueOf(kUseJitterAttribute)) {
        useJitter = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kSunShadowModeAttribute)) {
        hybrid_core::parseHybridSunShadowMode(*v, sunShadowMode);
    }
    if (const std::string *v = valueOf(kDebugViewAttribute)) {
        hybrid_core::parseHybridDebugView(*v, debugView);
    }

    useJitter_.store(useJitter, std::memory_order_relaxed);
    sunShadowMode_.store(static_cast<uint32_t>(sunShadowMode), std::memory_order_relaxed);
    debugView_.store(static_cast<uint32_t>(debugView), std::memory_order_relaxed);

    if (auto buffers = Renderer::instance().buffers(); buffers != nullptr) {
        buffers->setUseJitter(useJitter);
    }
}

bool HybridModule::setRuntimeAttribute(const std::string &key, const std::string &value) {
    if (key == kUseJitterAttribute) {
        if (value != kTrue && value != kFalse) return false;
        const bool enabled = (value == kTrue);
        useJitter_.store(enabled, std::memory_order_relaxed);
        if (auto buffers = Renderer::instance().buffers(); buffers != nullptr) {
            buffers->setUseJitter(enabled);
        }
        return true;
    }
    if (key == kSunShadowModeAttribute) {
        hybrid_core::HybridSunShadowMode parsed = hybrid_core::HybridSunShadowMode::RayQuery;
        if (!hybrid_core::parseHybridSunShadowMode(value, parsed)) return false;
        sunShadowMode_.store(static_cast<uint32_t>(parsed), std::memory_order_relaxed);
        return true;
    }
    if (key == kDebugViewAttribute) {
        hybrid_core::HybridDebugView parsed = hybrid_core::HybridDebugView::Off;
        if (!hybrid_core::parseHybridDebugView(value, parsed)) return false;
        debugView_.store(static_cast<uint32_t>(parsed), std::memory_order_relaxed);
        return true;
    }
    return false;
}

void HybridModule::build() {
    auto framework = framework_.lock();
    auto worldPipeline = worldPipeline_.lock();
    if (framework == nullptr || worldPipeline == nullptr) {
        throw std::runtime_error("HybridModule::build called without an active framework or pipeline");
    }
    auto device = framework->device();

    hasPrevCamera_ = false;
    prevRasterViewProj_ = glm::mat4(1.0f);
    prevCameraPos_ = glm::dvec3(0.0);

    worldPrepare_->build();
    gbufferSampler_ = gpu::Sampler::create(device, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    createRenderPass(device);
    createFrameResources(*framework);
    createPipelines(device);

    const uint32_t frameCount = static_cast<uint32_t>(frames_.size());
    contexts_.clear();
    contexts_.reserve(frameCount);
    for (uint32_t i = 0; i < frameCount; ++i) {
        contexts_.push_back(HybridModuleContext::create(framework->contexts()[i], worldPipeline->contexts()[i],
                                                        shared_from_this()));
    }

    radiante::out() << "[Hybrid] built " << width_ << "x" << height_ << " (jitter="
                    << (useJitter_.load(std::memory_order_relaxed) ? "on" : "off") << ", sun_shadow="
                    << hybrid_core::hybridSunShadowModeName(
                           static_cast<hybrid_core::HybridSunShadowMode>(sunShadowMode_.load(std::memory_order_relaxed)))
                    << ", debug_view="
                    << hybrid_core::hybridDebugViewName(
                           static_cast<hybrid_core::HybridDebugView>(debugView_.load(std::memory_order_relaxed)))
                    << ")" << std::endl;
}

std::vector<std::shared_ptr<WorldModuleContext>> &HybridModule::contexts() {
    return contexts_;
}

void HybridModule::bindTexture(std::shared_ptr<gpu::Sampler> sampler,
                               std::shared_ptr<gpu::DeviceLocalImage> image,
                               int index) {
    if (sampler == nullptr || image == nullptr || index < 0 || static_cast<uint32_t>(index) >= kMaxBindlessTextures) {
        return;
    }
    for (const Frame &frame : frames_) {
        if (frame.gbufferTable == nullptr) continue;
        frame.gbufferTable->bindSamplerImage(sampler, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0,
                                             static_cast<uint32_t>(index));
    }
}

void HybridModule::preClose() {
    contexts_.clear();
    gbufferPipeline_ = nullptr;
    lightingPipeline_ = nullptr;
    gbufferRenderPass_ = nullptr;
    gbufferSampler_ = nullptr;
    frames_.clear();
    worldPrepare_ = nullptr;
}

void HybridModule::createRenderPass(const std::shared_ptr<gpu::Device> &device) {
    const auto colorDesc = [](VkFormat format) {
        return VkAttachmentDescription{
            .format = format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
    };

    const VkAttachmentDescription depthDesc{
        .format = VK_FORMAT_D32_SFLOAT,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    };

    gbufferRenderPass_ =
        gpu::RenderPassBuilder{}
            .beginAttachmentDescription()
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R8G8B8A8_UNORM))
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R16G16B16A16_SFLOAT))
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R32_UINT))
            .defineAttachmentDescription(depthDesc)
            .endAttachmentDescription()
            .beginAttachmentReference()
            .defineAttachmentReference({0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({3, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL})
            .endAttachmentReference()
            .beginSubpassDescription()
            .defineSubpassDescription({
                .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                .colorAttachmentIndices = {0, 1, 2},
                .depthStencilAttachmentIndex = 3,
            })
            .endSubpassDescription()
            .build(device);
}

void HybridModule::createFrameResources(Framework &framework) {
    auto device = framework.device();
    auto vma = framework.vma();

    constexpr VkImageUsageFlags kColorAttachmentUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    constexpr VkImageUsageFlags kDepthAttachmentUsage =
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    for (Frame &frame : frames_) {
        frame.albedoEmission = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                             VK_FORMAT_R8G8B8A8_UNORM, kColorAttachmentUsage);
        frame.normalRoughness = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                              VK_FORMAT_R16G16B16A16_SFLOAT, kColorAttachmentUsage);
        frame.materialId = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1, VK_FORMAT_R32_UINT,
                                                         kColorAttachmentUsage);
        frame.depth = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1, VK_FORMAT_D32_SFLOAT,
                                                    kDepthAttachmentUsage);

        frame.framebuffer = gpu::FramebufferBuilder{}
                                .beginAttachment()
                                .defineAttachment(frame.albedoEmission)
                                .defineAttachment(frame.normalRoughness)
                                .defineAttachment(frame.materialId)
                                .defineAttachment(frame.depth)
                                .endAttachment()
                                .build(device, gbufferRenderPass_);

        frame.gbufferFrameUbo = gpu::HostVisibleBuffer::create(vma, device, sizeof(HybridFrameUniforms),
                                                               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        frame.lightingUbo = gpu::HostVisibleBuffer::create(vma, device, sizeof(HybridLightingUniforms),
                                                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);

        frame.gbufferTable = makeGBufferDescriptorTable(device);
        frame.gbufferTable->bindBuffer(frame.gbufferFrameUbo, 0, 1);

        frame.lightingTable = makeLightingDescriptorTable(device);
        frame.lightingTable
            ->bindSamplerImage(gbufferSampler_, frame.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1, 0)
            ->bindSamplerImage(gbufferSampler_, frame.albedoEmission, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 2, 0)
            ->bindSamplerImage(gbufferSampler_, frame.normalRoughness, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 3,
                               0)
            ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 4, 0)
            ->bindImage(frame.outputs[Radiance], VK_IMAGE_LAYOUT_GENERAL, 0, 5)
            ->bindImage(frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_GENERAL, 0, 6)
            ->bindImage(frame.outputs[FirstHitDepth], VK_IMAGE_LAYOUT_GENERAL, 0, 7)
            ->bindImage(frame.outputs[MotionVector], VK_IMAGE_LAYOUT_GENERAL, 0, 8)
            ->bindImage(frame.outputs[NormalRoughness], VK_IMAGE_LAYOUT_GENERAL, 0, 9)
            ->bindBuffer(frame.lightingUbo, 0, 13);
    }
}

void HybridModule::createPipelines(const std::shared_ptr<gpu::Device> &device) {
    auto vertShader =
        gpu::Shader::create(device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_gbuffer_vert.spv").string());
    auto fragShader =
        gpu::Shader::create(device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_gbuffer_frag.spv").string());
    auto compShader =
        gpu::Shader::create(device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_lighting_comp.spv").string());

    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = VK_FALSE;
    raster.rasterizerDiscardEnable = VK_FALSE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
    raster.depthBiasEnable = VK_FALSE;
    raster.lineWidth = 1.0f;

    gbufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(vertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(fragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState({
                .viewport =
                    {
                        .x = 0.0f,
                        .y = 0.0f,
                        .width = static_cast<float>(width_),
                        .height = static_cast<float>(height_),
                        .minDepth = 0.0f,
                        .maxDepth = 1.0f,
                    },
                .scissor = {.offset = {0, 0}, .extent = {width_, height_}},
            })
            .defineRasterizationState(raster)
            .defineDepthStencilState({
                .depthTestEnable = VK_TRUE,
                .depthWriteEnable = VK_TRUE,
                .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL,
            })
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    lightingPipeline_ = gpu::ComputePipelineBuilder{}
                            .defineShader(compShader)
                            .definePipelineLayout(frames_.front().lightingTable)
                            .build(device);
}

void HybridModule::render(HybridModuleContext &context) {
    auto frameworkContext = context.frameworkContext.lock();
    auto framework = frameworkContext != nullptr ? frameworkContext->framework.lock() : nullptr;
    auto world = Renderer::instance().world();
    auto buffers = Renderer::instance().buffers();
    auto chunks = world != nullptr ? world->chunks() : nullptr;
    if (framework == nullptr || world == nullptr || buffers == nullptr || chunks == nullptr ||
        context.worldPrepareContext == nullptr || gbufferPipeline_ == nullptr || lightingPipeline_ == nullptr) {
        return;
    }

    const uint32_t frameIndex = frameworkContext->frameIndex;
    if (frameIndex >= frames_.size()) return;
    Frame &frame = frames_[frameIndex];

    const auto worldUniformBuf = buffers->worldUniformBuffer();
    const auto lastWorldUniformBuf = buffers->lastWorldUniformBuffer();
    const auto skyUniformBuf = buffers->skyUniformBuffer();
    if (worldUniformBuf == nullptr || lastWorldUniformBuf == nullptr || skyUniformBuf == nullptr) return;

    const auto *worldUboPtr = static_cast<const gpu::Data::WorldUBO *>(worldUniformBuf->mappedPtr());
    const gpu::Data::WorldUBO worldUbo =
        worldUboPtr != nullptr ? *worldUboPtr : buffers->lastWrittenWorldUniform();

    const std::shared_ptr<gpu::CommandBuffer> &cmd = frameworkContext->worldCommandBuffer;
    const VkCommandBuffer vkCmd = cmd->vkCommandBuffer();

    // 1. Prepare BLASes, foliage wind displacement, and camera-relative TLAS.
    GpuProfiler::mark(vkCmd, "hybrid:before");
    context.worldPrepareContext->render();
    GpuProfiler::mark(vkCmd, "hybrid:prepare");

    // Ensure freshly uploaded chunk geometry, wind compute outputs, and AS builds are visible to BDA vertex pulls.
    cmd->memoryBarrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                           VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                       VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);

    // 2. Build Vulkan reverse-Z [1, 0] camera matrices and upload Hybrid per-frame UBOs.
    // Radiante's in-game image2D convention (matching world.rgen, Flux phoneCameraRay, FSR3, PostRender,
    // and Minecraft's framebuffer display) places pixel.y = 0 at the bottom of the screen. Negating row 1
    // of the top-down Vulkan projection aligns HybridModule 1:1 with in-game Radiante while RenderLab keeps
    // top-down PNG orientation.
    const bool useJitter = useJitter_.load(std::memory_order_relaxed);
    const glm::mat4 rasterView = hybrid_core::undoRadianteViewFlip(worldUbo.cameraEffectedViewMat);
    const glm::mat4 reverseZProj =
        hybrid_core::flipProjectionY(hybrid_core::normalizeVulkanReverseZProj(worldUbo.cameraProjMat));
    const glm::vec2 appliedJitter = useJitter ? worldUbo.cameraJitter : glm::vec2(0.0f);
    const glm::mat4 jitteredProj =
        hybrid_core::applyVulkanPixelJitter(reverseZProj, appliedJitter, width_, height_);
    const glm::mat4 rasterViewProj = jitteredProj * rasterView;
    const glm::mat4 unjitteredViewProj = reverseZProj * rasterView;
    const glm::mat4 rasterViewProjInv = glm::inverse(rasterViewProj);

    const glm::dvec3 cameraPos(worldUbo.cameraPos.x, worldUbo.cameraPos.y, worldUbo.cameraPos.z);
    const glm::vec3 cameraDelta = hasPrevCamera_ ? glm::vec3(cameraPos - prevCameraPos_) : glm::vec3(0.0f);

    HybridFrameUniforms frameUniforms{};
    frameUniforms.rasterViewProj = rasterViewProj;
    frameUniforms.rasterView = rasterView;
    frameUniforms.width = width_;
    frameUniforms.height = height_;
    frameUniforms.flags = 0u;
    frameUniforms.pad0 = 0u;
    frame.gbufferFrameUbo->uploadToBuffer(&frameUniforms);

    const bool hasTlas = context.worldPrepareContext->tlas != nullptr;
    HybridLightingUniforms lightingUniforms{};
    lightingUniforms.rasterViewProjInv = rasterViewProjInv;
    lightingUniforms.prevRasterViewProj = hasPrevCamera_ ? prevRasterViewProj_ : unjitteredViewProj;
    lightingUniforms.rasterView = rasterView;
    lightingUniforms.cameraDelta = glm::vec4(cameraDelta, 0.0f);
    lightingUniforms.jitterAndBias =
        glm::vec4(appliedJitter.x, appliedJitter.y, kDefaultSunShadowBias, kDefaultMaxShadowDistance);
    lightingUniforms.width = width_;
    lightingUniforms.height = height_;
    lightingUniforms.sunShadowMode = sunShadowMode_.load(std::memory_order_relaxed);
    lightingUniforms.debugView = debugView_.load(std::memory_order_relaxed);
    lightingUniforms.hasTlas = hasTlas ? 1u : 0u;
    lightingUniforms.hasPrevCamera = hasPrevCamera_ ? 1u : 0u;
    frame.lightingUbo->uploadToBuffer(&lightingUniforms);

    // 3. Rasterize visible chunk sections into the G-buffer via zero-copy BDA vertex pulling.
    cmd->sync({
        {frame.albedoEmission, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.normalRoughness, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.materialId, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.depth, gpu::ImageUsage::DepthAttachment, 0, true},
    });

    VkClearValue clearAlbedo{};
    clearAlbedo.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkClearValue clearNormal{};
    clearNormal.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkClearValue clearMatId{};
    clearMatId.color.uint32[0] = 0u;
    VkClearValue clearDepth{};
    clearDepth.depthStencil = {0.0f, 0u};

    cmd->beginRenderPass({
        .renderPass = gbufferRenderPass_,
        .framebuffer = frame.framebuffer,
        .renderAreaExtent = {width_, height_},
        .clearValues = {clearAlbedo, clearNormal, clearMatId, clearDepth},
    });
    cmd->bindGraphicsPipeline(gbufferPipeline_)
        ->bindDescriptorTable(frame.gbufferTable, VK_PIPELINE_BIND_POINT_GRAPHICS);

    const hybrid_core::HybridFrustum frustum = hybrid_core::HybridFrustum::extractVulkan(unjitteredViewProj);
    const VkPipelineLayout gbufferLayout = frame.gbufferTable->vkPipelineLayout();
    {
        std::unique_lock<std::recursive_mutex> chunksLock(chunks->mutex());
        const auto &slots = chunks->chunks();
        const auto &occupied = chunks->occupied();
        const bool useOccupied = occupied.size() == slots.size();
        const glm::ivec4 grid = chunks->chunkGridInfo();
        const size_t gridCount =
            (grid.x > 0 && grid.y > 0 && grid.z > 0)
                ? static_cast<size_t>(grid.x) * static_cast<size_t>(grid.y) * static_cast<size_t>(grid.z)
                : slots.size();
        const size_t drawLimit = std::min(slots.size(), gridCount);

        for (size_t i = 0; i < drawLimit; ++i) {
            if (useOccupied && occupied[i] == 0u) continue;
            const Chunk1 *chunk = slots[i].get();
            if (chunk == nullptr || chunk->geometryBuffer == nullptr || chunk->geometryMeta == nullptr ||
                chunk->geometryMeta->empty()) {
                continue;
            }

            const float relX = static_cast<float>(static_cast<double>(chunk->x) - cameraPos.x);
            const float relY = static_cast<float>(static_cast<double>(chunk->y) - cameraPos.y);
            const float relZ = static_cast<float>(static_cast<double>(chunk->z) - cameraPos.z);

            const bool hasBoundsXZ = chunk->maxX > chunk->minX && chunk->maxZ > chunk->minZ;
            const float minX = hasBoundsXZ ? static_cast<float>(static_cast<double>(chunk->minX) - cameraPos.x) : relX;
            const float maxX =
                hasBoundsXZ ? static_cast<float>(static_cast<double>(chunk->maxX) - cameraPos.x) : (relX + 16.0f);
            const float minZ = hasBoundsXZ ? static_cast<float>(static_cast<double>(chunk->minZ) - cameraPos.z) : relZ;
            const float maxZ =
                hasBoundsXZ ? static_cast<float>(static_cast<double>(chunk->maxZ) - cameraPos.z) : (relZ + 16.0f);

            // Small pad keeps swaying foliage and jittered boundary triangles from popping at frustum edges.
            constexpr float kPad = 0.5f;
            if (!frustum.intersectsAabb(glm::vec3(minX - kPad, relY - kPad, minZ - kPad),
                                        glm::vec3(maxX + kPad, relY + 16.0f + kPad, maxZ + kPad))) {
                continue;
            }

            const VkDeviceAddress baseAddr = chunk->geometryBuffer->bufferAddress();
            if (baseAddr == 0) continue;

            for (const ChunkGeometryMeta &meta : *chunk->geometryMeta) {
                if (meta.indexCount == 0u || meta.vertexCount == 0u) continue;
                if (!isDrawableTerrainGeometry(meta.geometryType)) continue;

                uint32_t flags = (static_cast<uint32_t>(meta.geometryType) & 0xFFu) << 8u;
                if (meta.shortIndices) flags |= kDrawFlagShortIndices;
                if (meta.wide) flags |= kDrawFlagWidePos;
                if (meta.compactMaterial) flags |= kDrawFlagCompactMat;

                const HybridDrawPushConstants pc{
                    .indexAddr = baseAddr + meta.indexOffset,
                    .posAddr = baseAddr + meta.positionOffset,
                    .matAddr = baseAddr + meta.materialOffset,
                    .flags = flags,
                    .sectionSlot = static_cast<uint32_t>(i),
                    .sectionOffsetCamRel = glm::vec4(relX, relY, relZ, 0.0f),
                };
                vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
                vkCmdDraw(vkCmd, meta.indexCount, 1u, 0u, 0u);
            }
        }
    }
    cmd->endRenderPass();
    GpuProfiler::mark(vkCmd, "hybrid:gbuffer");

    // 4. Shade G-buffer with Ray Query sun shadows and write the 5 upstream output images.
    constexpr VkPipelineStageFlags2 kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    cmd->sync({
        {frame.depth, gpu::ImageUsage::Sampled, kCompute},
        {frame.albedoEmission, gpu::ImageUsage::Sampled, kCompute},
        {frame.normalRoughness, gpu::ImageUsage::Sampled, kCompute},
        {frame.materialId, gpu::ImageUsage::Sampled, kCompute},
        {frame.outputs[Radiance], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[LinearDepth], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[FirstHitDepth], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[MotionVector], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[NormalRoughness], gpu::ImageUsage::StorageWrite, kCompute, true},
    });

    if (hasTlas) {
        frame.lightingTable->bindAS(context.worldPrepareContext->tlas, 0, 0);
    }
    frame.lightingTable->bindBuffer(worldUniformBuf, 0, 10)
        ->bindBuffer(lastWorldUniformBuf, 0, 11)
        ->bindBuffer(skyUniformBuf, 0, 12);

    cmd->bindDescriptorTable(frame.lightingTable, VK_PIPELINE_BIND_POINT_COMPUTE)
        ->bindComputePipeline(lightingPipeline_);
    vkCmdDispatch(vkCmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
    GpuProfiler::mark(vkCmd, "hybrid:lighting");

    prevRasterViewProj_ = unjitteredViewProj;
    prevCameraPos_ = cameraPos;
    hasPrevCamera_ = true;
}

// ---- HybridModuleContext

HybridModuleContext::HybridModuleContext(std::shared_ptr<FrameworkContext> frameworkContext,
                                         std::shared_ptr<WorldPipelineContext> worldPipelineContext,
                                         std::shared_ptr<HybridModule> hybridModule)
    : WorldModuleContext(frameworkContext, worldPipelineContext),
      hybridModule(hybridModule),
      worldPrepareContext(hybridModule->worldPrepare_->context(frameworkContext->frameIndex)) {}

void HybridModuleContext::render() {
    if (auto module = hybridModule.lock()) module->render(*this);
}
