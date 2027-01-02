#include "prism/render/modules/world/hybrid/hybrid_module.hpp"

#include "prism/gpu/physical_device.hpp"
#include "prism/render/buffers.hpp"
#include "prism/render/chunks.hpp"
#include "prism/render/entities.hpp"
#include "prism/render/gpu_profiler.hpp"
#include "prism/render/modules/world/ray_tracing/submodules/world_prepare.hpp"
#include "prism/render/pipeline.hpp"
#include "prism/render/render_framework.hpp"
#include "prism/render/renderer.hpp"
#include "prism/render/world.hpp"
#include "prism/util/logging.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace {

constexpr std::string_view kTrue = "render_pipeline.true";
constexpr std::string_view kFalse = "render_pipeline.false";

constexpr std::string_view kUseJitterAttribute = "render_pipeline.module.hybrid.attribute.use_jitter";
constexpr std::string_view kSunShadowModeAttribute = "render_pipeline.module.hybrid.attribute.sun_shadow_mode";
constexpr std::string_view kTransparentSunShadowsAttribute =
    "render_pipeline.module.hybrid.attribute.transparent_sun_shadows";
constexpr std::string_view kSoftShadowsAttribute = "render_pipeline.module.hybrid.attribute.soft_shadows";
constexpr std::string_view kDdgiAttribute = "render_pipeline.module.hybrid.attribute.ddgi";
constexpr std::string_view kDdgiFeedbackAttribute = "render_pipeline.module.hybrid.attribute.ddgi_feedback";
constexpr std::string_view kDdgiSkyAssistAttribute = "render_pipeline.module.hybrid.attribute.ddgi_sky_assist";
constexpr std::string_view kCaveAmbientBrightnessAttribute =
    "render_pipeline.module.hybrid.attribute.cave_ambient_brightness";
constexpr std::string_view kWaterEffectStrengthAttribute =
    "render_pipeline.module.hybrid.attribute.water_effect_strength";
constexpr std::string_view kDebugViewAttribute = "render_pipeline.module.hybrid.attribute.debug_view";
constexpr std::string_view kMaxLocalRaysAttribute = "render_pipeline.module.hybrid.attribute.max_local_rays";

constexpr float kMinCaveAmbientBrightness = 0.0f;
constexpr float kMaxCaveAmbientBrightness = 10.0f;
constexpr float kMinWaterEffectStrength = 0.0f;
constexpr float kMaxWaterEffectStrength = 2.0f;
constexpr uint32_t kMaxLocalRaysHardCap = 4u;

constexpr float kHybridLocalLightGain = 7.5f;

constexpr uint32_t kLightingFlagTransparentSunShadows = 1u << 0u;
constexpr uint32_t kLightingFlagSoftShadows = 1u << 1u;
constexpr uint32_t kLightingFlagRayReconstruction = 1u << 2u;
constexpr uint32_t kLightingFlagDdgi = 1u << 3u;
constexpr uint32_t kLightingFlagDdgiSkyAssist = 1u << 4u;

struct DdgiStats {
    uint32_t traced = 0;
    uint32_t relocated = 0;
    uint32_t disabled = 0;
    uint32_t reused = 0;
    uint32_t environmentReused = 0;
};
static_assert(sizeof(DdgiStats) == 20);

float hybridLocalLumaCpu(const glm::vec3 &c) noexcept {
    return glm::dot(glm::max(c, glm::vec3(0.0f)), glm::vec3(0.2126f, 0.7152f, 0.0722f));
}

glm::vec3 hybridEmissiveColorCpu(const glm::vec3 &c) noexcept {
    const float luma = hybridLocalLumaCpu(c);
    return glm::max(glm::mix(c, glm::vec3(luma), -0.3f), glm::vec3(0.0f));
}

float computeEntityLightRange(const glm::vec3 &intensity,
                              hybrid_core::HybridLocalLightFalloff falloff,
                              float minRange,
                              float maxRange) noexcept {
    const float peak = std::max({intensity.r, intensity.g, intensity.b});
    if (falloff == hybrid_core::HybridLocalLightFalloff::Beam) {
        return std::clamp(28.0f, minRange, maxRange);
    }
    if (falloff == hybrid_core::HybridLocalLightFalloff::Flame) {
        return std::clamp(11.0f * std::pow(std::max(peak, 0.05f), 0.35f), minRange, maxRange);
    }
    return std::clamp(std::sqrt(std::max(peak, 0.05f) / 0.015f), minRange, maxRange);
}

glm::vec3 transformEntityPointToCamRel(const Entity &e, const glm::vec3 &p, const glm::dvec3 &cameraPos) noexcept {
    glm::vec3 lp = p;
    if (e.hasLocalTransform) {
        const auto &m = e.localTransform.matrix;
        lp = glm::vec3(m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3],
                       m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3],
                       m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z + m[2][3]);
    }
    return glm::vec3(static_cast<float>(e.x + static_cast<double>(lp.x) - cameraPos.x),
                     static_cast<float>(e.y + static_cast<double>(lp.y) - cameraPos.y),
                     static_cast<float>(e.z + static_cast<double>(lp.z) - cameraPos.z));
}

float entityLocalScaleFactor(const Entity &e) noexcept {
    if (!e.hasLocalTransform) return 1.0f;
    const auto &m = e.localTransform.matrix;
    const glm::vec3 c0(m[0][0], m[1][0], m[2][0]);
    const glm::vec3 c1(m[0][1], m[1][1], m[2][1]);
    const glm::vec3 c2(m[0][2], m[1][2], m[2][2]);
    const float det = std::abs(glm::dot(c0, glm::cross(c1, c2)));
    return (det > 1e-6f && std::isfinite(det)) ? std::cbrt(det) : 1.0f;
}

bool parseClampedUint(std::string_view text, uint32_t minVal, uint32_t maxVal, uint32_t &out) noexcept {
    if (text.empty()) return false;
    std::string tmp(text);
    char *end = nullptr;
    const unsigned long parsed = std::strtoul(tmp.c_str(), &end, 10);
    if (end == tmp.c_str()) return false;
    while (end != tmp.c_str() + tmp.size() && std::isspace(static_cast<unsigned char>(*end))) {
        ++end;
    }
    if (end != tmp.c_str() + tmp.size()) return false;
    out = std::clamp(static_cast<uint32_t>(parsed), minVal, maxVal);
    return true;
}

bool parseClampedFloat(std::string_view text, float minVal, float maxVal, float &out) noexcept {
    if (text.empty()) return false;
    std::string tmp(text);
    char *end = nullptr;
    const float parsed = std::strtof(tmp.c_str(), &end);
    if (end == tmp.c_str() || !std::isfinite(parsed)) return false;
    while (end != tmp.c_str() + tmp.size() && std::isspace(static_cast<unsigned char>(*end))) {
        ++end;
    }
    if (end != tmp.c_str() + tmp.size()) return false;
    out = std::clamp(parsed, minVal, maxVal);
    return true;
}

constexpr uint32_t kMaxBindlessTextures = 4096u;
constexpr float kDefaultSunShadowBias = 0.03f;
constexpr float kDefaultMaxShadowDistance = 512.0f;

constexpr uint32_t kDrawFlagShortIndices = 1u << 0u;
constexpr uint32_t kDrawFlagWidePos = 1u << 1u;
constexpr uint32_t kDrawFlagCompactMat = 1u << 2u;
constexpr uint32_t kDrawFlagWindy = 1u << 3u;

constexpr double kWindPeriod = 4096.0;

float wrapWindCoord(double v) noexcept {
    return static_cast<float>(v - std::floor(v / kWindPeriod) * kWindPeriod);
}

// Matches TLAS instance mask constants in common/mapping.hpp.
constexpr int kMaskWorld = 1;
constexpr int kMaskPlayer = 2;
constexpr int kMaskHand = 8;
constexpr int kMaskParticle = 32;

// Matches hybrid_entity_gbuffer.{vert,frag} entity flags.
constexpr uint32_t kEntityFlagSlimeShell = 1u << 4u;
constexpr uint32_t kEntityFlagHand = 1u << 0u;
constexpr uint32_t kEntityFlagHasPrevGeo = 1u << 1u;
constexpr uint32_t kEntityFlagIsText = 1u << 2u;
constexpr uint32_t kEntityFlagZOffsetForward = 1u << 3u;

constexpr size_t kInitialEntityDrawCapacity = 256u;

// Matches hybrid_gbuffer.{vert,frag} & hybrid_entity_gbuffer.{vert,frag} HybridFrameUBO (std140).
struct HybridFrameUniforms {
    glm::mat4 rasterViewProj;
    glm::mat4 rasterView;
    glm::mat4 prevRasterViewProj;
    glm::mat4 handRasterViewProj;
    glm::mat4 prevHandRasterViewProj;
    glm::mat4 handCamFixedRot;
    glm::mat4 textureMat;
    glm::vec4 cameraDelta;
    glm::vec4 jitterAndScreen;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint32_t overlayTextureID;
    uint32_t skyType;
    float waterEffectStrength;
    uint32_t pad1;
    uint32_t pad2;
    glm::vec4 wrappedCameraPos; // xyz = wrapped into [0, 4096) in double on CPU, w = 0
    glm::vec4 currWind;         // x = windTime, y = windStrength, z = windWeather, w = 0
    glm::vec4 prevWind;         // x = prevWindTime, y = prevWindStrength, z = prevWindWeather, w = historyInvalid
};
static_assert(sizeof(HybridFrameUniforms) == 560, "HybridFrameUniforms must match hybrid_gbuffer.vert");

// Matches hybrid_gbuffer.vert & hybrid_entity_gbuffer.vert HybridDrawPushConstants.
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
    glm::mat4 handRasterViewProjInv;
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
    uint32_t hasGeometryTables;
    uint32_t lightingFlags;
    glm::vec4 styleParams;      // x = caveAmbientBrightness, y = waterEffectStrength, z/w = reserved
    glm::ivec4 cameraCellOrigin; // xyz = splitCameraHalfCell origin, w = frameCounter
    glm::vec4 cameraCellFrac;    // xyz = splitCameraHalfCell frac, w = sunHalfAngleRad (0 when soft shadows off)
};
static_assert(sizeof(HybridLightingUniforms) == 368, "HybridLightingUniforms must match hybrid_lighting.comp");

// Matches hybrid_shadow_temporal.comp & hybrid_shadow_atrous.comp HybridDenoiseUBO (std140).
struct HybridDenoiseUniforms {
    glm::mat4 invProj;
    glm::mat4 invHandProj;
    glm::mat4 invRasterView;
    glm::mat4 prevInvProj;
    glm::mat4 prevInvHandProj;
    glm::mat4 prevInvRasterView;
    glm::vec4 cameraDelta;
    uint32_t width;
    uint32_t height;
    uint32_t hardReset;
    uint32_t localReset;
    uint32_t debugView;
    uint32_t lightingFlags;
    uint32_t frameIndex;
    uint32_t pad0;
    glm::vec4 styleParams;
};
static_assert(sizeof(HybridDenoiseUniforms) == 448,
              "HybridDenoiseUniforms must match hybrid_shadow_temporal.comp and hybrid_shadow_atrous.comp");

// Matches hybrid_shadow_atrous.comp HybridAtrousPushConstants.
struct HybridAtrousPushConstants {
    uint32_t stepSize;
    uint32_t isFinalPass;
};
static_assert(sizeof(HybridAtrousPushConstants) == 8);

glm::vec4 transformRow(const VkTransformMatrixKHR &t, int row) noexcept {
    return glm::vec4(t.matrix[row][0], t.matrix[row][1], t.matrix[row][2], t.matrix[row][3]);
}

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
        .defineDescriptorLayoutSetBinding({
            .binding = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 3,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 4,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 5,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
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

std::shared_ptr<gpu::DescriptorTable> makeClusterMarkDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    return gpu::DescriptorTableBuilder{}
        .beginDescriptorLayoutSet()
        .beginDescriptorLayoutSetBinding()
        .defineDescriptorLayoutSetBinding({
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 3,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .endDescriptorLayoutSetBinding()
        .endDescriptorLayoutSet()
        .build(device);
}

std::shared_ptr<gpu::DescriptorTable> makeClusterDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    return gpu::DescriptorTableBuilder{}
        .beginDescriptorLayoutSet()
        .beginDescriptorLayoutSetBinding()
        .defineDescriptorLayoutSetBinding({
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 3,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 4,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        })
        .endDescriptorLayoutSetBinding()
        .endDescriptorLayoutSet()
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
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 14,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    for (uint32_t b = 15; b <= 18; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 19,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = kMaxBindlessTextures,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 20,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    // Clustered local-lighting bindings (M4a-1, appended at 21..24 without disturbing 0..20).
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 21,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 22,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 23,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 24,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    // Visibility cache & raw denoiser outputs (M4b, appended at 25..27 without disturbing 0..24).
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 25,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 26,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 27,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    for (uint32_t binding = 28; binding <= 30; ++binding) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    for (uint32_t binding = 31; binding <= 37; ++binding) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }

    bindings.endDescriptorLayoutSetBinding().endDescriptorLayoutSet();
    return builder.build(device);
}

std::shared_ptr<gpu::DescriptorTable> makeShadowTemporalDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    gpu::DescriptorTableBuilder builder;
    auto &bindings = builder.beginDescriptorLayoutSet().beginDescriptorLayoutSetBinding();
    for (uint32_t b = 0; b <= 10; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    for (uint32_t b = 11; b <= 12; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 13,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.endDescriptorLayoutSetBinding().endDescriptorLayoutSet();
    return builder.build(device);
}

std::shared_ptr<gpu::DescriptorTable> makeShadowAtrousDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    gpu::DescriptorTableBuilder builder;
    auto &bindings = builder.beginDescriptorLayoutSet().beginDescriptorLayoutSetBinding();
    for (uint32_t b = 0; b <= 6; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    for (uint32_t b = 7; b <= 8; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    for (uint32_t b = 9; b <= 11; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 12,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    bindings.endDescriptorLayoutSetBinding().endDescriptorLayoutSet();
    builder.definePushConstant({
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(HybridAtrousPushConstants),
    });
    return builder.build(device);
}

std::shared_ptr<gpu::DescriptorTable> makeTransparentDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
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
        .defineDescriptorLayoutSetBinding({
            .binding = 2,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 3,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        })
        .defineDescriptorLayoutSetBinding({
            .binding = 4,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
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

std::shared_ptr<gpu::DescriptorTable> makeCompositeDescriptorTable(const std::shared_ptr<gpu::Device> &device) {
    gpu::DescriptorTableBuilder builder;
    auto &bindings = builder.beginDescriptorLayoutSet().beginDescriptorLayoutSetBinding();
    for (uint32_t b = 0; b <= 4; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 5,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
    for (uint32_t b = 6; b <= 7; ++b) {
        bindings.defineDescriptorLayoutSetBinding({
            .binding = b,
            .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        });
    }
    bindings.defineDescriptorLayoutSetBinding({
        .binding = 8,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    });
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

    // Consumers build first. Only DLSS RR connects these outputs and supplies all three at render size.
    // Derive this from the graph on every rebuild so a saved runtime setting cannot bypass the shadow filter.
    Frame &frame = frames_[frameIndex];
    frame.rayReconstruction = images[DiffuseAlbedoMetallic] != nullptr;
    if ((images[SpecularAlbedo] != nullptr) != frame.rayReconstruction ||
        (images[SpecularHitDepth] != nullptr) != frame.rayReconstruction) {
        radiante::err() << "[Hybrid] incomplete DLSS Ray Reconstruction guides" << std::endl;
        return false;
    }
    for (uint32_t i = 0; i < outputImageNum; ++i) {
        if (images[i] == nullptr) {
            const bool unusedGuide = i >= DiffuseAlbedoMetallic;
            images[i] = gpu::DeviceLocalImage::create(framework->device(), framework->vma(), false,
                                                      unusedGuide ? 1 : width_, unusedGuide ? 1 : height_, 1,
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
    bool transparentSunShadows = true;
    bool softShadows = true;
    bool ddgi = false;
    bool ddgiFeedback = false;
    bool ddgiSkyAssist = false;
    float caveAmbientBrightness = 1.0f;
    float waterEffectStrength = 1.0f;
    hybrid_core::HybridDebugView debugView = hybrid_core::HybridDebugView::Off;
    uint32_t maxLocalRays = hybrid_core::kHybridDefaultMaxLocalRaysPerPx;

    if (const std::string *v = valueOf(kUseJitterAttribute)) {
        useJitter = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kSunShadowModeAttribute)) {
        hybrid_core::parseHybridSunShadowMode(*v, sunShadowMode);
    }
    if (const std::string *v = valueOf(kTransparentSunShadowsAttribute)) {
        transparentSunShadows = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kSoftShadowsAttribute)) {
        softShadows = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kDdgiAttribute)) {
        ddgi = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kDdgiFeedbackAttribute)) {
        ddgiFeedback = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kDdgiSkyAssistAttribute)) {
        ddgiSkyAssist = (*v == kTrue);
    }
    if (const std::string *v = valueOf(kCaveAmbientBrightnessAttribute)) {
        parseClampedFloat(*v, kMinCaveAmbientBrightness, kMaxCaveAmbientBrightness, caveAmbientBrightness);
    }
    if (const std::string *v = valueOf(kWaterEffectStrengthAttribute)) {
        parseClampedFloat(*v, kMinWaterEffectStrength, kMaxWaterEffectStrength, waterEffectStrength);
    }
    if (const std::string *v = valueOf(kDebugViewAttribute)) {
        hybrid_core::parseHybridDebugView(*v, debugView);
    }
    if (const std::string *v = valueOf(kMaxLocalRaysAttribute)) {
        parseClampedUint(*v, 0u, kMaxLocalRaysHardCap, maxLocalRays);
    }

    useJitter_.store(useJitter, std::memory_order_relaxed);
    sunShadowMode_.store(static_cast<uint32_t>(sunShadowMode), std::memory_order_relaxed);
    transparentSunShadows_.store(transparentSunShadows, std::memory_order_relaxed);
    softShadows_.store(softShadows, std::memory_order_relaxed);
    ddgi_.store(ddgi, std::memory_order_relaxed);
    ddgiFeedback_.store(ddgiFeedback, std::memory_order_relaxed);
    ddgiSkyAssist_.store(ddgiSkyAssist, std::memory_order_relaxed);
    caveAmbientBrightness_.store(caveAmbientBrightness, std::memory_order_relaxed);
    waterEffectStrength_.store(waterEffectStrength, std::memory_order_relaxed);
    debugView_.store(static_cast<uint32_t>(debugView), std::memory_order_relaxed);
    maxLocalRaysPerPx_.store(maxLocalRays, std::memory_order_relaxed);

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
    if (key == kTransparentSunShadowsAttribute) {
        if (value != kTrue && value != kFalse) return false;
        transparentSunShadows_.store(value == kTrue, std::memory_order_relaxed);
        return true;
    }
    if (key == kSoftShadowsAttribute) {
        if (value != kTrue && value != kFalse) return false;
        softShadows_.store(value == kTrue, std::memory_order_relaxed);
        return true;
    }
    if (key == kDdgiSkyAssistAttribute) {
        if (value != kTrue && value != kFalse) return false;
        ddgiSkyAssist_.store(value == kTrue, std::memory_order_relaxed);
        return true;
    }
    if (key == kDdgiFeedbackAttribute) {
        if (value != kTrue && value != kFalse) return false;
        ddgiFeedback_.store(value == kTrue, std::memory_order_relaxed);
        return true;
    }
    if (key == kDdgiAttribute) {
        if (value != kTrue && value != kFalse) return false;
        ddgi_.store(value == kTrue, std::memory_order_relaxed);
        return true;
    }
    if (key == kCaveAmbientBrightnessAttribute) {
        float parsed = 1.0f;
        if (!parseClampedFloat(value, kMinCaveAmbientBrightness, kMaxCaveAmbientBrightness, parsed)) return false;
        caveAmbientBrightness_.store(parsed, std::memory_order_relaxed);
        return true;
    }
    if (key == kWaterEffectStrengthAttribute) {
        float parsed = 1.0f;
        if (!parseClampedFloat(value, kMinWaterEffectStrength, kMaxWaterEffectStrength, parsed)) return false;
        waterEffectStrength_.store(parsed, std::memory_order_relaxed);
        return true;
    }
    if (key == kDebugViewAttribute) {
        hybrid_core::HybridDebugView parsed = hybrid_core::HybridDebugView::Off;
        if (!hybrid_core::parseHybridDebugView(value, parsed)) return false;
        debugView_.store(static_cast<uint32_t>(parsed), std::memory_order_relaxed);
        return true;
    }
    if (key == kMaxLocalRaysAttribute) {
        uint32_t parsed = hybrid_core::kHybridDefaultMaxLocalRaysPerPx;
        if (!parseClampedUint(value, 0u, kMaxLocalRaysHardCap, parsed)) return false;
        maxLocalRaysPerPx_.store(parsed, std::memory_order_relaxed);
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
    prevHandRasterViewProj_ = glm::mat4(1.0f);
    prevCameraView_ = glm::mat4(1.0f);
    prevInvProj_ = glm::mat4(1.0f);
    prevInvHandProj_ = glm::mat4(1.0f);
    prevInvRasterView_ = glm::mat4(1.0f);
    prevCameraPos_ = glm::dvec3(0.0);
    prevPrimaryDir_ = glm::vec3(0.0f, 1.0f, 0.0f);
    prevPrimaryIsMoon_ = false;
    prevDenoiseFrameIndex_ = -1;
    prevWindTime_ = 0.0f;
    prevWindStrength_ = 0.0f;
    prevWindWeather_ = 1.0f;
    localLightSceneVersion_ = 1u;
    localLightFrameCounter_ = 0u;
    lastGeometryVersion_ = ~0ull;
    lastChunksGeneration_ = ~0ull;
    lastLightChangeSeq_ = ~0ull;
    prevActiveLightIds_.clear();
    prevLightStates_.clear();
    activeLocalLightsCpu_.clear();
    localLightStatsFrameCounter_ = 0u;
    lastReadbackStats_ = {};
    ddgiWasActive_ = false;
    ddgiWasRequested_ = false;
    ddgiFeedbackActive_ = false;
    ddgiSkyAssistActive_ = false;
    ddgiReadbacks_ = 0;
    ddgiResets_ = 0;
    ddgiResetCounts_ = {};
    ddgiAtlas_.reset();
    ddgiIndirect_.reset();
    ddgiIndirectHalf_.reset();
    ddgiFallbackBuffer_.reset();
    ddgiUpload_.reset();
    ddgiGrid_.reset();
    resetVisCachePending_ = true;

    worldPrepare_->build();
    gbufferSampler_ = gpu::Sampler::create(device, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    linearSampler_ = gpu::Sampler::create(device, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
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
                    << ", transparent_sun_shadows="
                    << (transparentSunShadows_.load(std::memory_order_relaxed) ? "on" : "off") << ", soft_shadows="
                    << (softShadows_.load(std::memory_order_relaxed) ? "on" : "off")
                    << ", ray_reconstruction=" << (frames_.front().rayReconstruction ? "on" : "off")
                    << ", cave_ambient=" << caveAmbientBrightness_.load(std::memory_order_relaxed)
                    << ", water_effects=" << waterEffectStrength_.load(std::memory_order_relaxed)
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
        if (frame.gbufferTable != nullptr) {
            frame.gbufferTable->bindSamplerImage(sampler, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0,
                                                 static_cast<uint32_t>(index));
        }
        if (frame.lightingTable != nullptr) {
            frame.lightingTable->bindSamplerImage(sampler, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 19,
                                                  static_cast<uint32_t>(index));
        }
        if (frame.transparentTable != nullptr) {
            frame.transparentTable->bindSamplerImage(sampler, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0,
                                                     static_cast<uint32_t>(index));
        }
    }
}

void HybridModule::preClose() {
    contexts_.clear();
    gbufferPipeline_ = nullptr;
    doubleSidedGBufferPipeline_ = nullptr;
    windyGBufferPipeline_ = nullptr;
    windyDoubleSidedGBufferPipeline_ = nullptr;
    entityGBufferPipeline_ = nullptr;
    handGBufferPipeline_ = nullptr;
    transparentEntityPipeline_ = nullptr;
    transparentPipeline_ = nullptr;
    clusterMarkPipeline_ = nullptr;
    lightClusterPipeline_ = nullptr;
    ddgiUpdatePipeline_ = nullptr;
    ddgiResolvePipeline_ = nullptr;
    ddgiUpsamplePipeline_ = nullptr;
    ddgiFallbackPipeline_ = nullptr;
    ddgiAtlas_.reset();
    ddgiIndirect_.reset();
    ddgiIndirectHalf_.reset();
    ddgiFallbackBuffer_.reset();
    ddgiUpload_.reset();
    ddgiGrid_.reset();
    lightingPipeline_ = nullptr;
    visCacheCommitPipeline_ = nullptr;
    shadowTemporalPipeline_ = nullptr;
    shadowAtrousPipeline_ = nullptr;
    transparentCompositePipeline_ = nullptr;
    gbufferRenderPass_ = nullptr;
    transparentRenderPass_ = nullptr;
    visCacheBuffer_ = nullptr;
    defaultDummySsbo_ = nullptr;
    defaultTextureMappingBuffer_ = nullptr;
    linearSampler_ = nullptr;
    gbufferSampler_ = nullptr;
    prevActiveLightIds_.clear();
    prevLightStates_.clear();
    activeLocalLightsCpu_.clear();
    prevDenoiseFrameIndex_ = -1;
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
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R16G16_SFLOAT))
            .defineAttachmentDescription(depthDesc)
            .endAttachmentDescription()
            .beginAttachmentReference()
            .defineAttachmentReference({0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({3, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL})
            .defineAttachmentReference({4, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL})
            .endAttachmentReference()
            .beginSubpassDescription()
            .defineSubpassDescription({
                .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
                .colorAttachmentIndices = {0, 1, 2, 3},
                .depthStencilAttachmentIndex = 4,
            })
            .endSubpassDescription()
            .build(device);

    const VkAttachmentDescription depthLoadDesc{
        .format = VK_FORMAT_D32_SFLOAT,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
    };

    transparentRenderPass_ =
        gpu::RenderPassBuilder{}
            .beginAttachmentDescription()
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R16G16B16A16_SFLOAT))
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R16G16B16A16_SFLOAT))
            .defineAttachmentDescription(colorDesc(VK_FORMAT_R16G16_SFLOAT))
            .defineAttachmentDescription(depthLoadDesc)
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
    static_assert(sizeof(EntityDrawRecord) == 144, "EntityDrawRecord must match hybrid_entity_gbuffer.vert");
    auto device = framework.device();
    auto vma = framework.vma();

    constexpr VkImageUsageFlags kColorAttachmentUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    constexpr VkImageUsageFlags kDepthAttachmentUsage =
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    // Fallback TextureMapping SSBO filled with -1 indices so fragment shaders can bind safely before first upload.
    defaultTextureMappingBuffer_ = gpu::HostVisibleBuffer::create(
        vma, device, sizeof(gpu::Data::TextureMapping), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    {
        std::vector<gpu::Data::TextureMapEntry> emptyMap(
            kMaxBindlessTextures, gpu::Data::TextureMapEntry{-1, -1, 0, -1});
        defaultTextureMappingBuffer_->uploadToBuffer(emptyMap.data(),
                                                     emptyMap.size() * sizeof(gpu::Data::TextureMapEntry), 0);
    }
    defaultDummySsbo_ = gpu::HostVisibleBuffer::create(vma, device, 64u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    {
        std::array<uint64_t, 8> zeros{};
        defaultDummySsbo_->uploadToBuffer(zeros.data(), sizeof(zeros), 0);
    }

    const uint32_t initGridX =
        (std::max(width_, 1u) + hybrid_core::kHybridClusterTileSize - 1u) / hybrid_core::kHybridClusterTileSize;
    const uint32_t initGridY =
        (std::max(height_, 1u) + hybrid_core::kHybridClusterTileSize - 1u) / hybrid_core::kHybridClusterTileSize;
    const uint32_t initTileCount = std::max(initGridX * initGridY, 1u);
    const uint32_t initClusterCount = std::max(initTileCount * hybrid_core::kHybridClusterGridZ, 1u);

    // Completed visibility entries and a separate table for the current frame's atomic reductions.
    visCacheBuffer_ = gpu::DeviceLocalBuffer::create(
        vma, device, false, hybrid_core::kHybridVisCacheBytes,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    resetVisCachePending_ = true;

    constexpr VkImageUsageFlags kStorageSampledUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

    for (Frame &frame : frames_) {
        frame.ddgiGridBuffer.reset();
        frame.ddgiStatsBuffer.reset();
        frame.ddgiStatsPending = false;
        frame.ddgiReset = false;
        frame.ddgiLocalReset = false;
        frame.albedoEmission = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                             VK_FORMAT_R8G8B8A8_UNORM, kColorAttachmentUsage);
        frame.normalRoughness = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                              VK_FORMAT_R16G16B16A16_SFLOAT, kColorAttachmentUsage);
        frame.materialId = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1, VK_FORMAT_R32_UINT,
                                                         kColorAttachmentUsage);
        frame.dynamicMotion = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                            VK_FORMAT_R16G16_SFLOAT, kColorAttachmentUsage);
        frame.depth = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1, VK_FORMAT_D32_SFLOAT,
                                                    kDepthAttachmentUsage);

        frame.framebuffer = gpu::FramebufferBuilder{}
                                .beginAttachment()
                                .defineAttachment(frame.albedoEmission)
                                .defineAttachment(frame.normalRoughness)
                                .defineAttachment(frame.materialId)
                                .defineAttachment(frame.dynamicMotion)
                                .defineAttachment(frame.depth)
                                .endAttachment()
                                .build(device, gbufferRenderPass_);

        frame.opaqueRadiance = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.rawSunVis = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.rawLocalDirect = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.denoiseSunPing = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.denoiseLocalPing = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.denoiseSunPong = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.denoiseLocalPong = gpu::DeviceLocalImage::create(
            device, vma, false, width_, height_, 1, VK_FORMAT_R16G16B16A16_SFLOAT, kStorageSampledUsage);
        frame.transAccum = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                         VK_FORMAT_R16G16B16A16_SFLOAT, kColorAttachmentUsage);
        frame.transModulate = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                            VK_FORMAT_R16G16B16A16_SFLOAT, kColorAttachmentUsage);
        frame.transRefract = gpu::DeviceLocalImage::create(device, vma, false, width_, height_, 1,
                                                           VK_FORMAT_R16G16_SFLOAT, kColorAttachmentUsage);
        frame.transparentFramebuffer = gpu::FramebufferBuilder{}
                                           .beginAttachment()
                                           .defineAttachment(frame.transAccum)
                                           .defineAttachment(frame.transModulate)
                                           .defineAttachment(frame.transRefract)
                                           .defineAttachment(frame.depth)
                                           .endAttachment()
                                           .build(device, transparentRenderPass_);

        frame.gbufferFrameUbo = gpu::HostVisibleBuffer::create(vma, device, sizeof(HybridFrameUniforms),
                                                               VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        frame.entityDrawCapacity = kInitialEntityDrawCapacity;
        frame.entityDrawBuffer = gpu::HostVisibleBuffer::create(
            vma, device, frame.entityDrawCapacity * sizeof(EntityDrawRecord), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        frame.lightingUbo = gpu::HostVisibleBuffer::create(vma, device, sizeof(HybridLightingUniforms),
                                                           VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        frame.denoiseUbo = gpu::HostVisibleBuffer::create(vma, device, sizeof(HybridDenoiseUniforms),
                                                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        frame.localLightsBuffer = gpu::HostVisibleBuffer::create(
            vma, device,
            static_cast<size_t>(hybrid_core::kHybridMaxActiveLights) * sizeof(hybrid_core::HybridLocalLight),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        frame.tileActiveSliceMaskCapacity = initTileCount;
        frame.tileActiveSliceMaskBuffer = gpu::DeviceLocalBuffer::create(
            vma, device, false, static_cast<size_t>(initTileCount) * sizeof(uint32_t),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        frame.clusterGridCapacity = initClusterCount;
        frame.clusterGridBuffer = gpu::DeviceLocalBuffer::create(
            vma, device, false, static_cast<size_t>(initClusterCount) * sizeof(hybrid_core::HybridCluster),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        frame.clusterUboBuffer = gpu::HostVisibleBuffer::create(vma, device, sizeof(hybrid_core::HybridClusterUBO),
                                                                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        frame.localStatsBuffer = gpu::HostVisibleBuffer::create(
            vma, device, sizeof(hybrid_core::HybridLocalLightStats), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        {
            hybrid_core::HybridLocalLightStats zeroStats{};
            frame.localStatsBuffer->uploadToBuffer(&zeroStats, sizeof(zeroStats), 0);
        }
        frame.localStatsPendingReadback = false;

        frame.gbufferTable = makeGBufferDescriptorTable(device);
        frame.gbufferTable->bindBuffer(frame.gbufferFrameUbo, 0, 1)
            ->bindBuffer(frame.entityDrawBuffer, 0, 2)
            ->bindBuffer(defaultTextureMappingBuffer_, 0, 3);
        frame.boundTextureMappingBuffer = defaultTextureMappingBuffer_->vkBuffer();

        frame.clusterMarkTable = makeClusterMarkDescriptorTable(device);
        frame.clusterMarkTable
            ->bindSamplerImage(gbufferSampler_, frame.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, 0)
            ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1, 0)
            ->bindBuffer(frame.tileActiveSliceMaskBuffer, 0, 2)
            ->bindBuffer(frame.clusterUboBuffer, 0, 3);

        frame.clusterTable = makeClusterDescriptorTable(device);
        frame.clusterTable->bindBuffer(frame.localLightsBuffer, 0, 0)
            ->bindBuffer(frame.clusterGridBuffer, 0, 1)
            ->bindBuffer(frame.clusterUboBuffer, 0, 2)
            ->bindBuffer(frame.localStatsBuffer, 0, 3)
            ->bindBuffer(frame.tileActiveSliceMaskBuffer, 0, 4);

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
            ->bindBuffer(frame.lightingUbo, 0, 13)
            ->bindSamplerImage(gbufferSampler_, frame.dynamicMotion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 14, 0)
            ->bindBuffer(defaultDummySsbo_, 0, 15)
            ->bindBuffer(defaultDummySsbo_, 0, 16)
            ->bindBuffer(defaultDummySsbo_, 0, 17)
            ->bindBuffer(defaultDummySsbo_, 0, 18)
            ->bindImage(frame.opaqueRadiance, VK_IMAGE_LAYOUT_GENERAL, 0, 20)
            ->bindBuffer(frame.localLightsBuffer, 0, 21)
            ->bindBuffer(frame.clusterGridBuffer, 0, 22)
            ->bindBuffer(frame.clusterUboBuffer, 0, 23)
            ->bindBuffer(frame.localStatsBuffer, 0, 24)
            ->bindBuffer(visCacheBuffer_, 0, 25)
            ->bindImage(frame.rawSunVis, VK_IMAGE_LAYOUT_GENERAL, 0, 26)
            ->bindImage(frame.rawLocalDirect, VK_IMAGE_LAYOUT_GENERAL, 0, 27)
            ->bindImage(frame.outputs[DiffuseAlbedoMetallic], VK_IMAGE_LAYOUT_GENERAL, 0, 28)
            ->bindImage(frame.outputs[SpecularAlbedo], VK_IMAGE_LAYOUT_GENERAL, 0, 29)
            ->bindImage(frame.outputs[SpecularHitDepth], VK_IMAGE_LAYOUT_GENERAL, 0, 30)
            ->bindBuffer(defaultDummySsbo_, 0, 31)
            ->bindBuffer(defaultDummySsbo_, 0, 32)
            ->bindBuffer(defaultDummySsbo_, 0, 33)
            ->bindBuffer(defaultDummySsbo_, 0, 34)
            ->bindBuffer(defaultTextureMappingBuffer_, 0, 35)
            ->bindBuffer(defaultDummySsbo_, 0, 36)
            ->bindBuffer(defaultDummySsbo_, 0, 37);
        frame.boundGeometryTables.fill(defaultDummySsbo_->vkBuffer());

        frame.shadowTemporalTable = makeShadowTemporalDescriptorTable(device);
        frame.shadowTemporalTable
            ->bindSamplerImage(gbufferSampler_, frame.rawSunVis, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, 0)
            ->bindSamplerImage(gbufferSampler_, frame.rawLocalDirect, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                               2, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[NormalRoughness],
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 3, 0)
            ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 4, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[MotionVector], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               0, 5, 0)
            // Bind safe dummy previous-frame descriptors until a valid previous frame exists.
            ->bindSamplerImage(gbufferSampler_, frame.rawSunVis, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 6, 0)
            ->bindSamplerImage(gbufferSampler_, frame.rawLocalDirect, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 7, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                               8, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[NormalRoughness],
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 9, 0)
            ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 10, 0)
            ->bindImage(frame.denoiseSunPing, VK_IMAGE_LAYOUT_GENERAL, 0, 11)
            ->bindImage(frame.denoiseLocalPing, VK_IMAGE_LAYOUT_GENERAL, 0, 12)
            ->bindBuffer(frame.denoiseUbo, 0, 13);
        frame.boundPrevHistorySlot = -1;

        frame.shadowAtrousStep0Table = makeShadowAtrousDescriptorTable(device);
        frame.shadowAtrousStep0Table
            ->bindSamplerImage(gbufferSampler_, frame.denoiseSunPing, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, 0)
            ->bindSamplerImage(gbufferSampler_, frame.denoiseLocalPing, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1,
                               0)
            ->bindSamplerImage(gbufferSampler_, frame.rawSunVis, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 2, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                               3, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[NormalRoughness],
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 4, 0)
            ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 5, 0)
            ->bindSamplerImage(gbufferSampler_, frame.albedoEmission, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 6, 0)
            ->bindImage(frame.denoiseSunPong, VK_IMAGE_LAYOUT_GENERAL, 0, 7)
            ->bindImage(frame.denoiseLocalPong, VK_IMAGE_LAYOUT_GENERAL, 0, 8)
            ->bindBuffer(frame.denoiseUbo, 0, 9);

        frame.shadowAtrousStep1Table = makeShadowAtrousDescriptorTable(device);
        frame.shadowAtrousStep1Table
            ->bindSamplerImage(gbufferSampler_, frame.denoiseSunPong, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, 0)
            ->bindSamplerImage(gbufferSampler_, frame.denoiseLocalPong, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1,
                               0)
            ->bindSamplerImage(gbufferSampler_, frame.rawSunVis, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 2, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                               3, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[NormalRoughness],
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 4, 0)
            ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 5, 0)
            ->bindSamplerImage(gbufferSampler_, frame.albedoEmission, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 6, 0)
            ->bindImage(frame.opaqueRadiance, VK_IMAGE_LAYOUT_GENERAL, 0, 7)
            ->bindImage(frame.opaqueRadiance, VK_IMAGE_LAYOUT_GENERAL, 0, 8)
            ->bindBuffer(frame.denoiseUbo, 0, 9);
        frame.shadowAtrousStep0Table->bindBuffer(defaultDummySsbo_, 0, 12);
        frame.shadowAtrousStep1Table->bindBuffer(defaultDummySsbo_, 0, 12);
        frame.boundAtrousFinalImage = frame.opaqueRadiance->vkImage();

        frame.transparentTable = makeTransparentDescriptorTable(device);
        frame.transparentTable->bindBuffer(frame.gbufferFrameUbo, 0, 1)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                               4, 0);

        frame.compositeTable = makeCompositeDescriptorTable(device);
        frame.compositeTable
            ->bindSamplerImage(linearSampler_, frame.opaqueRadiance, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, 0)
            ->bindSamplerImage(gbufferSampler_, frame.transAccum, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1, 0)
            ->bindSamplerImage(gbufferSampler_, frame.transModulate, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 2, 0)
            ->bindSamplerImage(gbufferSampler_, frame.transRefract, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 3, 0)
            ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                               4, 0)
            ->bindImage(frame.outputs[Radiance], VK_IMAGE_LAYOUT_GENERAL, 0, 5)
            ->bindBuffer(frame.lightingUbo, 0, 7)
            ->bindImage(frame.outputs[SpecularAlbedo], VK_IMAGE_LAYOUT_GENERAL, 0, 8);
    }
}

void HybridModule::ensureDdgiResources(Framework &framework, Frame &frame) {
    if (frame.ddgiGridBuffer) return;
    using Grid = hybrid_core::DdgiGrid;
    auto device = framework.device();
    auto vma = framework.vma();
    constexpr auto storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (!ddgiAtlas_) {
        constexpr size_t atlasBytes = 4ull * Grid::count * Grid::probeBytes;
        const size_t indirectBytes = static_cast<size_t>(width_) * height_ * sizeof(glm::vec4);
        const uint32_t halfW = (width_ + 1u) / 2u;
        const uint32_t halfH = (height_ + 1u) / 2u;
        const size_t indirectHalfBytes = static_cast<size_t>(halfW) * halfH * sizeof(glm::vec4);
        const size_t fallbackBytes = 4u * sizeof(uint32_t) + static_cast<size_t>(width_) * height_ * sizeof(uint32_t);
        if (std::max({atlasBytes, indirectBytes, indirectHalfBytes, fallbackBytes}) >
            framework.physicalDevice()->properties().limits.maxStorageBufferRange) {
            throw std::runtime_error("Hybrid DDGI exceeds the device storage buffer range");
        }
        ddgiGrid_ = std::make_unique<Grid>();
        ddgiUpload_ = std::make_unique<Grid::Frame>();
        ddgiIndirect_ = gpu::DeviceLocalBuffer::create(vma, device, false, indirectBytes, storage);
        ddgiIndirectHalf_ = gpu::DeviceLocalBuffer::create(vma, device, false, indirectHalfBytes, storage);
        ddgiFallbackBuffer_ = gpu::DeviceLocalBuffer::create(
            vma, device, false, fallbackBytes,
            storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        ddgiAtlas_ = gpu::DeviceLocalBuffer::create(vma, device, false, atlasBytes, storage);
    }

    frame.ddgiStatsBuffer = gpu::HostVisibleBuffer::create(vma, device, sizeof(DdgiStats), storage);
    frame.ddgiGridBuffer = gpu::HostVisibleBuffer::create(vma, device, sizeof(Grid::Frame), storage);
    frame.lightingTable->bindBuffer(frame.ddgiGridBuffer, 0, 31)
        ->bindBuffer(ddgiAtlas_, 0, 32)
        ->bindBuffer(ddgiIndirect_, 0, 33)
        ->bindBuffer(frame.ddgiStatsBuffer, 0, 34)
        ->bindBuffer(ddgiIndirectHalf_, 0, 36)
        ->bindBuffer(ddgiFallbackBuffer_, 0, 37);
    frame.shadowAtrousStep0Table->bindBuffer(ddgiIndirect_, 0, 12);
    frame.shadowAtrousStep1Table->bindBuffer(ddgiIndirect_, 0, 12);
}

void HybridModule::readDdgiStats(Frame &frame) {
    if (!frame.ddgiStatsPending) return;
    frame.ddgiStatsPending = false;
    frame.ddgiStatsBuffer->downloadFromBuffer();
    DdgiStats stats{};
    std::memcpy(&stats, frame.ddgiStatsBuffer->mappedPtr(), sizeof(stats));
    if (stats.traced + stats.disabled != hybrid_core::DdgiGrid::budget ||
        stats.relocated > stats.traced || stats.environmentReused > stats.traced || stats.reused > stats.environmentReused ||
        (frame.ddgiReset && stats.environmentReused > 0) || (frame.ddgiLocalReset && stats.reused > 0)) {
        throw std::runtime_error("Hybrid DDGI invalid GPU probe counters or stale history");
    }
    ++ddgiReadbacks_;
    if (frame.ddgiReset) ++ddgiResets_;
    // Count the causes carried by this completed frame, never the current CPU
    // scene state. More than one change can invalidate the same frame.
    auto &counts = ddgiResetCounts_;
    counts.geometry += frame.ddgiCauses.geometry;
    counts.generation += frame.ddgiCauses.generation;
    counts.lightChange += frame.ddgiCauses.lightChange;
    counts.camera += frame.ddgiCauses.camera;
    counts.sky += frame.ddgiCauses.sky;
    counts.settings += frame.ddgiCauses.settings;
    counts.localOnly += frame.ddgiCauses.localOnly;
    if (ddgiReadbacks_ == 1 || ddgiReadbacks_ % 300u == 0u) {
        radiante::out() << "[HybridDDGI] traced=" << stats.traced << " relocated=" << stats.relocated
                        << " disabled=" << stats.disabled << " reused=" << stats.reused
                        << " environmentReused=" << stats.environmentReused
                        << " samples=" << ddgiReadbacks_ << " resets=" << ddgiResets_
                        << " geometry=" << counts.geometry << " generation=" << counts.generation
                        << " lightChange=" << counts.lightChange << " camera=" << counts.camera
                        << " sky=" << counts.sky << " settings=" << counts.settings
                        << " localOnly=" << counts.localOnly << std::endl;
    }
}

void HybridModule::createPipelines(const std::shared_ptr<gpu::Device> &device) {
    auto vertShader =
        gpu::Shader::create(device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_gbuffer_vert.spv").string());
    auto fragShader =
        gpu::Shader::create(device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_gbuffer_frag.spv").string());
    auto entityVertShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_entity_gbuffer_vert.spv").string());
    auto entityFragShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_entity_gbuffer_frag.spv").string());
    auto transVertShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_transparent_vert.spv").string());
    auto transFragShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_transparent_frag.spv").string());
    auto clusterMarkShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_cluster_mark_comp.spv").string());
    auto lightClusterShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_light_cluster_comp.spv").string());
    auto ddgiUpdateShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_ddgi_update_comp.spv").string());
    auto ddgiResolveShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_ddgi_resolve_comp.spv").string());
    auto ddgiUpsampleShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_ddgi_upsample_comp.spv").string());
    auto ddgiFallbackShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_ddgi_fallback_comp.spv").string());
    auto compShader =
        gpu::Shader::create(device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_lighting_comp.spv").string());
    auto visCacheCommitShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_vis_cache_commit_comp.spv").string());
    auto shadowTemporalShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_shadow_temporal_comp.spv").string());
    auto shadowAtrousShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_shadow_atrous_comp.spv").string());
    auto transCompShader = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_transparent_composite_comp.spv").string());

    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.depthClampEnable = VK_FALSE;
    raster.rasterizerDiscardEnable = VK_FALSE;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
    raster.depthBiasEnable = VK_FALSE;
    raster.lineWidth = 1.0f;

    // Mask out dynamicMotion (attachment 3) on chunk rasterization so static terrain writes zero extra bandwidth.
    VkPipelineColorBlendAttachmentState noWriteBlend{};
    noWriteBlend.blendEnable = VK_FALSE;
    noWriteBlend.colorWriteMask = 0u;

    const auto makeViewport = [&](float minDepth, float maxDepth) {
        return gpu::GraphicsPipelineBuilder::ViewPortAndScissor{
            .viewport =
                {
                    .x = 0.0f,
                    .y = 0.0f,
                    .width = static_cast<float>(width_),
                    .height = static_cast<float>(height_),
                    .minDepth = minDepth,
                    .maxDepth = maxDepth,
                },
            .scissor = {.offset = {0, 0}, .extent = {width_, height_}},
        };
    };

    const gpu::GraphicsPipelineBuilder::DepthStencilState reverseZDepth{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL,
    };

    // Chunks enable back-face culling (frontFace = CLOCKWISE after flipProjectionY) to eliminate Z-fighting on
    // Minecraft's back-to-back crossed quads (grass, flowers, amethyst clusters, pointed dripstone/ice) and leaves.
    VkPipelineRasterizationStateCreateInfo chunkRaster = raster;
    chunkRaster.cullMode = VK_CULL_MODE_BACK_BIT;

    // Canonical shared middle faces of 2-block-thick leaf canopies ("cutout_double_sided") disable back-face culling
    // so a single plane is visible from both sides without duplicate geometry or affecting opaque/crossed blocks.
    VkPipelineRasterizationStateCreateInfo chunkDoubleSidedRaster = raster;
    chunkDoubleSidedRaster.cullMode = VK_CULL_MODE_NONE;

    // Chunks and world entities share Reverse-Z depth range [0.0, 0.5]; first-person hands use [0.5, 1.0]
    // so held items always pass in front of walls while still self-depth-testing against each other.
    gbufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(vertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(fragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(chunkRaster)
            .defineDepthStencilState(reverseZDepth)
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineColorBlendAttachmentState(noWriteBlend)
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    doubleSidedGBufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(vertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(fragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(chunkDoubleSidedRaster)
            .defineDepthStencilState(reverseZDepth)
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineColorBlendAttachmentState(noWriteBlend)
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    // Windy chunk geometries enable attachment 3 (dynamicMotion) writes so swaying foliage supplies exact
    // per-pixel wind motion vectors without adding write bandwidth to static terrain.
    windyGBufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(vertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(fragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(chunkRaster)
            .defineDepthStencilState(reverseZDepth)
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    windyDoubleSidedGBufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(vertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(fragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(chunkDoubleSidedRaster)
            .defineDepthStencilState(reverseZDepth)
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    entityGBufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(entityVertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(entityFragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(raster)
            .defineDepthStencilState(reverseZDepth)
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    handGBufferPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(gbufferRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(entityVertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(entityFragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.5f, 1.0f))
            .defineRasterizationState(raster)
            .defineDepthStencilState(reverseZDepth)
            .beginColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .defineDefaultColorBlendAttachmentState()
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    clusterMarkPipeline_ = gpu::ComputePipelineBuilder{}
                               .defineShader(clusterMarkShader)
                               .definePipelineLayout(frames_.front().clusterMarkTable)
                               .build(device);

    lightClusterPipeline_ = gpu::ComputePipelineBuilder{}
                                .defineShader(lightClusterShader)
                                .definePipelineLayout(frames_.front().clusterTable)
                                .build(device);

    ddgiUpdatePipeline_ = gpu::ComputePipelineBuilder{}
                              .defineShader(ddgiUpdateShader)
                              .definePipelineLayout(frames_.front().lightingTable)
                              .build(device);
    ddgiResolvePipeline_ = gpu::ComputePipelineBuilder{}
                               .defineShader(ddgiResolveShader)
                               .definePipelineLayout(frames_.front().lightingTable)
                               .build(device);
    ddgiUpsamplePipeline_ = gpu::ComputePipelineBuilder{}
                                .defineShader(ddgiUpsampleShader)
                                .definePipelineLayout(frames_.front().lightingTable)
                                .build(device);
    ddgiFallbackPipeline_ = gpu::ComputePipelineBuilder{}
                                .defineShader(ddgiFallbackShader)
                                .definePipelineLayout(frames_.front().lightingTable)
                                .build(device);

    lightingPipeline_ = gpu::ComputePipelineBuilder{}
                            .defineShader(compShader)
                            .definePipelineLayout(frames_.front().lightingTable)
                            .build(device);

    visCacheCommitPipeline_ = gpu::ComputePipelineBuilder{}
                                  .defineShader(visCacheCommitShader)
                                  .definePipelineLayout(frames_.front().lightingTable)
                                  .build(device);

    shadowTemporalPipeline_ = gpu::ComputePipelineBuilder{}
                                  .defineShader(shadowTemporalShader)
                                  .definePipelineLayout(frames_.front().shadowTemporalTable)
                                  .build(device);

    shadowAtrousPipeline_ = gpu::ComputePipelineBuilder{}
                                .defineShader(shadowAtrousShader)
                                .definePipelineLayout(frames_.front().shadowAtrousStep0Table)
                                .build(device);

    const gpu::GraphicsPipelineBuilder::DepthStencilState reverseZReadOnlyDepth{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_FALSE,
        .depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL,
    };

    VkPipelineColorBlendAttachmentState accumBlend{};
    accumBlend.blendEnable = VK_TRUE;
    accumBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    accumBlend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    accumBlend.colorBlendOp = VK_BLEND_OP_ADD;
    accumBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    accumBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    accumBlend.alphaBlendOp = VK_BLEND_OP_ADD;
    accumBlend.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendAttachmentState modulateBlend{};
    modulateBlend.blendEnable = VK_TRUE;
    modulateBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    modulateBlend.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
    modulateBlend.colorBlendOp = VK_BLEND_OP_ADD;
    modulateBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    modulateBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    modulateBlend.alphaBlendOp = VK_BLEND_OP_MIN;
    modulateBlend.colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendAttachmentState refractBlend{};
    refractBlend.blendEnable = VK_TRUE;
    refractBlend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    refractBlend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
    refractBlend.colorBlendOp = VK_BLEND_OP_ADD;
    refractBlend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    refractBlend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    refractBlend.alphaBlendOp = VK_BLEND_OP_ADD;
    refractBlend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;

    transparentPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(transparentRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(transVertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(transFragShader, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(raster)
            .defineDepthStencilState(reverseZReadOnlyDepth)
            .beginColorBlendAttachmentState()
            .defineColorBlendAttachmentState(accumBlend)
            .defineColorBlendAttachmentState(modulateBlend)
            .defineColorBlendAttachmentState(refractBlend)
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().transparentTable)
            .build(device);

    // Premultiplied over for entity layers. Preserve the water exit marker (accum.a >= 1.5),
    // refractive depth and offset even with overlapping sprites.
    auto entityAccum = accumBlend;
    entityAccum.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    entityAccum.alphaBlendOp = VK_BLEND_OP_MAX;
    auto entityModulate = modulateBlend;
    entityModulate.colorWriteMask &= ~VK_COLOR_COMPONENT_A_BIT;
    auto entityFrag = gpu::Shader::create(
        device, (Renderer::folderPath / "shaders/world/hybrid/hybrid_entity_transparent_frag.spv").string());
    transparentEntityPipeline_ =
        gpu::GraphicsPipelineBuilder{}
            .defineRenderPass(transparentRenderPass_, 0)
            .beginShaderStage()
            .defineShaderStage(entityVertShader, VK_SHADER_STAGE_VERTEX_BIT)
            .defineShaderStage(entityFrag, VK_SHADER_STAGE_FRAGMENT_BIT)
            .endShaderStage()
            .defineVertexInputState<void>()
            .defineViewportScissorState(makeViewport(0.0f, 0.5f))
            .defineRasterizationState(raster)
            .defineDepthStencilState(reverseZReadOnlyDepth)
            .beginColorBlendAttachmentState()
            .defineColorBlendAttachmentState(entityAccum)
            .defineColorBlendAttachmentState(entityModulate)
            .defineColorBlendAttachmentState(noWriteBlend)
            .endColorBlendAttachmentState()
            .definePipelineLayout(frames_.front().gbufferTable)
            .build(device);

    transparentCompositePipeline_ = gpu::ComputePipelineBuilder{}
                                        .defineShader(transCompShader)
                                        .definePipelineLayout(frames_.front().compositeTable)
                                        .build(device);
}

void HybridModule::render(HybridModuleContext &context) {
    auto frameworkContext = context.frameworkContext.lock();
    auto framework = frameworkContext != nullptr ? frameworkContext->framework.lock() : nullptr;
    auto world = Renderer::instance().world();
    auto buffers = Renderer::instance().buffers();
    auto chunks = world != nullptr ? world->chunks() : nullptr;
    if (framework == nullptr || world == nullptr || buffers == nullptr || chunks == nullptr ||
        context.worldPrepareContext == nullptr || gbufferPipeline_ == nullptr ||
        doubleSidedGBufferPipeline_ == nullptr || windyGBufferPipeline_ == nullptr ||
        windyDoubleSidedGBufferPipeline_ == nullptr || entityGBufferPipeline_ == nullptr ||
        handGBufferPipeline_ == nullptr || transparentPipeline_ == nullptr || transparentEntityPipeline_ == nullptr ||
        clusterMarkPipeline_ == nullptr ||
        lightClusterPipeline_ == nullptr || ddgiUpdatePipeline_ == nullptr || ddgiResolvePipeline_ == nullptr ||
        ddgiUpsamplePipeline_ == nullptr || ddgiFallbackPipeline_ == nullptr || lightingPipeline_ == nullptr || visCacheCommitPipeline_ == nullptr ||
        shadowTemporalPipeline_ == nullptr ||
        shadowAtrousPipeline_ == nullptr || transparentCompositePipeline_ == nullptr) {
        return;
    }

    const uint32_t frameIndex = frameworkContext->frameIndex;
    if (frameIndex >= frames_.size()) return;
    Frame &frame = frames_[frameIndex];

    // Non-blocking async stats readback from the previous GPU execution of this exact frame slot (zero vkDeviceWaitIdle).
    readDdgiStats(frame);
    if (frame.localStatsPendingReadback && frame.localStatsBuffer != nullptr) {
        frame.localStatsBuffer->downloadFromBuffer();
        if (const auto *statsPtr =
                static_cast<const hybrid_core::HybridLocalLightStats *>(frame.localStatsBuffer->mappedPtr())) {
            lastReadbackStats_ = *statsPtr;
            static const bool devProfile = std::getenv("RADIANTE_DEV_PROFILE") != nullptr;
            if ((++localLightStatsFrameCounter_ % 300u == 0u) && (devProfile || lastReadbackStats_.activeLightCount > 0u)) {
                radiante::out() << "[HybridLocalLight] active=" << lastReadbackStats_.activeLightCount
                                << " dropped=" << lastReadbackStats_.droppedOverflowCount
                                << " activeClusters=" << lastReadbackStats_.activeClusterCount
                                << " maxCluster=" << lastReadbackStats_.maxClusterCount
                                << " clusterOverflows=" << lastReadbackStats_.clusterOverflows
                                << " rays=" << lastReadbackStats_.localRaysDispatched
                                << " lit=" << lastReadbackStats_.localRaysLit
                                << " occluded=" << lastReadbackStats_.localRaysOccluded
                                << " skipped=" << lastReadbackStats_.skippedNoEvidence
                                << " visHits=" << lastReadbackStats_.visCacheHits
                                << " visMisses=" << lastReadbackStats_.visCacheMisses
                                << " visWrites=" << lastReadbackStats_.visCacheWrites << std::endl;
            }
        }
        frame.localStatsPendingReadback = false;
    }

    const auto worldUniformBuf = buffers->worldUniformBuffer();
    const auto lastWorldUniformBuf = buffers->lastWorldUniformBuffer();
    const auto skyUniformBuf = buffers->skyUniformBuffer();
    if (worldUniformBuf == nullptr || lastWorldUniformBuf == nullptr || skyUniformBuf == nullptr) return;

    const auto *worldUboPtr = static_cast<const gpu::Data::WorldUBO *>(worldUniformBuf->mappedPtr());
    const gpu::Data::WorldUBO worldUbo =
        worldUboPtr != nullptr ? *worldUboPtr : buffers->lastWrittenWorldUniform();
    const auto *skyUboPtr = static_cast<const gpu::Data::SkyUBO *>(skyUniformBuf->mappedPtr());
    const gpu::Data::SkyUBO skyUbo =
        skyUboPtr != nullptr ? *skyUboPtr : buffers->lastWrittenSkyUniform();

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
    const glm::mat4 handReverseZProj = hybrid_core::applyHandFovScale(reverseZProj, worldUbo.handFovScale);
    const glm::vec2 appliedJitter = useJitter ? worldUbo.cameraJitter : glm::vec2(0.0f);
    const glm::mat4 jitteredProj =
        hybrid_core::applyVulkanPixelJitter(reverseZProj, appliedJitter, width_, height_);
    const glm::mat4 jitteredHandProj =
        hybrid_core::applyVulkanPixelJitter(handReverseZProj, appliedJitter, width_, height_);
    const glm::mat4 invJitteredProj = glm::inverse(jitteredProj);
    const glm::mat4 invJitteredHandProj = glm::inverse(jitteredHandProj);
    const glm::mat4 invRasterView = glm::inverse(rasterView);
    const glm::mat4 rasterViewProj = jitteredProj * rasterView;
    const glm::mat4 unjitteredViewProj = reverseZProj * rasterView;
    const glm::mat4 rasterViewProjInv = glm::inverse(rasterViewProj);
    const glm::mat4 handRasterViewProj = jitteredHandProj * rasterView;
    const glm::mat4 unjitteredHandViewProj = handReverseZProj * rasterView;
    const glm::mat4 handRasterViewProjInv = glm::inverse(handRasterViewProj);

    const glm::mat3 currUnbobbedView(worldUbo.cameraViewMat);
    const glm::mat3 prevUnbobbedView(hasPrevCamera_ ? prevCameraView_ : worldUbo.cameraViewMat);
    const glm::mat4 handCamFixedRot = glm::mat4(glm::transpose(prevUnbobbedView) * currUnbobbedView);

    const glm::dvec3 cameraPos(worldUbo.cameraPos.x, worldUbo.cameraPos.y, worldUbo.cameraPos.z);
    const glm::vec3 cameraDelta = hasPrevCamera_ ? glm::vec3(cameraPos - prevCameraPos_) : glm::vec3(0.0f);
    const bool cameraTeleported = hasPrevCamera_ && (glm::length(cameraDelta) > 16.0f);

    const bool windHistoryInvalid = !hasPrevCamera_ ||
                                    std::abs(worldUbo.windTime - prevWindTime_) > 2.0f ||
                                    std::abs(worldUbo.windStrength - prevWindStrength_) > 0.25f ||
                                    cameraTeleported;

    const bool transparentSunShadows = transparentSunShadows_.load(std::memory_order_relaxed);
    const bool softShadows = softShadows_.load(std::memory_order_relaxed);
    const float caveAmbientBrightness =
        std::clamp(caveAmbientBrightness_.load(std::memory_order_relaxed), kMinCaveAmbientBrightness,
                   kMaxCaveAmbientBrightness);
    const float waterEffectStrength =
        std::clamp(waterEffectStrength_.load(std::memory_order_relaxed), kMinWaterEffectStrength,
                   kMaxWaterEffectStrength);

    // Track primary celestial direction (Sun by day, Moon by night) for instant temporal reset on /time set or flip.
    const float sunDirLen = glm::length(skyUbo.sunDirection);
    const glm::vec3 currSunDir =
        (sunDirLen > 1e-6f) ? (skyUbo.sunDirection / sunDirLen) : glm::vec3(0.0f, 1.0f, 0.0f);
    const bool currPrimaryIsMoon = (skyUbo.skyType == 1u) && (currSunDir.y < -0.04f);
    const glm::vec3 currPrimaryDir = currPrimaryIsMoon ? glm::normalize(-currSunDir) : currSunDir;
    const bool primaryDirJumped = !hasPrevCamera_ || (currPrimaryIsMoon != prevPrimaryIsMoon_) ||
                                  (glm::dot(currPrimaryDir, prevPrimaryDir_) < 0.9995f) ||
                                  (buffers->framesSinceTimeSet() <= 1u);

    // Track dynamic scene invalidation: bump localLightSceneVersion_ ONLY when geometry/generation/lightChangeSeq
    // actually change or camera teleports (never blindly every frame so the world-space visibility cache stays hot).
    const uint64_t currGeomVersion = Chunks::geometryVersion();
    const uint64_t currChunksGen = chunks->generation();
    const uint64_t currLightChangeSeq = Chunks::lightChangeSeq();
    const bool chunksGenChanged = (currChunksGen != lastChunksGeneration_);
    const bool geometryChanged = (currGeomVersion != lastGeometryVersion_);
    const bool lightChangeTriggered =
        (lastLightChangeSeq_ != ~0ull) && (currLightChangeSeq != lastLightChangeSeq_);
    const bool sceneInvalidated = !hasPrevCamera_ || geometryChanged || chunksGenChanged ||
                                  cameraTeleported || lightChangeTriggered;
    if (sceneInvalidated) {
        ++localLightSceneVersion_;
        if ((localLightSceneVersion_ & 0xFFFFu) == 0u) {
            ++localLightSceneVersion_;
        }
    }
    lastGeometryVersion_ = currGeomVersion;
    lastChunksGeneration_ = currChunksGen;
    lastLightChangeSeq_ = currLightChangeSeq;
    ++localLightFrameCounter_;

    glm::ivec3 camCellOrigin{0};
    glm::vec3 camCellFrac{0.0f};
    hybrid_core::splitCameraHalfCell(cameraPos, camCellOrigin, camCellFrac);

    HybridFrameUniforms frameUniforms{};
    frameUniforms.rasterViewProj = rasterViewProj;
    frameUniforms.rasterView = rasterView;
    frameUniforms.prevRasterViewProj = hasPrevCamera_ ? prevRasterViewProj_ : unjitteredViewProj;
    frameUniforms.handRasterViewProj = handRasterViewProj;
    frameUniforms.prevHandRasterViewProj = hasPrevCamera_ ? prevHandRasterViewProj_ : unjitteredHandViewProj;
    frameUniforms.handCamFixedRot = handCamFixedRot;
    frameUniforms.textureMat = worldUbo.textureMat;
    frameUniforms.cameraDelta = glm::vec4(cameraDelta, 0.0f);
    frameUniforms.jitterAndScreen =
        glm::vec4(appliedJitter.x, appliedJitter.y, static_cast<float>(width_), static_cast<float>(height_));
    frameUniforms.width = width_;
    frameUniforms.height = height_;
    frameUniforms.flags = hasPrevCamera_ ? 1u : 0u;
    frameUniforms.overlayTextureID = worldUbo.overlayTextureID;
    frameUniforms.skyType = worldUbo.skyType;
    frameUniforms.waterEffectStrength = waterEffectStrength;
    frameUniforms.wrappedCameraPos =
        glm::vec4(wrapWindCoord(cameraPos.x), static_cast<float>(cameraPos.y), wrapWindCoord(cameraPos.z), 0.0f);
    frameUniforms.currWind = glm::vec4(worldUbo.windTime, worldUbo.windStrength, worldUbo.windWeather, 0.0f);
    frameUniforms.prevWind = glm::vec4(hasPrevCamera_ ? prevWindTime_ : worldUbo.windTime,
                                       hasPrevCamera_ ? prevWindStrength_ : worldUbo.windStrength,
                                       hasPrevCamera_ ? prevWindWeather_ : worldUbo.windWeather,
                                       windHistoryInvalid ? 1.0f : 0.0f);
    frame.gbufferFrameUbo->uploadToBuffer(&frameUniforms);
    frame.gbufferTable->bindBuffer(worldUniformBuf, 0, 4)->bindBuffer(skyUniformBuf, 0, 5);

    const auto texMapBuf = buffers->textureMappingBuffer();
    const auto &activeTexMapBuf = (texMapBuf != nullptr) ? texMapBuf : defaultTextureMappingBuffer_;
    if (activeTexMapBuf != nullptr && frame.boundTextureMappingBuffer != activeTexMapBuf->vkBuffer()) {
        frame.gbufferTable->bindBuffer(activeTexMapBuf, 0, 3);
        frame.lightingTable->bindBuffer(activeTexMapBuf, 0, 35);
        frame.boundTextureMappingBuffer = activeTexMapBuf->vkBuffer();
    }

    const bool hasTlas = context.worldPrepareContext->tlas != nullptr;
    const auto &blasOffsetsBuf = context.worldPrepareContext->table(WorldPrepareContext::Table::BlasOffsets);
    const auto &indexAddrsBuf = context.worldPrepareContext->table(WorldPrepareContext::Table::IndexAddresses);
    const auto &materialAddrsBuf = context.worldPrepareContext->table(WorldPrepareContext::Table::MaterialAddresses);
    const auto &positionAddrsBuf = context.worldPrepareContext->table(WorldPrepareContext::Table::PositionAddresses);
    const bool hasGeometryTables = hasTlas && blasOffsetsBuf != nullptr && indexAddrsBuf != nullptr &&
                                   materialAddrsBuf != nullptr && positionAddrsBuf != nullptr;

    uint32_t lightingFlags = 0u;
    if (transparentSunShadows) lightingFlags |= kLightingFlagTransparentSunShadows;
    if (softShadows) lightingFlags |= kLightingFlagSoftShadows;
    if (frame.rayReconstruction) lightingFlags |= kLightingFlagRayReconstruction;
    const bool ddgiRequested = ddgi_.load(std::memory_order_relaxed);
    const bool runDdgi = ddgiRequested && hasGeometryTables;
    const bool feedback = runDdgi && ddgiFeedback_.load(std::memory_order_relaxed);
    const bool feedbackChanged = feedback != ddgiFeedbackActive_;
    const bool skyAssist = runDdgi && ddgiSkyAssist_.load(std::memory_order_relaxed);
    if (skyAssist) lightingFlags |= kLightingFlagDdgiSkyAssist;
    if (skyAssist != ddgiSkyAssistActive_ || runDdgi != ddgiWasActive_) {
        radiante::out() << "[HybridSkyAssist] enabled=" << (skyAssist ? 1 : 0) << std::endl;
        ddgiSkyAssistActive_ = skyAssist;
    }
    if (runDdgi) lightingFlags |= kLightingFlagDdgi;
    if (ddgiRequested != ddgiWasRequested_ || runDdgi != ddgiWasActive_ || feedbackChanged) {
        radiante::out() << "[HybridDDGI] enabled=" << (runDdgi ? 1 : 0)
                        << " requested=" << (ddgiRequested ? 1 : 0)
                        << " ready=" << (hasGeometryTables ? 1 : 0)
                        << " size=" << width_ << "x" << height_ << " feedback=" << (feedback ? 1 : 0) << std::endl;
    }
    ddgiWasRequested_ = ddgiRequested;
    ddgiFeedbackActive_ = feedback;

    HybridLightingUniforms lightingUniforms{};
    lightingUniforms.rasterViewProjInv = rasterViewProjInv;
    lightingUniforms.handRasterViewProjInv = handRasterViewProjInv;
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
    lightingUniforms.hasGeometryTables = hasGeometryTables ? 1u : 0u;
    lightingUniforms.lightingFlags = lightingFlags;
    lightingUniforms.styleParams = glm::vec4(caveAmbientBrightness, waterEffectStrength, 0.0f, 0.0f);
    lightingUniforms.cameraCellOrigin =
        glm::ivec4(camCellOrigin.x, camCellOrigin.y, camCellOrigin.z, static_cast<int32_t>(localLightFrameCounter_));
    lightingUniforms.cameraCellFrac =
        glm::vec4(camCellFrac.x, camCellFrac.y, camCellFrac.z,
                  softShadows ? hybrid_core::kHybridSunHalfAngleRad : 0.0f);
    frame.lightingUbo->uploadToBuffer(&lightingUniforms);

    // 2b. Gather world entities, block entities, dropped items, sign text, and first-person hands into the draw SSBO.
    entityDrawsCpu_.clear();
    worldEntityCmds_.clear();
    transparentEntityCmds_.clear();
    handEntityCmds_.clear();
    {
        const auto &entityDraws = context.worldPrepareContext->entityDraws();
        const auto &lastIdxAddrs = context.worldPrepareContext->entityLastIndexAddresses();
        const auto &lastPosAddrs = context.worldPrepareContext->entityLastPositionAddresses();
        const bool isFirstPerson = (worldUbo.isFirstPerson & 1u) != 0u;
        const bool drawFirstPersonHands = (worldUbo.isFirstPerson & 2u) != 0u;

        for (const WorldPrepareContext::EntityDrawInfo &info : entityDraws) {
            const Entity *entity = info.entity;
            if (entity == nullptr || entity->geometryCount == 0u || entity->indexBufferAddresses == nullptr ||
                entity->positionBufferAddresses == nullptr || entity->materialBufferAddresses == nullptr ||
                entity->indexCounts == nullptr) {
                continue;
            }

            const int rtFlag = entity->rayTracingFlag;
            const bool isHand = (rtFlag & kMaskHand) != 0;
            const bool isWorldEntity = (rtFlag & kMaskWorld) != 0;
            const bool isPlayerBody = (rtFlag & kMaskPlayer) != 0;
            const bool isParticleMask = (rtFlag & kMaskParticle) != 0;

            if (isHand) {
                if (!drawFirstPersonHands) continue;
            } else if (!isWorldEntity && !(isPlayerBody && !isFirstPerson) && !isParticleMask) {
                continue;
            }

            const auto *groupNames = entity->geometryGroupNames.get();
            const uint32_t geomCount = entity->geometryCount;
            if (entity->indexBufferAddresses->size() < geomCount ||
                entity->positionBufferAddresses->size() < geomCount ||
                entity->materialBufferAddresses->size() < geomCount ||
                entity->indexCounts->size() < geomCount) {
                continue;
            }

            for (uint32_t j = 0; j < geomCount; ++j) {
                const uint32_t indexCount = (*entity->indexCounts)[j];
                const uint64_t idxAddr = (*entity->indexBufferAddresses)[j];
                const uint64_t posAddr = (*entity->positionBufferAddresses)[j];
                const uint64_t matAddr = (*entity->materialBufferAddresses)[j];
                if (indexCount == 0u || idxAddr == 0ull || posAddr == 0ull || matAddr == 0ull) continue;

                std::string_view groupName;
                if (groupNames != nullptr && j < groupNames->size()) {
                    groupName = (*groupNames)[j];
                }
                const bool isText = groupName.rfind("text", 0) == 0;
                // Other particle-mask groups include outlines, block breaking and name tag plates.
                const bool particle = isParticleMask && groupName == "hybrid_particle";
                const bool slimeShell = isWorldEntity && groupName == "hybrid_slime_shell";
                if (!isHand && !isWorldEntity && !(isPlayerBody && !isFirstPerson) && !isText && !particle) {
                    continue;
                }

                const uint32_t lastOffset = info.geometryBaseOffset + j;
                const uint64_t lastIdxAddr =
                    (info.hasPrevious && lastOffset < lastIdxAddrs.size()) ? lastIdxAddrs[lastOffset] : 0ull;
                const uint64_t lastPosAddr =
                    (info.hasPrevious && lastOffset < lastPosAddrs.size()) ? lastPosAddrs[lastOffset] : 0ull;
                const bool hasPrevGeo = info.hasPrevious && lastIdxAddr != 0ull && lastPosAddr != 0ull;
                const bool zOffsetForward = isText || (groupName == "entity_solid_z_offset_forward");

                uint32_t eFlags = 0u;
                if (slimeShell) eFlags |= kEntityFlagSlimeShell;
                if (isHand) eFlags |= kEntityFlagHand;
                if (hasPrevGeo) eFlags |= kEntityFlagHasPrevGeo;
                if (isText) eFlags |= kEntityFlagIsText;
                if (zOffsetForward) eFlags |= kEntityFlagZOffsetForward;

                const uint32_t drawIndex = static_cast<uint32_t>(entityDrawsCpu_.size());
                EntityDrawRecord rec{};
                rec.modelRow0 = transformRow(info.objectToWorld, 0);
                rec.modelRow1 = transformRow(info.objectToWorld, 1);
                rec.modelRow2 = transformRow(info.objectToWorld, 2);
                rec.prevModelRow0 = transformRow(info.lastObjectToWorld, 0);
                rec.prevModelRow1 = transformRow(info.lastObjectToWorld, 1);
                rec.prevModelRow2 = transformRow(info.lastObjectToWorld, 2);
                rec.indexAddr = idxAddr;
                rec.posAddr = posAddr;
                rec.matAddr = matAddr;
                rec.lastIndexAddr = lastIdxAddr;
                rec.lastPosAddr = lastPosAddr;
                rec.flags = eFlags;
                rec.pad0 = 0u;
                entityDrawsCpu_.push_back(rec);

                if (isHand) {
                    handEntityCmds_.push_back(EntityDrawCmd{drawIndex, indexCount});
                } else if (particle || slimeShell) {
                    transparentEntityCmds_.push_back(EntityDrawCmd{drawIndex, indexCount});
                } else {
                    worldEntityCmds_.push_back(EntityDrawCmd{drawIndex, indexCount});
                }
            }
        }

        if (!entityDrawsCpu_.empty()) {
            if (entityDrawsCpu_.size() > frame.entityDrawCapacity) {
                const size_t newCap = std::max(entityDrawsCpu_.size() + entityDrawsCpu_.size() / 2u,
                                               frame.entityDrawCapacity * 2u);
                frame.entityDrawCapacity = newCap;
                frame.entityDrawBuffer = gpu::HostVisibleBuffer::create(
                    framework->vma(), framework->device(), newCap * sizeof(EntityDrawRecord),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
                frame.gbufferTable->bindBuffer(frame.entityDrawBuffer, 0, 2);
            }
            frame.entityDrawBuffer->uploadToBuffer(entityDrawsCpu_.data(),
                                                   entityDrawsCpu_.size() * sizeof(EntityDrawRecord), 0);
        }
    }

    // 3. Rasterize visible chunk sections, world entities, and first-person hands into the G-buffer.
    cmd->sync({
        {frame.albedoEmission, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.normalRoughness, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.materialId, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.dynamicMotion, gpu::ImageUsage::ColorAttachment, 0, true},
        {frame.depth, gpu::ImageUsage::DepthAttachment, 0, true},
    });

    VkClearValue clearAlbedo{};
    clearAlbedo.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkClearValue clearNormal{};
    clearNormal.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkClearValue clearMatId{};
    clearMatId.color.uint32[0] = 0u;
    VkClearValue clearDynamicMotion{};
    clearDynamicMotion.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
    VkClearValue clearDepth{};
    clearDepth.depthStencil = {0.0f, 0u};

    cmd->beginRenderPass({
        .renderPass = gbufferRenderPass_,
        .framebuffer = frame.framebuffer,
        .renderAreaExtent = {width_, height_},
        .clearValues = {clearAlbedo, clearNormal, clearMatId, clearDynamicMotion, clearDepth},
    });
    cmd->bindGraphicsPipeline(gbufferPipeline_)
        ->bindDescriptorTable(frame.gbufferTable, VK_PIPELINE_BIND_POINT_GRAPHICS);

    const hybrid_core::HybridFrustum frustum = hybrid_core::HybridFrustum::extractVulkan(unjitteredViewProj);
    const VkPipelineLayout gbufferLayout = frame.gbufferTable->vkPipelineLayout();
    doubleSidedChunkCmds_.clear();
    windyChunkCmds_.clear();
    windyDoubleSidedChunkCmds_.clear();
    transparentChunkCmds_.clear();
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

            const auto *groupNames = chunk->geometryGroupNames.get();
            const auto &metas = *chunk->geometryMeta;
            for (size_t g = 0; g < metas.size(); ++g) {
                const ChunkGeometryMeta &meta = metas[g];
                if (meta.indexCount == 0u || meta.vertexCount == 0u) continue;
                if (!isDrawableTerrainGeometry(meta.geometryType)) continue;

                std::string_view groupName;
                if (groupNames != nullptr && g < groupNames->size()) {
                    groupName = (*groupNames)[g];
                }
                const bool isTranslucentGroup = (groupName == "translucent");
                const bool isDoubleSidedGroup = (groupName == "cutout_double_sided");

                uint32_t flags = (static_cast<uint32_t>(meta.geometryType) & 0xFFu) << 8u;
                if (meta.shortIndices) flags |= kDrawFlagShortIndices;
                if (meta.wide) flags |= kDrawFlagWidePos;
                if (meta.compactMaterial) flags |= kDrawFlagCompactMat;

                // Water, stained glass, ice/slime/honey ("translucent") and clear glass ("cutout") enter the
                // forward transparent pass; hybrid_transparent.vert early-culls non-glass cutout triangles.
                // Double-sided shared leaf faces ("cutout_double_sided") are strictly cutout leaves and skip it.
                if (meta.geometryType == World::WORLD_TRANSPARENT && !isDoubleSidedGroup) {
                    transparentChunkCmds_.push_back(WindyChunkDrawCmd{
                        .indexAddr = baseAddr + meta.indexOffset,
                        .posAddr = baseAddr + meta.positionOffset,
                        .matAddr = baseAddr + meta.materialOffset,
                        .flags = flags,
                        .sectionSlot = static_cast<uint32_t>(i),
                        .indexCount = meta.indexCount,
                        .sectionOffsetCamRel = glm::vec4(relX, relY, relZ, 0.0f),
                    });
                }
                if (isTranslucentGroup) {
                    continue;
                }

                if (meta.windy && (worldUbo.windStrength > 0.0f || prevWindStrength_ > 0.0f)) {
                    flags |= kDrawFlagWindy;
                    auto &cmds = isDoubleSidedGroup ? windyDoubleSidedChunkCmds_ : windyChunkCmds_;
                    cmds.push_back(WindyChunkDrawCmd{
                        .indexAddr = baseAddr + meta.indexOffset,
                        .posAddr = baseAddr + meta.positionOffset,
                        .matAddr = baseAddr + meta.materialOffset,
                        .flags = flags,
                        .sectionSlot = static_cast<uint32_t>(i),
                        .indexCount = meta.indexCount,
                        .sectionOffsetCamRel = glm::vec4(relX, relY, relZ, 0.0f),
                    });
                    continue;
                }

                if (isDoubleSidedGroup) {
                    doubleSidedChunkCmds_.push_back(WindyChunkDrawCmd{
                        .indexAddr = baseAddr + meta.indexOffset,
                        .posAddr = baseAddr + meta.positionOffset,
                        .matAddr = baseAddr + meta.materialOffset,
                        .flags = flags,
                        .sectionSlot = static_cast<uint32_t>(i),
                        .indexCount = meta.indexCount,
                        .sectionOffsetCamRel = glm::vec4(relX, relY, relZ, 0.0f),
                    });
                    continue;
                }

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

    // 3a1. Static double-sided shared leaf faces (canonical middle plane of 2-block-thick canopies).
    if (!doubleSidedChunkCmds_.empty()) {
        cmd->bindGraphicsPipeline(doubleSidedGBufferPipeline_);
        for (const WindyChunkDrawCmd &draw : doubleSidedChunkCmds_) {
            const HybridDrawPushConstants pc{
                .indexAddr = draw.indexAddr,
                .posAddr = draw.posAddr,
                .matAddr = draw.matAddr,
                .flags = draw.flags,
                .sectionSlot = draw.sectionSlot,
                .sectionOffsetCamRel = draw.sectionOffsetCamRel,
            };
            vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
            vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
        }
    }

    // 3a2. Windy foliage chunk geometries (dynamicMotion write enabled for swaying leaves & plants).
    if (!windyChunkCmds_.empty()) {
        cmd->bindGraphicsPipeline(windyGBufferPipeline_);
        for (const WindyChunkDrawCmd &draw : windyChunkCmds_) {
            const HybridDrawPushConstants pc{
                .indexAddr = draw.indexAddr,
                .posAddr = draw.posAddr,
                .matAddr = draw.matAddr,
                .flags = draw.flags,
                .sectionSlot = draw.sectionSlot,
                .sectionOffsetCamRel = draw.sectionOffsetCamRel,
            };
            vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
            vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
        }
    }

    // 3a3. Windy double-sided shared leaf faces (dynamicMotion write enabled + no back-face culling).
    if (!windyDoubleSidedChunkCmds_.empty()) {
        cmd->bindGraphicsPipeline(windyDoubleSidedGBufferPipeline_);
        for (const WindyChunkDrawCmd &draw : windyDoubleSidedChunkCmds_) {
            const HybridDrawPushConstants pc{
                .indexAddr = draw.indexAddr,
                .posAddr = draw.posAddr,
                .matAddr = draw.matAddr,
                .flags = draw.flags,
                .sectionSlot = draw.sectionSlot,
                .sectionOffsetCamRel = draw.sectionOffsetCamRel,
            };
            vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
            vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
        }
    }

    // 3b. World entities, block entities, dropped items, and sign text (Reverse-Z depth [0.0, 0.5]).
    if (!worldEntityCmds_.empty()) {
        cmd->bindGraphicsPipeline(entityGBufferPipeline_);
        for (const EntityDrawCmd &draw : worldEntityCmds_) {
            const HybridDrawPushConstants pc{
                .indexAddr = 0ull,
                .posAddr = 0ull,
                .matAddr = 0ull,
                .flags = 0u,
                .sectionSlot = draw.drawIndex,
                .sectionOffsetCamRel = glm::vec4(0.0f),
            };
            vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
            vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
        }
    }

    // 3c. First-person hands and held items (Reverse-Z depth [0.5, 1.0], always in front of world).
    if (!handEntityCmds_.empty()) {
        cmd->bindGraphicsPipeline(handGBufferPipeline_);
        for (const EntityDrawCmd &draw : handEntityCmds_) {
            const HybridDrawPushConstants pc{
                .indexAddr = 0ull,
                .posAddr = 0ull,
                .matAddr = 0ull,
                .flags = 0u,
                .sectionSlot = draw.drawIndex,
                .sectionOffsetCamRel = glm::vec4(0.0f),
            };
            vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
            vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
        }
    }
    cmd->endRenderPass();
    GpuProfiler::mark(vkCmd, "hybrid:gbuffer");

    // 3d. Assemble global active local lights (dual held + chunk proxies + entity/dropped-item proxies),
    // update per-light world-space invalidation epochs, mark active depth slices, and dispatch 3D frustum clustering.
    constexpr VkPipelineStageFlags2 kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    const uint32_t frameMaxLocalRays = maxLocalRaysPerPx_.load(std::memory_order_relaxed);
    bool localLightHistoryChanged = sceneInvalidated;
    {
        if (!hasPrevCamera_ || chunksGenChanged || cameraTeleported) {
            prevActiveLightIds_.clear();
            prevLightStates_.clear();
            localLightHistoryChanged = true;
        }

        struct RankedLocalLight {
            hybrid_core::HybridLocalLight light;
            float rankScore = 0.0f;
            uint64_t stableId = 0ull;
            bool isHeld = false;
        };
        std::vector<RankedLocalLight> candidates;
        candidates.reserve(256u);

        const float emitScale =
            (worldUbo.emissionBrightness > 0.0f) ? (worldUbo.emissionBrightness / 0.12f) : 1.0f;
        const float heldBrightness =
            (worldUbo.heldLightBrightness > 0.0f) ? worldUbo.heldLightBrightness : 0.12f;
        const float blockLightScale = emitScale * kHybridLocalLightGain;
        const float heldLightScale = (heldBrightness / 0.12f) * kHybridLocalLightGain;

        const auto pushCandidate = [&](hybrid_core::HybridLocalLight l, uint64_t stableId, bool isHeld) {
            if (!isHeld) {
                if (prevActiveLightIds_.find(stableId) != prevActiveLightIds_.end()) {
                    l.flagsAndKind |= hybrid_core::kHybridLightFlagPrevSelected;
                    l.priorityBias = 1.08f;
                } else {
                    l.priorityBias = 1.0f;
                }
            }
            hybrid_core::setHybridLightStableId(l, stableId);
            const glm::vec3 p = glm::vec3(l.posRange);
            const float distSq = std::max(glm::dot(p, p), 1.0f);
            const float rank =
                isHeld ? 1e30f : (hybridLocalLumaCpu(glm::vec3(l.colorRadius)) * l.priorityBias / distSq);
            candidates.push_back(RankedLocalLight{l, rank, stableId, isHeld});
        };

        // Source 1: Dual-hand held lights (WorldUBO.heldLight* & offHandLight*).
        const auto addHeldLight = [&](const glm::vec4 &pos, const glm::vec4 &col,
                                      hybrid_core::HybridLocalLightKind kind, uint64_t stableId) {
            if (!(col.w > 0.0f) || !(pos.w > 0.0f)) return;
            if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || !std::isfinite(pos.w)) {
                return;
            }
            const glm::vec3 intensity = glm::max(glm::vec3(col), glm::vec3(0.0f)) * heldLightScale;
            if (hybridLocalLumaCpu(intensity) <= 1e-6f) return;
            const auto falloff = (col.w > 1.5f) ? hybrid_core::HybridLocalLightFalloff::InvSq
                                                : hybrid_core::HybridLocalLightFalloff::Flame;
            hybrid_core::HybridLocalLight l{};
            l.posRange = glm::vec4(pos.x, pos.y, pos.z, std::clamp(pos.w, 1.0f, 32.0f));
            l.colorRadius = glm::vec4(intensity, 0.10f);
            l.dirShape = glm::vec4(0.0f);
            l.flagsAndKind = hybrid_core::packHybridLightFlags(
                kind, falloff,
                hybrid_core::kHybridLightFlagHeldPriority | hybrid_core::kHybridLightFlagSkipPlayerShadow, 0u);
            l.priorityBias = 1e4f;
            pushCandidate(l, stableId, true);
        };
        addHeldLight(worldUbo.heldLightPos, worldUbo.heldLightColor, hybrid_core::HybridLocalLightKind::HeldMain,
                     hybrid_core::kHybridStableIdHeldMain);
        addHeldLight(worldUbo.offHandLightPos, worldUbo.offHandLightColor, hybrid_core::HybridLocalLightKind::HeldOff,
                     hybrid_core::kHybridStableIdHeldOff);

        // Source 2: Reduced per-chunk block proxies via Chunks::hybridLightSlots() (sphere-frustum culled).
        constexpr float kMaxLightCullDist = hybrid_core::kHybridClusterZFar + 28.0f;
        {
            std::unique_lock<std::recursive_mutex> chunksLock(chunks->mutex());
            const auto &slots = chunks->chunks();
            for (int64_t slotId : chunks->hybridLightSlots()) {
                if (slotId < 0 || static_cast<size_t>(slotId) >= slots.size()) continue;
                const Chunk1 *chunk = slots[static_cast<size_t>(slotId)].get();
                if (chunk == nullptr || chunk->hybridLights == nullptr || chunk->hybridLights->empty()) continue;

                const glm::vec3 secLow(static_cast<float>(static_cast<double>(chunk->x) - cameraPos.x),
                                       static_cast<float>(static_cast<double>(chunk->y) - cameraPos.y),
                                       static_cast<float>(static_cast<double>(chunk->z) - cameraPos.z));
                const glm::vec3 secNearest = glm::clamp(glm::vec3(0.0f), secLow, secLow + glm::vec3(16.0f));
                if (glm::dot(secNearest, secNearest) > kMaxLightCullDist * kMaxLightCullDist) continue;

                for (const HybridChunkLight &cl : *chunk->hybridLights) {
                    const glm::vec3 posCamRel(
                        static_cast<float>(static_cast<double>(chunk->x) + static_cast<double>(cl.localPos.x) -
                                           cameraPos.x),
                        static_cast<float>(static_cast<double>(chunk->y) + static_cast<double>(cl.localPos.y) -
                                           cameraPos.y),
                        static_cast<float>(static_cast<double>(chunk->z) + static_cast<double>(cl.localPos.z) -
                                           cameraPos.z));
                    const float maxReach = hybrid_core::kHybridClusterZFar + cl.maxRange;
                    if (glm::dot(posCamRel, posCamRel) > maxReach * maxReach) continue;
                    if (!frustum.intersectsSphere(posCamRel, cl.maxRange)) continue;

                    const glm::vec3 intensity = glm::max(cl.radiance, glm::vec3(0.0f)) * blockLightScale;
                    if (hybridLocalLumaCpu(intensity) <= 1e-6f) continue;

                    hybrid_core::HybridLocalLight l{};
                    l.posRange = glm::vec4(posCamRel, cl.maxRange);
                    l.colorRadius = glm::vec4(intensity, std::max(cl.emitRadius, 0.03f));
                    l.dirShape = glm::vec4(cl.dir, cl.shapeParam);
                    l.flagsAndKind = hybrid_core::packHybridLightFlags(cl.kind, cl.falloff, cl.flags, 0u);
                    l.priorityBias = 1.0f;
                    pushCandidate(l, cl.stableId, false);
                }
            }
        }

        // Source 3: Entity lights & dropped-item proxies from this frame's EntityBatch.
        if (auto entities = world->entities(); entities != nullptr) {
            if (auto batch = entities->entityBatch(); batch != nullptr) {
                struct BurningEntityAccum {
                    glm::vec3 totalIntensity{0.0f};
                    glm::vec3 weightedPos{0.0f};
                    float weightSum = 0.0f;
                    float maxRadius = 0.35f;
                };
                struct EmissiveModelAccum {
                    glm::vec3 stdRadArea{0.0f};
                    glm::vec3 exactRadArea{0.0f};
                    float stdArea = 0.0f;
                    glm::vec3 weightedPos{0.0f};
                    float weightSum = 0.0f;
                    uint8_t sourceTag = 0u;
                };
                std::unordered_map<int, BurningEntityAccum> burningByEntity;
                std::unordered_map<uint64_t, EmissiveModelAccum> emissiveModels;

                for (const std::shared_ptr<Entity> &entity : batch->entities) {
                    if (entity == nullptr || entity->lightInfos == nullptr || entity->lightInfos->empty() ||
                        entity->coordinate != World::WORLD) {
                        continue;
                    }
                    const float rScale = entityLocalScaleFactor(*entity);
                    const uint64_t entHash = static_cast<uint64_t>(static_cast<uint32_t>(entity->hashCode));
                    uint32_t pointSubIdx = 0u;

                    for (const LightInfo &li : *entity->lightInfos) {
                        if (li.area <= 1e-6f ||
                            std::max({li.radiance.r, li.radiance.g, li.radiance.b}) <= 1e-6f) {
                            continue;
                        }
                        const uint8_t tag = li.hybridSourceTag;

                        if (tag == static_cast<uint8_t>(hybrid_core::HybridLightSourceTag::BurningEntity)) {
                            const glm::vec3 posCamRel = transformEntityPointToCamRel(*entity, li.p0, cameraPos);
                            const glm::vec3 intensity = glm::max(li.radiance, glm::vec3(0.0f)) * blockLightScale;
                            const float w = std::max(hybridLocalLumaCpu(intensity), 1e-5f);
                            BurningEntityAccum &acc = burningByEntity[entity->hashCode];
                            acc.totalIntensity += intensity;
                            acc.weightedPos += posCamRel * w;
                            acc.weightSum += w;
                            acc.maxRadius = std::max(acc.maxRadius, std::max(li.normal.x * rScale, 0.35f));
                            continue;
                        }

                        if (li.kind >= 1.5f) {
                            const glm::vec3 posCamRel = transformEntityPointToCamRel(*entity, li.p0, cameraPos);
                            const glm::vec3 intensity = glm::max(li.radiance, glm::vec3(0.0f)) * blockLightScale;
                            if (hybridLocalLumaCpu(intensity) <= 1e-6f) continue;

                            const bool isDropped =
                                (tag == static_cast<uint8_t>(hybrid_core::HybridLightSourceTag::DroppedItemProxy));
                            const bool isBeam = (li.normal.z > 0.5f);
                            glm::vec3 dir(0.0f);
                            float shapeParam = 0.0f;
                            auto falloff = (li.normal.y > 0.5f) ? hybrid_core::HybridLocalLightFalloff::InvSq
                                                                : hybrid_core::HybridLocalLightFalloff::Flame;
                            if (isBeam) {
                                const glm::vec3 p1CamRel = transformEntityPointToCamRel(*entity, li.p1, cameraPos);
                                const glm::vec3 delta = p1CamRel - posCamRel;
                                const float len = glm::length(delta);
                                if (len > 1e-4f) {
                                    dir = delta / len;
                                    shapeParam = 14.0f;
                                    falloff = hybrid_core::HybridLocalLightFalloff::Beam;
                                }
                            }
                            const float maxRange =
                                computeEntityLightRange(intensity, falloff, 6.0f, isBeam ? 28.0f : 18.0f);
                            const float maxReach = hybrid_core::kHybridClusterZFar + maxRange;
                            if (glm::dot(posCamRel, posCamRel) > maxReach * maxReach) continue;
                            if (!frustum.intersectsSphere(posCamRel, maxRange)) continue;

                            const float emitRadius =
                                isDropped ? 0.14f
                                          : std::clamp((li.normal.x > 0.0f ? li.normal.x * rScale : 0.15f), 0.05f,
                                                       0.45f);
                            const auto kind = isDropped ? hybrid_core::HybridLocalLightKind::DroppedItemProxy
                                                        : hybrid_core::HybridLocalLightKind::MovingEntityLight;
                            const uint64_t stableId =
                                hybrid_core::hybridEntityLightStableId(entHash, pointSubIdx++, tag);

                            hybrid_core::HybridLocalLight l{};
                            l.posRange = glm::vec4(posCamRel, maxRange);
                            l.colorRadius = glm::vec4(intensity, emitRadius);
                            l.dirShape = glm::vec4(dir, shapeParam);
                            l.flagsAndKind = hybrid_core::packHybridLightFlags(kind, falloff, 0u, 0u);
                            l.priorityBias = 1.0f;
                            pushCandidate(l, stableId, false);
                            continue;
                        }

                        // Emissive model triangles on entities (dropped glowstone, item frame sea lantern, glowing mob):
                        // reduce into 1 omni proxy per (entity hashCode, sourceTag) to avoid flooding the light budget.
                        const glm::vec3 centroidLocal = (li.p0 + li.p1 + li.p2) / 3.0f;
                        const glm::vec3 posCamRel = transformEntityPointToCamRel(*entity, centroidLocal, cameraPos);
                        const float scaledArea = li.area * rScale * rScale;
                        const glm::vec3 rad = glm::max(li.radiance, glm::vec3(0.0f));
                        const uint64_t modelKey = (entHash << 8u) | static_cast<uint64_t>(tag);
                        EmissiveModelAccum &acc = emissiveModels[modelKey];
                        acc.sourceTag = tag;
                        if (li.kind > 0.5f) {
                            acc.exactRadArea += rad * scaledArea;
                        } else {
                            acc.stdRadArea += rad * scaledArea;
                            acc.stdArea += scaledArea;
                        }
                        const float w = std::max(hybridLocalLumaCpu(rad) * scaledArea, 1e-6f);
                        acc.weightedPos += posCamRel * w;
                        acc.weightSum += w;
                    }
                }

                // Emit merged burning-entity lights (4 side flames -> 1 proxy per burning entity, r_emit >= 0.35).
                for (const auto &[entityHash, acc] : burningByEntity) {
                    if (acc.weightSum <= 1e-6f) continue;
                    const glm::vec3 posCamRel = acc.weightedPos / acc.weightSum;
                    const float maxRange = computeEntityLightRange(
                        acc.totalIntensity, hybrid_core::HybridLocalLightFalloff::Flame, 6.0f, 16.0f);
                    const float maxReach = hybrid_core::kHybridClusterZFar + maxRange;
                    if (glm::dot(posCamRel, posCamRel) > maxReach * maxReach) continue;
                    if (!frustum.intersectsSphere(posCamRel, maxRange)) continue;

                    const uint64_t stableId = hybrid_core::hybridEntityLightStableId(
                        static_cast<uint64_t>(static_cast<uint32_t>(entityHash)), 0u,
                        static_cast<uint32_t>(hybrid_core::HybridLightSourceTag::BurningEntity));
                    hybrid_core::HybridLocalLight l{};
                    l.posRange = glm::vec4(posCamRel, maxRange);
                    l.colorRadius = glm::vec4(acc.totalIntensity, std::clamp(acc.maxRadius, 0.35f, 0.45f));
                    l.dirShape = glm::vec4(0.0f);
                    l.flagsAndKind = hybrid_core::packHybridLightFlags(
                        hybrid_core::HybridLocalLightKind::MovingEntityLight,
                        hybrid_core::HybridLocalLightFalloff::Flame, 0u, 0u);
                    l.priorityBias = 1.0f;
                    pushCandidate(l, stableId, false);
                }

                // Emit merged emissive-model entity proxies.
                for (const auto &[modelKey, acc] : emissiveModels) {
                    if (acc.weightSum <= 1e-6f) continue;
                    glm::vec3 basePower(0.0f);
                    if (acc.stdArea > 1e-6f) {
                        const float boost = std::clamp(std::sqrt(0.5f / std::max(acc.stdArea, 1e-4f)), 1.0f, 5.0f);
                        basePower += hybridEmissiveColorCpu(acc.stdRadArea) * (1.92f * boost);
                    }
                    if (std::max({acc.exactRadArea.r, acc.exactRadArea.g, acc.exactRadArea.b}) > 1e-6f) {
                        basePower += hybridEmissiveColorCpu(acc.exactRadArea) * 5.0f;
                    }
                    // Normalize closed-model flux by Cauchy projected area (~1/3.5 of summed faces).
                    const glm::vec3 intensity = basePower * (0.35f * blockLightScale);
                    if (hybridLocalLumaCpu(intensity) <= 1e-6f) continue;

                    const glm::vec3 posCamRel = acc.weightedPos / acc.weightSum;
                    const float maxRange =
                        computeEntityLightRange(intensity, hybrid_core::HybridLocalLightFalloff::InvSq, 6.0f, 16.0f);
                    const float maxReach = hybrid_core::kHybridClusterZFar + maxRange;
                    if (glm::dot(posCamRel, posCamRel) > maxReach * maxReach) continue;
                    if (!frustum.intersectsSphere(posCamRel, maxRange)) continue;

                    const bool isDropped =
                        (acc.sourceTag == static_cast<uint8_t>(hybrid_core::HybridLightSourceTag::DroppedItemProxy));
                    const uint64_t entHash = modelKey >> 8u;
                    const uint64_t stableId =
                        hybrid_core::hybridEntityLightStableId(entHash, 0x8000u, acc.sourceTag);

                    hybrid_core::HybridLocalLight l{};
                    l.posRange = glm::vec4(posCamRel, maxRange);
                    l.colorRadius = glm::vec4(intensity, isDropped ? 0.14f : 0.22f);
                    l.dirShape = glm::vec4(0.0f);
                    l.flagsAndKind = hybrid_core::packHybridLightFlags(
                        isDropped ? hybrid_core::HybridLocalLightKind::DroppedItemProxy
                                  : hybrid_core::HybridLocalLightKind::MovingEntityLight,
                        hybrid_core::HybridLocalLightFalloff::InvSq, 0u, 0u);
                    l.priorityBias = 1.0f;
                    pushCandidate(l, stableId, false);
                }
            }
        }

        // Cap active lights to kHybridMaxActiveLights (1024), preserving held lights and top-ranked candidates.
        uint32_t droppedOverflowCount = 0u;
        if (candidates.size() > hybrid_core::kHybridMaxActiveLights) {
            droppedOverflowCount = static_cast<uint32_t>(candidates.size() - hybrid_core::kHybridMaxActiveLights);
            std::nth_element(candidates.begin(),
                             candidates.begin() + static_cast<std::ptrdiff_t>(hybrid_core::kHybridMaxActiveLights),
                             candidates.end(), [](const RankedLocalLight &a, const RankedLocalLight &b) {
                                 return a.rankScore > b.rankScore ||
                                        (a.rankScore == b.rankScore && a.stableId < b.stableId);
                             });
            candidates.resize(hybrid_core::kHybridMaxActiveLights);
        }

        activeLocalLightsCpu_.clear();
        activeLocalLightsCpu_.reserve(candidates.size());
        prevActiveLightIds_.clear();
        prevActiveLightIds_.reserve(candidates.size());
        for (RankedLocalLight &c : candidates) {
            const glm::dvec3 worldPos = cameraPos + glm::dvec3(c.light.posRange.x, c.light.posRange.y,
                                                               c.light.posRange.z);
            const float luma = hybridLocalLumaCpu(glm::vec3(c.light.colorRadius));
            auto it = prevLightStates_.find(c.stableId);
            uint16_t epochLo = 1u;
            if (it == prevLightStates_.end()) {
                prevLightStates_.emplace(c.stableId, PrevLightState{worldPos, luma, 1u, localLightFrameCounter_});
                localLightHistoryChanged = true;
            } else {
                const bool reappeared = (it->second.lastSeenFrame + 1u != localLightFrameCounter_);
                const double movedDist = glm::length(worldPos - it->second.worldPos);
                const float relLumaDiff =
                    std::abs(luma - it->second.luma) / std::max(std::max(luma, it->second.luma), 1e-5f);
                if (reappeared || movedDist > 0.02 || relLumaDiff > 0.03f) {
                    it->second.epochLo = static_cast<uint16_t>(it->second.epochLo + 1u);
                    if (it->second.epochLo == 0u) {
                        it->second.epochLo = 1u;
                    }
                    it->second.worldPos = worldPos;
                    it->second.luma = luma;
                }
                if (reappeared || movedDist > 0.15 || relLumaDiff > 0.10f) {
                    localLightHistoryChanged = true;
                }
                it->second.lastSeenFrame = localLightFrameCounter_;
                epochLo = it->second.epochLo;
            }
            hybrid_core::setHybridLightEpochLo(c.light, epochLo);
            activeLocalLightsCpu_.push_back(c.light);
            if (!c.isHeld) {
                prevActiveLightIds_.insert(c.stableId);
            }
        }

        // Detect any active light extinguished/picked up on this frame (first-frame zero residual) and prune stale map
        // entries unseen for > 32 frames so memory stays bounded.
        for (auto it = prevLightStates_.begin(); it != prevLightStates_.end();) {
            const uint32_t unseen = localLightFrameCounter_ - it->second.lastSeenFrame;
            if (unseen == 1u) {
                localLightHistoryChanged = true;
            }
            if (unseen > 32u) {
                it = prevLightStates_.erase(it);
            } else {
                ++it;
            }
        }

        const uint32_t clusterFlags = hybrid_core::kHybridClusterFlagActiveMaskEnabled |
                                      hybrid_core::kHybridClusterFlagDepthPartitioned;
        const hybrid_core::HybridClusterUBO clusterUbo = hybrid_core::makeHybridClusterUBO(
            reverseZProj, rasterView, width_, height_, static_cast<uint32_t>(activeLocalLightsCpu_.size()),
            frameMaxLocalRays, localLightSceneVersion_,
            hybrid_core::kHybridClusterZNear, hybrid_core::kHybridClusterZFar, hybrid_core::kHybridClusterGridZ,
            clusterFlags, localLightFrameCounter_, hybrid_core::kHybridVisCacheMask,
            hybrid_core::kHybridVisCacheDefaultMaxAge);

        const uint32_t requiredTiles = std::max(clusterUbo.gridX * clusterUbo.gridY, 1u);
        if (frame.tileActiveSliceMaskBuffer == nullptr || frame.tileActiveSliceMaskCapacity < requiredTiles) {
            frame.tileActiveSliceMaskCapacity = requiredTiles;
            frame.tileActiveSliceMaskBuffer = gpu::DeviceLocalBuffer::create(
                framework->vma(), framework->device(), false, static_cast<size_t>(requiredTiles) * sizeof(uint32_t),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            frame.clusterMarkTable->bindBuffer(frame.tileActiveSliceMaskBuffer, 0, 2);
            frame.clusterTable->bindBuffer(frame.tileActiveSliceMaskBuffer, 0, 4);
        }

        const uint32_t requiredClusters = std::max(requiredTiles * clusterUbo.gridZ, 1u);
        if (frame.clusterGridBuffer == nullptr || frame.clusterGridCapacity < requiredClusters) {
            frame.clusterGridCapacity = requiredClusters;
            frame.clusterGridBuffer = gpu::DeviceLocalBuffer::create(
                framework->vma(), framework->device(), false,
                static_cast<size_t>(requiredClusters) * sizeof(hybrid_core::HybridCluster),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            frame.clusterTable->bindBuffer(frame.clusterGridBuffer, 0, 1);
            frame.lightingTable->bindBuffer(frame.clusterGridBuffer, 0, 22);
        }

        if (!activeLocalLightsCpu_.empty()) {
            frame.localLightsBuffer->uploadToBuffer(
                activeLocalLightsCpu_.data(),
                activeLocalLightsCpu_.size() * sizeof(hybrid_core::HybridLocalLight), 0);
        }
        frame.clusterUboBuffer->uploadToBuffer(const_cast<hybrid_core::HybridClusterUBO *>(&clusterUbo),
                                               sizeof(clusterUbo), 0);

        hybrid_core::HybridLocalLightStats initStats{};
        initStats.activeLightCount = static_cast<uint32_t>(activeLocalLightsCpu_.size());
        initStats.droppedOverflowCount = droppedOverflowCount;
        frame.localStatsBuffer->uploadToBuffer(&initStats, sizeof(initStats), 0);
        frame.localStatsPendingReadback = true;

        // Initialize both halves once after build().
        if (resetVisCachePending_ && visCacheBuffer_ != nullptr) {
            vkCmdFillBuffer(vkCmd, visCacheBuffer_->vkBuffer(), 0, VK_WHOLE_SIZE, 0u);
            cmd->memoryBarrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               kCompute, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            resetVisCachePending_ = false;
        }

        // Transition G-buffer depth & materialId for active-cluster depth slice marking.
        cmd->sync({
            {frame.depth, gpu::ImageUsage::Sampled, kCompute},
            {frame.materialId, gpu::ImageUsage::Sampled, kCompute},
        });

        cmd->bindDescriptorTable(frame.clusterMarkTable, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(clusterMarkPipeline_);
        vkCmdDispatch(vkCmd, clusterUbo.gridX, clusterUbo.gridY, 1u);
        GpuProfiler::mark(vkCmd, "hybrid:cluster_mark");

        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute, VK_ACCESS_2_SHADER_READ_BIT);

        cmd->bindDescriptorTable(frame.clusterTable, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(lightClusterPipeline_);
        vkCmdDispatch(vkCmd, (clusterUbo.gridX + 3u) / 4u, (clusterUbo.gridY + 3u) / 4u, (clusterUbo.gridZ + 3u) / 4u);
        GpuProfiler::mark(vkCmd, "hybrid:light_cluster");

        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    }

    // 4. Shade G-buffer with Ray Query sun/moon shadows and clustered local shadows (with visibility cache).
    // RR keeps the soft shadow samples but needs the shaded image before temporal or spatial filtering.
    const bool runTransparentPass =
        (lightingUniforms.debugView == static_cast<uint32_t>(hybrid_core::HybridDebugView::Off));
    const bool runDenoise =
        softShadows && !frame.rayReconstruction &&
        (lightingUniforms.debugView == static_cast<uint32_t>(hybrid_core::HybridDebugView::Off) ||
         lightingUniforms.debugView == static_cast<uint32_t>(hybrid_core::HybridDebugView::SunVis) ||
         lightingUniforms.debugView == static_cast<uint32_t>(hybrid_core::HybridDebugView::LocalLight));
    const auto &finalOpaqueOrDebugTarget = runTransparentPass ? frame.opaqueRadiance : frame.outputs[Radiance];

    cmd->sync({
        {frame.depth, gpu::ImageUsage::Sampled, kCompute},
        {frame.albedoEmission, gpu::ImageUsage::Sampled, kCompute},
        {frame.normalRoughness, gpu::ImageUsage::Sampled, kCompute},
        {frame.materialId, gpu::ImageUsage::Sampled, kCompute},
        {frame.dynamicMotion, gpu::ImageUsage::Sampled, kCompute},
        {finalOpaqueOrDebugTarget, gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.rawSunVis, gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.rawLocalDirect, gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[LinearDepth], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[FirstHitDepth], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[MotionVector], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[NormalRoughness], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[DiffuseAlbedoMetallic], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[SpecularAlbedo], gpu::ImageUsage::StorageWrite, kCompute, true},
        {frame.outputs[SpecularHitDepth], gpu::ImageUsage::StorageWrite, kCompute, true},
    });

    if (hasTlas) {
        frame.lightingTable->bindAS(context.worldPrepareContext->tlas, 0, 0);
    }
    frame.lightingTable->bindBuffer(worldUniformBuf, 0, 10)
        ->bindBuffer(lastWorldUniformBuf, 0, 11)
        ->bindBuffer(skyUniformBuf, 0, 12);

    const std::array<std::shared_ptr<gpu::Buffer>, 4> geomTables{
        hasGeometryTables ? std::static_pointer_cast<gpu::Buffer>(blasOffsetsBuf)
                          : std::static_pointer_cast<gpu::Buffer>(defaultDummySsbo_),
        hasGeometryTables ? std::static_pointer_cast<gpu::Buffer>(indexAddrsBuf)
                          : std::static_pointer_cast<gpu::Buffer>(defaultDummySsbo_),
        hasGeometryTables ? std::static_pointer_cast<gpu::Buffer>(materialAddrsBuf)
                          : std::static_pointer_cast<gpu::Buffer>(defaultDummySsbo_),
        hasGeometryTables ? std::static_pointer_cast<gpu::Buffer>(positionAddrsBuf)
                          : std::static_pointer_cast<gpu::Buffer>(defaultDummySsbo_),
    };
    for (uint32_t t = 0; t < 4u; ++t) {
        if (geomTables[t] != nullptr && frame.boundGeometryTables[t] != geomTables[t]->vkBuffer()) {
            frame.lightingTable->bindBuffer(geomTables[t], 0, 15u + t);
            frame.boundGeometryTables[t] = geomTables[t]->vkBuffer();
        }
    }

    if (runDdgi) {
        ensureDdgiResources(*framework, frame);
        const uint32_t mode = (lightingUniforms.sunShadowMode << 8u) |
                              (lightingFlags & kLightingFlagTransparentSunShadows);
        const bool settingsChanged = !ddgiWasActive_ || feedbackChanged || ddgiPreviousFlags_ != mode;
        const bool skyChanged = primaryDirJumped || ddgiPreviousSky_ != skyUbo.skyType ||
                                std::abs(ddgiPreviousRain_ - skyUbo.rainGradient) > 0.1f;
        frame.ddgiReset = sceneInvalidated || settingsChanged || skyChanged;
        frame.ddgiLocalReset = frame.ddgiReset || localLightHistoryChanged || buffers->heldLightHistoryReset();
        frame.ddgiCauses = {geometryChanged, chunksGenChanged, lightChangeTriggered, !hasPrevCamera_ || cameraTeleported,
                            skyChanged, settingsChanged, frame.ddgiLocalReset && !frame.ddgiReset};
        ddgiPreviousFlags_ = mode;
        ddgiPreviousSky_ = skyUbo.skyType;
        ddgiPreviousRain_ = skyUbo.rainGradient;
        ddgiGrid_->schedule(cameraPos, frame.ddgiReset, *ddgiUpload_, frame.ddgiLocalReset, feedback);
        frame.ddgiGridBuffer->uploadToBuffer(ddgiUpload_.get());
        DdgiStats zero{};
        frame.ddgiStatsBuffer->uploadToBuffer(&zero);
        frame.ddgiStatsPending = true;

        // The atlas, indirect outputs, and fallback queue are shared across submissions. Wait for
        // previous compute/indirect readers, including the final denoising pass, before reuse.
        cmd->memoryBarrier(kCompute | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                               VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT | kCompute,
                           VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT |
                               VK_ACCESS_2_SHADER_WRITE_BIT);
        cmd->bindDescriptorTable(frame.lightingTable, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(ddgiUpdatePipeline_);
        vkCmdDispatch(vkCmd, hybrid_core::DdgiGrid::budget, 1u, 1u);
        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute, VK_ACCESS_2_SHADER_READ_BIT);
        GpuProfiler::mark(vkCmd, "hybrid:ddgi_update");
        const uint32_t halfW = (width_ + 1u) / 2u;
        const uint32_t halfH = (height_ + 1u) / 2u;
        cmd->bindComputePipeline(ddgiResolvePipeline_);
        vkCmdDispatch(vkCmd, (halfW + 7u) / 8u, (halfH + 7u) / 8u, 1u);
        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute, VK_ACCESS_2_SHADER_READ_BIT);
        GpuProfiler::mark(vkCmd, "hybrid:ddgi_resolve");
        const std::array<uint32_t, 4> fallbackHeader{0u, 1u, 1u, 0u};
        vkCmdUpdateBuffer(vkCmd, ddgiFallbackBuffer_->vkBuffer(), 0, sizeof(fallbackHeader), fallbackHeader.data());
        cmd->memoryBarrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, kCompute,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        cmd->bindComputePipeline(ddgiUpsamplePipeline_);
        vkCmdDispatch(vkCmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | kCompute,
                           VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT |
                               VK_ACCESS_2_SHADER_WRITE_BIT);
        cmd->bindComputePipeline(ddgiFallbackPipeline_);
        vkCmdDispatchIndirect(vkCmd, ddgiFallbackBuffer_->vkBuffer(), 0);
        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute, VK_ACCESS_2_SHADER_READ_BIT);
        GpuProfiler::mark(vkCmd, "hybrid:ddgi_upsample");
    }
    ddgiWasActive_ = runDdgi;

    cmd->bindDescriptorTable(frame.lightingTable, VK_PIPELINE_BIND_POINT_COMPUTE)
        ->bindComputePipeline(lightingPipeline_);
    vkCmdDispatch(vkCmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
    cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                       VK_ACCESS_2_HOST_READ_BIT);
    GpuProfiler::mark(vkCmd, "hybrid:lighting");
    if (hasTlas && !activeLocalLightsCpu_.empty() && frameMaxLocalRays > 0u) {
        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        cmd->bindComputePipeline(visCacheCommitPipeline_);
        vkCmdDispatch(vkCmd, hybrid_core::kHybridVisCacheCommitGroups, 1u, 1u);
        GpuProfiler::mark(vkCmd, "hybrid:vis_cache_commit");
        cmd->memoryBarrier(kCompute, VK_ACCESS_2_SHADER_WRITE_BIT, kCompute,
                           VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    }

    // 4b. Lightweight spatiotemporal shadow denoiser (temporal accumulation + 2-step À-Trous + final shading).
    if (runDenoise) {
        const bool hasValidPrevDenoise = (prevDenoiseFrameIndex_ >= 0) &&
                                         (prevDenoiseFrameIndex_ < static_cast<int>(frames_.size())) &&
                                         (prevDenoiseFrameIndex_ != static_cast<int>(frameIndex)) &&
                                         hasPrevCamera_;
        const bool denoiseHardReset = !hasValidPrevDenoise || sceneInvalidated || primaryDirJumped;
        const bool denoiseLocalReset =
            denoiseHardReset || localLightHistoryChanged || buffers->heldLightHistoryReset();

        HybridDenoiseUniforms denoiseUniforms{};
        denoiseUniforms.invProj = invJitteredProj;
        denoiseUniforms.invHandProj = invJitteredHandProj;
        denoiseUniforms.invRasterView = invRasterView;
        denoiseUniforms.prevInvProj = hasPrevCamera_ ? prevInvProj_ : invJitteredProj;
        denoiseUniforms.prevInvHandProj = hasPrevCamera_ ? prevInvHandProj_ : invJitteredHandProj;
        denoiseUniforms.prevInvRasterView = hasPrevCamera_ ? prevInvRasterView_ : invRasterView;
        denoiseUniforms.cameraDelta = glm::vec4(cameraDelta, 0.0f);
        denoiseUniforms.width = width_;
        denoiseUniforms.height = height_;
        denoiseUniforms.hardReset = denoiseHardReset ? 1u : 0u;
        denoiseUniforms.localReset = denoiseLocalReset ? 1u : 0u;
        denoiseUniforms.debugView = lightingUniforms.debugView;
        denoiseUniforms.lightingFlags = lightingFlags;
        denoiseUniforms.frameIndex = localLightFrameCounter_;
        denoiseUniforms.pad0 = 0u;
        denoiseUniforms.styleParams = glm::vec4(caveAmbientBrightness, waterEffectStrength, 0.0f, 0.0f);
        frame.denoiseUbo->uploadToBuffer(&denoiseUniforms);

        const int targetPrevSlot = hasValidPrevDenoise ? prevDenoiseFrameIndex_ : -1;
        if (frame.boundPrevHistorySlot != targetPrevSlot) {
            if (hasValidPrevDenoise) {
                const Frame &prevFrame = frames_[static_cast<size_t>(prevDenoiseFrameIndex_)];
                frame.shadowTemporalTable
                    ->bindSamplerImage(gbufferSampler_, prevFrame.denoiseSunPing,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 6, 0)
                    ->bindSamplerImage(gbufferSampler_, prevFrame.denoiseLocalPing,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 7, 0)
                    ->bindSamplerImage(gbufferSampler_, prevFrame.outputs[LinearDepth],
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 8, 0)
                    ->bindSamplerImage(gbufferSampler_, prevFrame.outputs[NormalRoughness],
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 9, 0)
                    ->bindSamplerImage(gbufferSampler_, prevFrame.materialId,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 10, 0);
            } else {
                frame.shadowTemporalTable
                    ->bindSamplerImage(gbufferSampler_, frame.rawSunVis, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                                       6, 0)
                    ->bindSamplerImage(gbufferSampler_, frame.rawLocalDirect, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                       0, 7, 0)
                    ->bindSamplerImage(gbufferSampler_, frame.outputs[LinearDepth],
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 8, 0)
                    ->bindSamplerImage(gbufferSampler_, frame.outputs[NormalRoughness],
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 9, 0)
                    ->bindSamplerImage(gbufferSampler_, frame.materialId, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
                                       10, 0);
            }
            frame.boundPrevHistorySlot = targetPrevSlot;
        }

        // Pass A: Temporal shadow accumulation with strict plane-distance rejection & 3x3 variance clamping.
        std::vector<gpu::ImageUse> temporalSync;
        temporalSync.reserve(13u);
        temporalSync.emplace_back(frame.rawSunVis, gpu::ImageUsage::Sampled, kCompute);
        temporalSync.emplace_back(frame.rawLocalDirect, gpu::ImageUsage::Sampled, kCompute);
        temporalSync.emplace_back(frame.outputs[LinearDepth], gpu::ImageUsage::Sampled, kCompute);
        temporalSync.emplace_back(frame.outputs[NormalRoughness], gpu::ImageUsage::Sampled, kCompute);
        temporalSync.emplace_back(frame.outputs[MotionVector], gpu::ImageUsage::Sampled, kCompute);
        temporalSync.emplace_back(frame.denoiseSunPing, gpu::ImageUsage::StorageWrite, kCompute, true);
        temporalSync.emplace_back(frame.denoiseLocalPing, gpu::ImageUsage::StorageWrite, kCompute, true);
        if (hasValidPrevDenoise) {
            const Frame &prevFrame = frames_[static_cast<size_t>(prevDenoiseFrameIndex_)];
            temporalSync.emplace_back(prevFrame.denoiseSunPing, gpu::ImageUsage::Sampled, kCompute);
            temporalSync.emplace_back(prevFrame.denoiseLocalPing, gpu::ImageUsage::Sampled, kCompute);
            temporalSync.emplace_back(prevFrame.outputs[LinearDepth], gpu::ImageUsage::Sampled, kCompute);
            temporalSync.emplace_back(prevFrame.outputs[NormalRoughness], gpu::ImageUsage::Sampled, kCompute);
            temporalSync.emplace_back(prevFrame.materialId, gpu::ImageUsage::Sampled, kCompute);
        }
        cmd->sync(temporalSync);

        const uint32_t gx = (width_ + 7u) / 8u;
        const uint32_t gy = (height_ + 7u) / 8u;

        cmd->bindDescriptorTable(frame.shadowTemporalTable, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(shadowTemporalPipeline_);
        vkCmdDispatch(vkCmd, gx, gy, 1u);

        // Pass B (Step 0): Edge-stopping 3x3 À-Trous filter (stepSize = 1, Ping -> Pong).
        cmd->sync({
            {frame.denoiseSunPing, gpu::ImageUsage::Sampled, kCompute},
            {frame.denoiseLocalPing, gpu::ImageUsage::Sampled, kCompute},
            {frame.denoiseSunPong, gpu::ImageUsage::StorageWrite, kCompute, true},
            {frame.denoiseLocalPong, gpu::ImageUsage::StorageWrite, kCompute, true},
        });

        frame.shadowAtrousStep0Table->bindBuffer(worldUniformBuf, 0, 10)->bindBuffer(skyUniformBuf, 0, 11);
        const HybridAtrousPushConstants atrousPc0{.stepSize = 1u, .isFinalPass = 0u};
        cmd->bindDescriptorTable(frame.shadowAtrousStep0Table, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(shadowAtrousPipeline_);
        vkCmdPushConstants(vkCmd, frame.shadowAtrousStep0Table->vkPipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(atrousPc0), &atrousPc0);
        vkCmdDispatch(vkCmd, gx, gy, 1u);

        // Pass B (Step 1): Edge-stopping 3x3 À-Trous filter (stepSize = 2, Pong -> final shaded output).
        if (frame.boundAtrousFinalImage != finalOpaqueOrDebugTarget->vkImage()) {
            frame.shadowAtrousStep1Table->bindImage(finalOpaqueOrDebugTarget, VK_IMAGE_LAYOUT_GENERAL, 0, 7)
                ->bindImage(finalOpaqueOrDebugTarget, VK_IMAGE_LAYOUT_GENERAL, 0, 8);
            frame.boundAtrousFinalImage = finalOpaqueOrDebugTarget->vkImage();
        }
        frame.shadowAtrousStep1Table->bindBuffer(worldUniformBuf, 0, 10)->bindBuffer(skyUniformBuf, 0, 11);

        cmd->sync({
            {frame.denoiseSunPong, gpu::ImageUsage::Sampled, kCompute},
            {frame.denoiseLocalPong, gpu::ImageUsage::Sampled, kCompute},
            {finalOpaqueOrDebugTarget, gpu::ImageUsage::StorageWrite, kCompute, true},
        });

        const HybridAtrousPushConstants atrousPc1{.stepSize = 2u, .isFinalPass = 1u};
        cmd->bindDescriptorTable(frame.shadowAtrousStep1Table, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(shadowAtrousPipeline_);
        vkCmdPushConstants(vkCmd, frame.shadowAtrousStep1Table->vkPipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0,
                           sizeof(atrousPc1), &atrousPc1);
        vkCmdDispatch(vkCmd, gx, gy, 1u);
        GpuProfiler::mark(vkCmd, "hybrid:shadow_denoise");
    }

    // 5. Forward transparent pass (water, glass, stained/tinted glass, ice, slime, honey) + depth-guarded composite.
    if (runTransparentPass) {
        cmd->sync({
            {frame.depth, gpu::ImageUsage::DepthAttachment, 0, false},
            {frame.outputs[LinearDepth], gpu::ImageUsage::Sampled, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT},
            {frame.transAccum, gpu::ImageUsage::ColorAttachment, 0, true},
            {frame.transModulate, gpu::ImageUsage::ColorAttachment, 0, true},
            {frame.transRefract, gpu::ImageUsage::ColorAttachment, 0, true},
        });

        frame.transparentTable->bindBuffer(worldUniformBuf, 0, 2)->bindBuffer(skyUniformBuf, 0, 3);

        VkClearValue clearAccum{};
        clearAccum.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
        VkClearValue clearModulate{};
        clearModulate.color = {{1.0f, 1.0f, 1.0f, static_cast<float>(INF_DISTANCE)}};
        VkClearValue clearRefract{};
        clearRefract.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
        VkClearValue dummyDepthClear{};
        dummyDepthClear.depthStencil = {0.0f, 0u};

        cmd->beginRenderPass({
            .renderPass = transparentRenderPass_,
            .framebuffer = frame.transparentFramebuffer,
            .renderAreaExtent = {width_, height_},
            .clearValues = {clearAccum, clearModulate, clearRefract, dummyDepthClear},
        });

        if (!transparentChunkCmds_.empty()) {
            cmd->bindGraphicsPipeline(transparentPipeline_)
                ->bindDescriptorTable(frame.transparentTable, VK_PIPELINE_BIND_POINT_GRAPHICS);
            const VkPipelineLayout transLayout = frame.transparentTable->vkPipelineLayout();
            for (const WindyChunkDrawCmd &draw : transparentChunkCmds_) {
                const HybridDrawPushConstants pc{
                    .indexAddr = draw.indexAddr,
                    .posAddr = draw.posAddr,
                    .matAddr = draw.matAddr,
                    .flags = draw.flags,
                    .sectionSlot = draw.sectionSlot,
                    .sectionOffsetCamRel = draw.sectionOffsetCamRel,
                };
                vkCmdPushConstants(vkCmd, transLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
                vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
            }
        }
        if (!transparentEntityCmds_.empty()) {
            cmd->bindGraphicsPipeline(transparentEntityPipeline_)
                ->bindDescriptorTable(frame.gbufferTable, VK_PIPELINE_BIND_POINT_GRAPHICS);
            for (const EntityDrawCmd &draw : transparentEntityCmds_) {
                const HybridDrawPushConstants pc{.sectionSlot = draw.drawIndex};
                vkCmdPushConstants(vkCmd, gbufferLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
                vkCmdDraw(vkCmd, draw.indexCount, 1u, 0u, 0u);
            }
        }
        cmd->endRenderPass();
        GpuProfiler::mark(vkCmd, "hybrid:transparent");

        cmd->sync({
            {frame.opaqueRadiance, gpu::ImageUsage::Sampled, kCompute},
            {frame.transAccum, gpu::ImageUsage::Sampled, kCompute},
            {frame.transModulate, gpu::ImageUsage::Sampled, kCompute},
            {frame.transRefract, gpu::ImageUsage::Sampled, kCompute},
            {frame.outputs[LinearDepth], gpu::ImageUsage::Sampled, kCompute},
            {frame.outputs[Radiance], gpu::ImageUsage::StorageWrite, kCompute, true},
            {frame.outputs[SpecularAlbedo], gpu::ImageUsage::Storage, kCompute},
        });

        frame.compositeTable->bindBuffer(skyUniformBuf, 0, 6);
        cmd->bindDescriptorTable(frame.compositeTable, VK_PIPELINE_BIND_POINT_COMPUTE)
            ->bindComputePipeline(transparentCompositePipeline_);
        vkCmdDispatch(vkCmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
        GpuProfiler::mark(vkCmd, "hybrid:composite");
    }

    prevRasterViewProj_ = unjitteredViewProj;
    prevHandRasterViewProj_ = unjitteredHandViewProj;
    prevCameraView_ = worldUbo.cameraViewMat;
    prevInvProj_ = invJitteredProj;
    prevInvHandProj_ = invJitteredHandProj;
    prevInvRasterView_ = invRasterView;
    prevCameraPos_ = cameraPos;
    prevPrimaryDir_ = currPrimaryDir;
    prevPrimaryIsMoon_ = currPrimaryIsMoon;
    prevDenoiseFrameIndex_ = runDenoise ? static_cast<int>(frameIndex) : -1;
    prevWindTime_ = worldUbo.windTime;
    prevWindStrength_ = worldUbo.windStrength;
    prevWindWeather_ = worldUbo.windWeather;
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
