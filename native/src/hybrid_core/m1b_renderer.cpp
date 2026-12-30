#include "hybrid_core/m1b_renderer.hpp"

#include "hybrid_core/metrics.hpp"
#include "hybrid_core/vulkan_doctor.hpp"

#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include <vk_mem_alloc.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace hybrid_core {

namespace {

struct GBufferPushConstants {
    glm::mat4 viewProj;
};

struct LightingUniforms {
    glm::mat4 invViewProj;
    glm::vec4 cameraPosAndNear;
    glm::vec4 sunDirAndIrradiance;
    glm::vec4 params0; // shadowBias, ambientScale, exposure, farPlane
    uint32_t flags[4]; // width, height, sunMode, reserved
};

struct GpuBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo allocInfo{};
    VkDeviceSize size = 0;
};

struct GpuImage {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
};

uint64_t alignUp(uint64_t value, uint64_t alignment) {
    if (alignment <= 1) return value;
    return (value + alignment - 1ull) & ~(alignment - 1ull);
}

bool loadSpirvFile(const std::filesystem::path &path,
                   std::vector<uint32_t> &wordsOut,
                   std::string &sha256Out,
                   std::string &errorOut) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        errorOut = "Could not open SPIR-V shader file: " + path.string();
        return false;
    }
    const std::streamsize byteSize = ifs.tellg();
    if (byteSize < 20 || (byteSize % 4) != 0) {
        errorOut = "Invalid SPIR-V byte size (" + std::to_string(byteSize) + ") in: " + path.string();
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(static_cast<size_t>(byteSize));
    if (!ifs.read(reinterpret_cast<char *>(raw.data()), byteSize)) {
        errorOut = "Failed to read SPIR-V file: " + path.string();
        return false;
    }
    uint32_t magic = 0;
    std::memcpy(&magic, raw.data(), sizeof(uint32_t));
    if (magic != 0x07230203u) {
        errorOut = "Invalid SPIR-V magic in: " + path.string();
        return false;
    }
    sha256Out = sha256Hex(raw.data(), raw.size());
    wordsOut.resize(raw.size() / 4);
    std::memcpy(wordsOut.data(), raw.data(), raw.size());
    return true;
}

bool createGpuBuffer(VmaAllocator allocator,
                     VkDeviceSize size,
                     VkBufferUsageFlags usage,
                     bool hostVisible,
                     bool randomRead,
                     GpuBuffer &out) {
    out = GpuBuffer{};
    out.size = size;
    VkBufferCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    info.size = size;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = hostVisible ? VMA_MEMORY_USAGE_AUTO : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (hostVisible) {
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                          (randomRead ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                      : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
    }
    return vmaCreateBuffer(allocator, &info, &allocInfo, &out.buffer, &out.allocation, &out.allocInfo) == VK_SUCCESS;
}

void destroyGpuBuffer(VmaAllocator allocator, GpuBuffer &buf) {
    if (buf.buffer != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, buf.buffer, buf.allocation);
    }
    buf = GpuBuffer{};
}

bool createGpuImage(VkDevice device,
                    VmaAllocator allocator,
                    uint32_t width,
                    uint32_t height,
                    VkFormat format,
                    VkImageUsageFlags usage,
                    VkImageAspectFlags aspect,
                    GpuImage &out) {
    out = GpuImage{};
    out.format = format;
    out.aspect = aspect;

    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {width, height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    if (vmaCreateImage(allocator, &info, &allocInfo, &out.image, &out.allocation, nullptr) != VK_SUCCESS) {
        return false;
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = out.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange.aspectMask = aspect;
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = 1;

    if (vkCreateImageView(device, &viewInfo, nullptr, &out.view) != VK_SUCCESS) {
        vmaDestroyImage(allocator, out.image, out.allocation);
        out = GpuImage{};
        return false;
    }
    return true;
}

void destroyGpuImage(VkDevice device, VmaAllocator allocator, GpuImage &img) {
    if (img.view != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
        vkDestroyImageView(device, img.view, nullptr);
    }
    if (img.image != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyImage(allocator, img.image, img.allocation);
    }
    img = GpuImage{};
}

VkDeviceAddress getBufferAddress(VkDevice device, VkBuffer buffer) {
    VkBufferDeviceAddressInfo info{};
    info.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
    info.buffer = buffer;
    return vkGetBufferDeviceAddress(device, &info);
}

void cmdImageBarrier(VkCommandBuffer cmd,
                     const GpuImage &img,
                     VkImageLayout oldLayout,
                     VkImageLayout newLayout,
                     VkPipelineStageFlags srcStage,
                     VkPipelineStageFlags dstStage,
                     VkAccessFlags srcAccess,
                     VkAccessFlags dstAccess) {
    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = img.image;
    barrier.subresourceRange.aspectMask = img.aspect;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = 1;

    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

nlohmann::json summarizePassSeries(const std::vector<double> &values) {
    if (values.empty()) {
        return nlohmann::json{{"minMs", 0.0}, {"p50Ms", 0.0}, {"p95Ms", 0.0}, {"maxMs", 0.0}, {"meanMs", 0.0}};
    }
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (double v : sorted) sum += v;
    const size_t n = sorted.size();
    const double p50 = (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
    const size_t p95Idx = std::min(n - 1, static_cast<size_t>(std::ceil(0.95 * static_cast<double>(n))) - 1u);
    return nlohmann::json{
        {"minMs", sorted.front()},
        {"p50Ms", p50},
        {"p95Ms", sorted[p95Idx]},
        {"maxMs", sorted.back()},
        {"meanMs", sum / static_cast<double>(n)},
    };
}

} // namespace

HybridRenderResult renderHybridM1b(const HybridRenderConfig &config) {
    HybridRenderResult result{};
    result.scene = config.scene;
    result.width = config.width;
    result.height = config.height;
    result.frames = config.frames;
    result.effectiveParams = config.params;
    result.requestedRenderer = "hybrid";
    result.activeRenderer = "none";

    if (config.width == 0 || config.height == 0 || config.width > 8192 || config.height > 8192 || config.frames == 0) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Invalid render dimensions or frame count.";
        return result;
    }

    // Step 1: Build procedural shared geometry on CPU.
    ProceduralSceneData sceneData{};
    std::string sceneErr;
    if (!buildProceduralScene(config.scene, config.params, sceneData, sceneErr)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = sceneErr;
        return result;
    }
    if (sceneData.vertices.empty() || sceneData.indices.empty() || (sceneData.indices.size() % 3) != 0) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Procedural scene produced empty or non-triangular geometry.";
        return result;
    }
    result.vertexCount = static_cast<uint32_t>(sceneData.vertices.size());
    result.triangleCount = static_cast<uint32_t>(sceneData.indices.size() / 3u);

    // Step 2: Doctor capability gate (never silently degrade).
    const DoctorReport doctor = runVulkanDoctor(config.deviceIndex);
    if (config.requireHybridCapabilities && doctor.exitCode != ExitCode::Ok) {
        result.status = "BLOCKED";
        result.exitCode = doctor.exitCode;
        result.fallbackReason = doctor.blockedReason;
        result.errorMessage = doctor.blockedReason;
        return result;
    }
    if (doctor.selectedDeviceIndex < 0 ||
        static_cast<size_t>(doctor.selectedDeviceIndex) >= doctor.devices.size()) {
        result.status = "BLOCKED";
        result.exitCode = ExitCode::BlockedCapability;
        result.fallbackReason = "No suitable Vulkan physical device selected.";
        result.errorMessage = result.fallbackReason;
        return result;
    }
    result.hasSelectedDevice = true;
    result.selectedDevice = doctor.devices[static_cast<size_t>(doctor.selectedDeviceIndex)];

    // Step 3: Load M1b SPIR-V shaders.
    const std::filesystem::path shaderDir(config.shaderDir);
    std::vector<uint32_t> gbufVertSpv, gbufFragSpv, shadowCompSpv;
    std::string spvErr;
    if (!loadSpirvFile(shaderDir / "m1b_gbuffer_vert.spv", gbufVertSpv, result.gbufferVertSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "m1b_gbuffer_frag.spv", gbufFragSpv, result.gbufferFragSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "m1b_sun_shadow_comp.spv", shadowCompSpv, result.sunShadowCompSha256, spvErr)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::ShaderOrInterfaceMismatch;
        result.errorMessage = spvErr;
        return result;
    }

    // Step 4: Initialize Vulkan instance + device + VMA.
    if (volkInitialize() != VK_SUCCESS) {
        result.status = "BLOCKED";
        result.exitCode = ExitCode::BlockedCapability;
        result.fallbackReason = "volkInitialize() failed.";
        result.errorMessage = result.fallbackReason;
        return result;
    }

    uint32_t loaderApiVersion = VK_API_VERSION_1_2;
    if (vkEnumerateInstanceVersion != nullptr) {
        vkEnumerateInstanceVersion(&loaderApiVersion);
    }
    const uint32_t instanceApi = std::min(loaderApiVersion, VK_API_VERSION_1_4);

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Radiante RenderLab M1b";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 2, 0);
    appInfo.pEngineName = "hybrid_core";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 2, 0);
    appInfo.apiVersion = instanceApi;

    VkInstanceCreateInfo instInfo{};
    instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;

    GpuBuffer vertexBuf{}, indexBuf{}, instanceBuf{}, uboBuf{}, rayStatsBuf{};
    GpuBuffer blasBuf{}, blasScratchBuf{}, tlasBuf{}, tlasScratchBuf{};
    GpuBuffer stagingFinal{}, stagingAlbedo{}, stagingNormal{}, stagingSunVis{}, stagingDepthPrev{}, stagingDepthF32{}, stagingMatId{};
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
    VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;

    GpuImage depthImg{}, albedoImg{}, normalRoughImg{}, matIdImg{};
    GpuImage finalImg{}, sunVisImg{}, normalPrevImg{}, depthPrevImg{};

    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkRenderPass gbufferRenderPass = VK_NULL_HANDLE;
    VkFramebuffer gbufferFramebuffer = VK_NULL_HANDLE;
    VkShaderModule gbufVertMod = VK_NULL_HANDLE;
    VkShaderModule gbufFragMod = VK_NULL_HANDLE;
    VkShaderModule shadowCompMod = VK_NULL_HANDLE;
    VkPipelineLayout gbufPipeLayout = VK_NULL_HANDLE;
    VkPipeline gbufPipeline = VK_NULL_HANDLE;
    VkDescriptorSetLayout compDescLayout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet compDescSet = VK_NULL_HANDLE;
    VkPipelineLayout compPipeLayout = VK_NULL_HANDLE;
    VkPipeline compPipeline = VK_NULL_HANDLE;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkQueryPool queryPool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    auto cleanup = [&]() {
        if (device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
        }
        if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
        if (queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(device, queryPool, nullptr);
        if (commandPool != VK_NULL_HANDLE) vkDestroyCommandPool(device, commandPool, nullptr);
        if (compPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, compPipeline, nullptr);
        if (compPipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, compPipeLayout, nullptr);
        if (descPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descPool, nullptr);
        if (compDescLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, compDescLayout, nullptr);
        if (gbufPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, gbufPipeline, nullptr);
        if (gbufPipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, gbufPipeLayout, nullptr);
        if (shadowCompMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, shadowCompMod, nullptr);
        if (gbufFragMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, gbufFragMod, nullptr);
        if (gbufVertMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, gbufVertMod, nullptr);
        if (gbufferFramebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device, gbufferFramebuffer, nullptr);
        if (gbufferRenderPass != VK_NULL_HANDLE) vkDestroyRenderPass(device, gbufferRenderPass, nullptr);
        if (nearestSampler != VK_NULL_HANDLE) vkDestroySampler(device, nearestSampler, nullptr);

        if (tlas != VK_NULL_HANDLE && vkDestroyAccelerationStructureKHR != nullptr) {
            vkDestroyAccelerationStructureKHR(device, tlas, nullptr);
        }
        if (blas != VK_NULL_HANDLE && vkDestroyAccelerationStructureKHR != nullptr) {
            vkDestroyAccelerationStructureKHR(device, blas, nullptr);
        }

        destroyGpuImage(device, allocator, depthPrevImg);
        destroyGpuImage(device, allocator, normalPrevImg);
        destroyGpuImage(device, allocator, sunVisImg);
        destroyGpuImage(device, allocator, finalImg);
        destroyGpuImage(device, allocator, matIdImg);
        destroyGpuImage(device, allocator, normalRoughImg);
        destroyGpuImage(device, allocator, albedoImg);
        destroyGpuImage(device, allocator, depthImg);

        destroyGpuBuffer(allocator, stagingMatId);
        destroyGpuBuffer(allocator, stagingDepthF32);
        destroyGpuBuffer(allocator, stagingDepthPrev);
        destroyGpuBuffer(allocator, stagingSunVis);
        destroyGpuBuffer(allocator, stagingNormal);
        destroyGpuBuffer(allocator, stagingAlbedo);
        destroyGpuBuffer(allocator, stagingFinal);
        destroyGpuBuffer(allocator, tlasScratchBuf);
        destroyGpuBuffer(allocator, tlasBuf);
        destroyGpuBuffer(allocator, blasScratchBuf);
        destroyGpuBuffer(allocator, blasBuf);
        destroyGpuBuffer(allocator, rayStatsBuf);
        destroyGpuBuffer(allocator, uboBuf);
        destroyGpuBuffer(allocator, instanceBuf);
        destroyGpuBuffer(allocator, indexBuf);
        destroyGpuBuffer(allocator, vertexBuf);

        if (allocator != VK_NULL_HANDLE) vmaDestroyAllocator(allocator);
        if (device != VK_NULL_HANDLE) vkDestroyDevice(device, nullptr);
        if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
    };

    auto fail = [&](ExitCode code, const std::string &msg) -> HybridRenderResult {
        cleanup();
        result.status = (code == ExitCode::BlockedCapability) ? "BLOCKED" : "ERROR";
        result.exitCode = code;
        result.errorMessage = msg;
        if (code == ExitCode::BlockedCapability) {
            result.fallbackReason = msg;
        }
        return result;
    };

    if (vkCreateInstance(&instInfo, nullptr, &instance) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateInstance failed.");
    }
    volkLoadInstance(instance);

    uint32_t physCount = 0;
    if (vkEnumeratePhysicalDevices(instance, &physCount, nullptr) != VK_SUCCESS ||
        static_cast<uint32_t>(doctor.selectedDeviceIndex) >= physCount) {
        return fail(ExitCode::DeviceOrInternalError, "Selected physical device disappeared.");
    }
    std::vector<VkPhysicalDevice> physDevices(physCount);
    vkEnumeratePhysicalDevices(instance, &physCount, physDevices.data());
    VkPhysicalDevice phys = physDevices[static_cast<size_t>(doctor.selectedDeviceIndex)];

    // Query AS scratch offset alignment requirement.
    VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{};
    asProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props2{};
    props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props2.pNext = &asProps;
    vkGetPhysicalDeviceProperties2(phys, &props2);
    const uint64_t scratchAlignment =
        std::max<uint64_t>(256ull, asProps.minAccelerationStructureScratchOffsetAlignment);

    const uint32_t queueFamilyIndex = static_cast<uint32_t>(result.selectedDevice.selectedQueueFamilyIndex);
    uint32_t timestampValidBits = 0;
    for (const auto &qf : result.selectedDevice.queueFamilies) {
        if (qf.index == queueFamilyIndex) {
            timestampValidBits = qf.timestampValidBits;
            break;
        }
    }

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = queueFamilyIndex;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &queuePriority;

    std::vector<const char *> enabledExtensions = {
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
    };

    VkPhysicalDeviceVulkan12Features vk12Features{};
    vk12Features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    vk12Features.bufferDeviceAddress = VK_TRUE;
    vk12Features.timelineSemaphore = VK_TRUE;

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{};
    asFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
    asFeatures.accelerationStructure = VK_TRUE;

    VkPhysicalDeviceRayQueryFeaturesKHR rqFeatures{};
    rqFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
    rqFeatures.rayQuery = VK_TRUE;

    vk12Features.pNext = &asFeatures;
    asFeatures.pNext = &rqFeatures;

    VkDeviceCreateInfo devInfo{};
    devInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    devInfo.pNext = &vk12Features;
    devInfo.queueCreateInfoCount = 1;
    devInfo.pQueueCreateInfos = &queueInfo;
    devInfo.enabledExtensionCount = static_cast<uint32_t>(enabledExtensions.size());
    devInfo.ppEnabledExtensionNames = enabledExtensions.data();

    const VkResult devRes = vkCreateDevice(phys, &devInfo, nullptr, &device);
    if (devRes != VK_SUCCESS) {
        return fail(ExitCode::BlockedCapability,
                    "vkCreateDevice failed enabling Hybrid features, VkResult=" + std::to_string(static_cast<int>(devRes)));
    }
    volkLoadDevice(device);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, queueFamilyIndex, 0, &queue);

    VmaAllocatorCreateInfo vmaInfo{};
    vmaInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    vmaInfo.vulkanApiVersion = std::min(instanceApi, result.selectedDevice.apiVersionRaw);
    vmaInfo.physicalDevice = phys;
    vmaInfo.device = device;
    vmaInfo.instance = instance;
    VmaVulkanFunctions vmaFuncs{};
    if (vmaImportVulkanFunctionsFromVolk(&vmaInfo, &vmaFuncs) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vmaImportVulkanFunctionsFromVolk failed.");
    }
    vmaInfo.pVulkanFunctions = &vmaFuncs;
    if (vmaCreateAllocator(&vmaInfo, &allocator) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vmaCreateAllocator failed.");
    }

    // Step 5: Upload shared vertex & index buffers (bound BOTH to raster vertex input AND BLAS!).
    const VkDeviceSize vbSize = sceneData.vertices.size() * sizeof(HybridVertex);
    const VkDeviceSize ibSize = sceneData.indices.size() * sizeof(uint32_t);
    const VkBufferUsageFlags sharedVbUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    const VkBufferUsageFlags sharedIbUsage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

    if (!createGpuBuffer(allocator, vbSize, sharedVbUsage, true, false, vertexBuf) ||
        !createGpuBuffer(allocator, ibSize, sharedIbUsage, true, false, indexBuf)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to create shared vertex/index buffers.");
    }
    std::memcpy(vertexBuf.allocInfo.pMappedData, sceneData.vertices.data(), static_cast<size_t>(vbSize));
    std::memcpy(indexBuf.allocInfo.pMappedData, sceneData.indices.data(), static_cast<size_t>(ibSize));
    vmaFlushAllocation(allocator, vertexBuf.allocation, 0, vbSize);
    vmaFlushAllocation(allocator, indexBuf.allocation, 0, ibSize);

    const VkDeviceAddress vertexBufAddr = getBufferAddress(device, vertexBuf.buffer);
    const VkDeviceAddress indexBufAddr = getBufferAddress(device, indexBuf.buffer);

    // Step 6: Prepare BLAS & TLAS over the EXACT same vertex/index buffers.
    VkAccelerationStructureGeometryTrianglesDataKHR triData{};
    triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    triData.vertexData.deviceAddress = vertexBufAddr;
    triData.vertexStride = sizeof(HybridVertex);
    triData.maxVertex = static_cast<uint32_t>(sceneData.vertices.size() - 1u);
    triData.indexType = VK_INDEX_TYPE_UINT32;
    triData.indexData.deviceAddress = indexBufAddr;

    VkAccelerationStructureGeometryKHR blasGeom{};
    blasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    blasGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    blasGeom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    blasGeom.geometry.triangles = triData;

    VkAccelerationStructureBuildGeometryInfoKHR blasBuildInfo{};
    blasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    blasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    blasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blasBuildInfo.geometryCount = 1;
    blasBuildInfo.pGeometries = &blasGeom;

    const uint32_t primitiveCount = result.triangleCount;
    VkAccelerationStructureBuildSizesInfoKHR blasSizeInfo{};
    blasSizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    vkGetAccelerationStructureBuildSizesKHR(device,
                                            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &blasBuildInfo,
                                            &primitiveCount,
                                            &blasSizeInfo);

    if (!createGpuBuffer(allocator,
                         blasSizeInfo.accelerationStructureSize,
                         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                         false,
                         false,
                         blasBuf) ||
        !createGpuBuffer(allocator,
                         blasSizeInfo.buildScratchSize + scratchAlignment,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                         false,
                         false,
                         blasScratchBuf)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to allocate BLAS buffers.");
    }

    VkAccelerationStructureCreateInfoKHR blasCreateInfo{};
    blasCreateInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    blasCreateInfo.buffer = blasBuf.buffer;
    blasCreateInfo.size = blasSizeInfo.accelerationStructureSize;
    blasCreateInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (vkCreateAccelerationStructureKHR(device, &blasCreateInfo, nullptr, &blas) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateAccelerationStructureKHR failed for BLAS.");
    }

    VkAccelerationStructureDeviceAddressInfoKHR blasAddrInfo{};
    blasAddrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    blasAddrInfo.accelerationStructure = blas;
    const VkDeviceAddress blasDeviceAddr = vkGetAccelerationStructureDeviceAddressKHR(device, &blasAddrInfo);

    VkAccelerationStructureInstanceKHR tlasInstance{};
    tlasInstance.transform.matrix[0][0] = 1.0f;
    tlasInstance.transform.matrix[1][1] = 1.0f;
    tlasInstance.transform.matrix[2][2] = 1.0f;
    tlasInstance.instanceCustomIndex = 0;
    tlasInstance.mask = 0xFFu;
    tlasInstance.instanceShaderBindingTableRecordOffset = 0;
    tlasInstance.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    tlasInstance.accelerationStructureReference = blasDeviceAddr;

    if (!createGpuBuffer(allocator,
                         sizeof(VkAccelerationStructureInstanceKHR),
                         VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                         true,
                         false,
                         instanceBuf)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to allocate TLAS instance buffer.");
    }
    std::memcpy(instanceBuf.allocInfo.pMappedData, &tlasInstance, sizeof(tlasInstance));
    vmaFlushAllocation(allocator, instanceBuf.allocation, 0, sizeof(tlasInstance));
    const VkDeviceAddress instanceBufAddr = getBufferAddress(device, instanceBuf.buffer);

    VkAccelerationStructureGeometryInstancesDataKHR instData{};
    instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = instanceBufAddr;

    VkAccelerationStructureGeometryKHR tlasGeom{};
    tlasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    tlasGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBuildInfo{};
    tlasBuildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    tlasBuildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasBuildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlasBuildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBuildInfo.geometryCount = 1;
    tlasBuildInfo.pGeometries = &tlasGeom;

    const uint32_t instanceCount = 1u;
    VkAccelerationStructureBuildSizesInfoKHR tlasSizeInfo{};
    tlasSizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    vkGetAccelerationStructureBuildSizesKHR(device,
                                            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &tlasBuildInfo,
                                            &instanceCount,
                                            &tlasSizeInfo);

    if (!createGpuBuffer(allocator,
                         tlasSizeInfo.accelerationStructureSize,
                         VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                         false,
                         false,
                         tlasBuf) ||
        !createGpuBuffer(allocator,
                         tlasSizeInfo.buildScratchSize + scratchAlignment,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                         false,
                         false,
                         tlasScratchBuf)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to allocate TLAS buffers.");
    }

    VkAccelerationStructureCreateInfoKHR tlasCreateInfo{};
    tlasCreateInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    tlasCreateInfo.buffer = tlasBuf.buffer;
    tlasCreateInfo.size = tlasSizeInfo.accelerationStructureSize;
    tlasCreateInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    if (vkCreateAccelerationStructureKHR(device, &tlasCreateInfo, nullptr, &tlas) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateAccelerationStructureKHR failed for TLAS.");
    }

    blasBuildInfo.dstAccelerationStructure = blas;
    blasBuildInfo.scratchData.deviceAddress =
        alignUp(getBufferAddress(device, blasScratchBuf.buffer), scratchAlignment);
    tlasBuildInfo.dstAccelerationStructure = tlas;
    tlasBuildInfo.scratchData.deviceAddress =
        alignUp(getBufferAddress(device, tlasScratchBuf.buffer), scratchAlignment);

    // Step 7: Create G-buffer & compute output images + staging readback buffers.
    const VkImageUsageFlags gbufColorUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags gbufDepthUsage =
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags storageOutUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    if (!createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_D32_SFLOAT, gbufDepthUsage, VK_IMAGE_ASPECT_DEPTH_BIT, depthImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R8G8B8A8_UNORM, gbufColorUsage, VK_IMAGE_ASPECT_COLOR_BIT, albedoImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, normalRoughImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R32_UINT, gbufColorUsage, VK_IMAGE_ASPECT_COLOR_BIT, matIdImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, finalImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, sunVisImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, normalPrevImg) ||
        !createGpuImage(device, allocator, config.width, config.height, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, depthPrevImg)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to create M1b G-buffer or compute output images.");
    }

    const VkDeviceSize pixelCount = static_cast<VkDeviceSize>(config.width) * static_cast<VkDeviceSize>(config.height);
    const VkDeviceSize rgbaBytes = pixelCount * 4ull;
    const VkDeviceSize scalar4Bytes = pixelCount * 4ull;
    if (!createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingFinal) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingAlbedo) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingNormal) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingSunVis) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingDepthPrev) ||
        !createGpuBuffer(allocator, scalar4Bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingDepthF32) ||
        !createGpuBuffer(allocator, scalar4Bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingMatId) ||
        !createGpuBuffer(allocator, sizeof(LightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, uboBuf) ||
        !createGpuBuffer(allocator, sizeof(HybridRayCounts), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, rayStatsBuf)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to create staging/uniform/stats buffers.");
    }

    // Upload camera & lighting uniforms.
    const HybridCameraMatrices camMats = buildCameraMatrices(sceneData.camera, config.width, config.height);
    const glm::vec3 sunDir = sunDirectionFromAngles(config.params.sunAzimuthDeg, config.params.sunElevationDeg);
    LightingUniforms ubo{};
    ubo.invViewProj = camMats.invViewProj;
    ubo.cameraPosAndNear = glm::vec4(sceneData.camera.eye, sceneData.camera.nearPlane);
    ubo.sunDirAndIrradiance = glm::vec4(sunDir, config.params.sunIrradiance);
    ubo.params0 = glm::vec4(config.params.sunBias,
                            config.params.ambientScale,
                            config.params.exposure,
                            sceneData.camera.farPlane);
    ubo.flags[0] = config.width;
    ubo.flags[1] = config.height;
    ubo.flags[2] = (config.params.sunMode == "ray_query") ? 1u : 0u;
    ubo.flags[3] = 0u;
    std::memcpy(uboBuf.allocInfo.pMappedData, &ubo, sizeof(ubo));
    vmaFlushAllocation(allocator, uboBuf.allocation, 0, sizeof(ubo));

    // Step 8: Sampler, G-buffer RenderPass & Framebuffer.
    VkSamplerCreateInfo sampInfo{};
    sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampInfo.magFilter = VK_FILTER_NEAREST;
    sampInfo.minFilter = VK_FILTER_NEAREST;
    sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(device, &sampInfo, nullptr, &nearestSampler) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateSampler failed.");
    }

    VkAttachmentDescription attachments[4]{};
    // 0: albedo
    attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // 1: normalRoughness
    attachments[1] = attachments[0];
    attachments[1].format = VK_FORMAT_R16G16B16A16_SFLOAT;
    // 2: materialId
    attachments[2] = attachments[0];
    attachments[2].format = VK_FORMAT_R32_UINT;
    // 3: depth
    attachments[3] = attachments[0];
    attachments[3].format = VK_FORMAT_D32_SFLOAT;

    VkAttachmentReference colorRefs[3] = {
        {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
    };
    VkAttachmentReference depthRef{3, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 3;
    subpass.pColorAttachments = colorRefs;
    subpass.pDepthStencilAttachment = &depthRef;

    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = 0;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 4;
    rpInfo.pAttachments = attachments;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 2;
    rpInfo.pDependencies = deps;
    if (vkCreateRenderPass(device, &rpInfo, nullptr, &gbufferRenderPass) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateRenderPass failed for G-buffer.");
    }

    VkImageView fbViews[4] = {albedoImg.view, normalRoughImg.view, matIdImg.view, depthImg.view};
    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = gbufferRenderPass;
    fbInfo.attachmentCount = 4;
    fbInfo.pAttachments = fbViews;
    fbInfo.width = config.width;
    fbInfo.height = config.height;
    fbInfo.layers = 1;
    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &gbufferFramebuffer) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateFramebuffer failed for G-buffer.");
    }

    // Step 9: Shader modules & G-buffer graphics pipeline.
    auto makeShaderMod = [&](const std::vector<uint32_t> &spv, VkShaderModule &mod) -> bool {
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = spv.size() * sizeof(uint32_t);
        ci.pCode = spv.data();
        return vkCreateShaderModule(device, &ci, nullptr, &mod) == VK_SUCCESS;
    };
    if (!makeShaderMod(gbufVertSpv, gbufVertMod) ||
        !makeShaderMod(gbufFragSpv, gbufFragMod) ||
        !makeShaderMod(shadowCompSpv, shadowCompMod)) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateShaderModule failed for M1b shaders.");
    }

    VkPushConstantRange gbufPushRange{};
    gbufPushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    gbufPushRange.offset = 0;
    gbufPushRange.size = sizeof(GBufferPushConstants);

    VkPipelineLayoutCreateInfo gbufPlInfo{};
    gbufPlInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    gbufPlInfo.pushConstantRangeCount = 1;
    gbufPlInfo.pPushConstantRanges = &gbufPushRange;
    if (vkCreatePipelineLayout(device, &gbufPlInfo, nullptr, &gbufPipeLayout) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed for G-buffer.");
    }

    VkVertexInputBindingDescription vBind{};
    vBind.binding = 0;
    vBind.stride = sizeof(HybridVertex);
    vBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription vAttrs[6]{};
    vAttrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(HybridVertex, position))};
    vAttrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(HybridVertex, normal))};
    vAttrs[2] = {2, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(HybridVertex, baseColor))};
    vAttrs[3] = {3, 0, VK_FORMAT_R32_SFLOAT, static_cast<uint32_t>(offsetof(HybridVertex, roughness))};
    vAttrs[4] = {4, 0, VK_FORMAT_R32_UINT, static_cast<uint32_t>(offsetof(HybridVertex, materialId))};
    vAttrs[5] = {5, 0, VK_FORMAT_R32_UINT, static_cast<uint32_t>(offsetof(HybridVertex, flags))};

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInput.vertexBindingDescriptionCount = 1;
    vertexInput.pVertexBindingDescriptions = &vBind;
    vertexInput.vertexAttributeDescriptionCount = 6;
    vertexInput.pVertexAttributeDescriptions = vAttrs;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkViewport viewport{0.0f, 0.0f, static_cast<float>(config.width), static_cast<float>(config.height), 0.0f, 1.0f};
    VkRect2D scissor{{0, 0}, {config.width, config.height}};
    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;

    VkPipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_BACK_BIT;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE; // Outward CCW world faces remain CCW in Vulkan FB after proj[1][1] *= -1.0f
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo depthStencil{};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;

    VkPipelineColorBlendAttachmentState blendAttachments[3]{};
    for (int i = 0; i < 3; ++i) {
        blendAttachments[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                             VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        blendAttachments[i].blendEnable = VK_FALSE;
    }
    VkPipelineColorBlendStateCreateInfo colorBlend{};
    colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlend.attachmentCount = 3;
    colorBlend.pAttachments = blendAttachments;

    VkPipelineShaderStageCreateInfo gbufStages[2]{};
    gbufStages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    gbufStages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    gbufStages[0].module = gbufVertMod;
    gbufStages[0].pName = "main";
    gbufStages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    gbufStages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    gbufStages[1].module = gbufFragMod;
    gbufStages[1].pName = "main";

    VkGraphicsPipelineCreateInfo gbufPipeInfo{};
    gbufPipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gbufPipeInfo.stageCount = 2;
    gbufPipeInfo.pStages = gbufStages;
    gbufPipeInfo.pVertexInputState = &vertexInput;
    gbufPipeInfo.pInputAssemblyState = &inputAssembly;
    gbufPipeInfo.pViewportState = &viewportState;
    gbufPipeInfo.pRasterizationState = &rasterizer;
    gbufPipeInfo.pMultisampleState = &multisample;
    gbufPipeInfo.pDepthStencilState = &depthStencil;
    gbufPipeInfo.pColorBlendState = &colorBlend;
    gbufPipeInfo.layout = gbufPipeLayout;
    gbufPipeInfo.renderPass = gbufferRenderPass;
    gbufPipeInfo.subpass = 0;
    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gbufPipeInfo, nullptr, &gbufPipeline) != VK_SUCCESS) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateGraphicsPipelines failed for G-buffer.");
    }

    // Step 10: Compute descriptors & Ray Query sun shadow pipeline.
    VkDescriptorSetLayoutBinding bindings[11]{};
    bindings[0] = {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[3] = {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[4] = {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[5] = {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[6] = {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[7] = {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[8] = {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[9] = {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    bindings[10] = {10, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

    VkDescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 11;
    dslInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(device, &dslInfo, nullptr, &compDescLayout) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorSetLayout failed.");
    }

    VkDescriptorPoolSize poolSizes[5] = {
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo dpInfo{};
    dpInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpInfo.maxSets = 1;
    dpInfo.poolSizeCount = 5;
    dpInfo.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(device, &dpInfo, nullptr, &descPool) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorPool failed.");
    }

    VkDescriptorSetAllocateInfo dsAlloc{};
    dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsAlloc.descriptorPool = descPool;
    dsAlloc.descriptorSetCount = 1;
    dsAlloc.pSetLayouts = &compDescLayout;
    if (vkAllocateDescriptorSets(device, &dsAlloc, &compDescSet) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkAllocateDescriptorSets failed.");
    }

    VkWriteDescriptorSetAccelerationStructureKHR asWrite{};
    asWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
    asWrite.accelerationStructureCount = 1;
    asWrite.pAccelerationStructures = &tlas;

    VkDescriptorImageInfo sampledInfos[4] = {
        {nearestSampler, depthImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {nearestSampler, albedoImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {nearestSampler, normalRoughImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {nearestSampler, matIdImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    VkDescriptorImageInfo storageInfos[4] = {
        {VK_NULL_HANDLE, finalImg.view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, sunVisImg.view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, normalPrevImg.view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, depthPrevImg.view, VK_IMAGE_LAYOUT_GENERAL},
    };
    VkDescriptorBufferInfo statsBufInfo{rayStatsBuf.buffer, 0, sizeof(HybridRayCounts)};
    VkDescriptorBufferInfo uboBufInfo{uboBuf.buffer, 0, sizeof(LightingUniforms)};

    VkWriteDescriptorSet writes[11]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].pNext = &asWrite;
    writes[0].dstSet = compDescSet;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

    for (int i = 0; i < 4; ++i) {
        writes[1 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1 + i].dstSet = compDescSet;
        writes[1 + i].dstBinding = static_cast<uint32_t>(1 + i);
        writes[1 + i].descriptorCount = 1;
        writes[1 + i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[1 + i].pImageInfo = &sampledInfos[i];
    }
    for (int i = 0; i < 4; ++i) {
        writes[5 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[5 + i].dstSet = compDescSet;
        writes[5 + i].dstBinding = static_cast<uint32_t>(5 + i);
        writes[5 + i].descriptorCount = 1;
        writes[5 + i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        writes[5 + i].pImageInfo = &storageInfos[i];
    }
    writes[9].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[9].dstSet = compDescSet;
    writes[9].dstBinding = 9;
    writes[9].descriptorCount = 1;
    writes[9].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[9].pBufferInfo = &statsBufInfo;

    writes[10].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[10].dstSet = compDescSet;
    writes[10].dstBinding = 10;
    writes[10].descriptorCount = 1;
    writes[10].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[10].pBufferInfo = &uboBufInfo;

    vkUpdateDescriptorSets(device, 11, writes, 0, nullptr);

    VkPipelineLayoutCreateInfo compPlInfo{};
    compPlInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    compPlInfo.setLayoutCount = 1;
    compPlInfo.pSetLayouts = &compDescLayout;
    if (vkCreatePipelineLayout(device, &compPlInfo, nullptr, &compPipeLayout) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed for compute.");
    }

    VkComputePipelineCreateInfo compPipeInfo{};
    compPipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    compPipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    compPipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    compPipeInfo.stage.module = shadowCompMod;
    compPipeInfo.stage.pName = "main";
    compPipeInfo.layout = compPipeLayout;
    if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &compPipeline) != VK_SUCCESS) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateComputePipelines failed for m1b_sun_shadow.");
    }

    // Step 11: Command pool, query pool (6 timestamps), fence.
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamilyIndex;
    if (vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateCommandPool failed.");
    }

    VkCommandBufferAllocateInfo cmdAlloc{};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = commandPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &cmdAlloc, &commandBuffer) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkAllocateCommandBuffers failed.");
    }

    VkQueryPoolCreateInfo qpInfo{};
    qpInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpInfo.queryCount = 6;
    if (vkCreateQueryPool(device, &qpInfo, nullptr, &queryPool) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateQueryPool failed.");
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateFence failed.");
    }

    // Step 12: Execute frames (AS build -> G-buffer raster -> Ray Query sun shadow -> readback on last frame).
    result.timings.reserve(config.frames);
    for (uint32_t frameIdx = 0; frameIdx < config.frames; ++frameIdx) {
        const bool isLastFrame = (frameIdx + 1u == config.frames);
        const auto cpuStart = std::chrono::steady_clock::now();

        vkResetFences(device, 1, &fence);
        vkResetCommandBuffer(commandBuffer, 0);

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(commandBuffer, &beginInfo) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkBeginCommandBuffer failed.");
        }

        vkCmdResetQueryPool(commandBuffer, queryPool, 0, 6);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool, 0);

        // Pass 1: Build BLAS + TLAS from the shared vertex & index buffers.
        VkAccelerationStructureBuildRangeInfoKHR blasRange{};
        blasRange.primitiveCount = primitiveCount;
        const VkAccelerationStructureBuildRangeInfoKHR *pBlasRange = &blasRange;
        vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &blasBuildInfo, &pBlasRange);

        VkMemoryBarrier blasToTlas{};
        blasToTlas.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        blasToTlas.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        blasToTlas.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             0, 1, &blasToTlas, 0, nullptr, 0, nullptr);

        VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
        tlasRange.primitiveCount = 1;
        const VkAccelerationStructureBuildRangeInfoKHR *pTlasRange = &tlasRange;
        vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &tlasBuildInfo, &pTlasRange);

        VkMemoryBarrier asToComp{};
        asToComp.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        asToComp.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        asToComp.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &asToComp, 0, nullptr, 0, nullptr);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, queryPool, 1);

        // Pass 2: Raster Primary Visibility -> G-buffer (same vertex/index buffers!).
        VkClearValue clearValues[4]{};
        clearValues[0].color.float32[0] = 0.0f;
        clearValues[0].color.float32[1] = 0.0f;
        clearValues[0].color.float32[2] = 0.0f;
        clearValues[0].color.float32[3] = 0.0f;
        clearValues[1].color.float32[0] = 0.0f;
        clearValues[1].color.float32[1] = 0.0f;
        clearValues[1].color.float32[2] = 0.0f;
        clearValues[1].color.float32[3] = 0.0f;
        clearValues[2].color.uint32[0] = 0u;
        clearValues[3].depthStencil.depth = 0.0f;
        clearValues[3].depthStencil.stencil = 0u;

        VkRenderPassBeginInfo rpBegin{};
        rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpBegin.renderPass = gbufferRenderPass;
        rpBegin.framebuffer = gbufferFramebuffer;
        rpBegin.renderArea = {{0, 0}, {config.width, config.height}};
        rpBegin.clearValueCount = 4;
        rpBegin.pClearValues = clearValues;

        vkCmdBeginRenderPass(commandBuffer, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufPipeline);
        const VkDeviceSize vbOffset = 0;
        vkCmdBindVertexBuffers(commandBuffer, 0, 1, &vertexBuf.buffer, &vbOffset);
        vkCmdBindIndexBuffer(commandBuffer, indexBuf.buffer, 0, VK_INDEX_TYPE_UINT32);

        const GBufferPushConstants gpc{camMats.viewProj};
        vkCmdPushConstants(commandBuffer, gbufPipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(gpc), &gpc);
        vkCmdDrawIndexed(commandBuffer, static_cast<uint32_t>(sceneData.indices.size()), 1, 0, 0, 0);
        vkCmdEndRenderPass(commandBuffer);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, queryPool, 2);

        // Pass 3: Reset atomic ray counters & run Compute Lighting + Hardware rayQueryEXT Sun Shadow.
        vkCmdFillBuffer(commandBuffer, rayStatsBuf.buffer, 0, sizeof(HybridRayCounts), 0u);
        VkBufferMemoryBarrier statsResetBarrier{};
        statsResetBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        statsResetBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        statsResetBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        statsResetBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        statsResetBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        statsResetBarrier.buffer = rayStatsBuf.buffer;
        statsResetBarrier.offset = 0;
        statsResetBarrier.size = sizeof(HybridRayCounts);
        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 1, &statsResetBarrier, 0, nullptr);

        cmdImageBarrier(commandBuffer, finalImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, VK_ACCESS_SHADER_WRITE_BIT);
        cmdImageBarrier(commandBuffer, sunVisImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, VK_ACCESS_SHADER_WRITE_BIT);
        cmdImageBarrier(commandBuffer, normalPrevImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, VK_ACCESS_SHADER_WRITE_BIT);
        cmdImageBarrier(commandBuffer, depthPrevImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                        0, VK_ACCESS_SHADER_WRITE_BIT);

        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, compPipeline);
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, compPipeLayout, 0, 1, &compDescSet, 0, nullptr);
        const uint32_t groupsX = (config.width + 7u) / 8u;
        const uint32_t groupsY = (config.height + 7u) / 8u;
        vkCmdDispatch(commandBuffer, groupsX, groupsY, 1);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool, 3);

        // Pass 4: Readback on final frame (or barrier stats for host read).
        if (isLastFrame) {
            auto copyImgToStaging = [&](const GpuImage &img, VkImageLayout curLayout, const GpuBuffer &dst) {
                cmdImageBarrier(commandBuffer, img, curLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                (curLayout == VK_IMAGE_LAYOUT_GENERAL) ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT,
                                VK_ACCESS_TRANSFER_READ_BIT);
                VkBufferImageCopy region{};
                region.imageSubresource.aspectMask = img.aspect;
                region.imageSubresource.mipLevel = 0;
                region.imageSubresource.baseArrayLayer = 0;
                region.imageSubresource.layerCount = 1;
                region.imageExtent = {config.width, config.height, 1};
                vkCmdCopyImageToBuffer(commandBuffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.buffer, 1, &region);
            };

            copyImgToStaging(finalImg, VK_IMAGE_LAYOUT_GENERAL, stagingFinal);
            copyImgToStaging(sunVisImg, VK_IMAGE_LAYOUT_GENERAL, stagingSunVis);
            copyImgToStaging(normalPrevImg, VK_IMAGE_LAYOUT_GENERAL, stagingNormal);
            copyImgToStaging(depthPrevImg, VK_IMAGE_LAYOUT_GENERAL, stagingDepthPrev);
            copyImgToStaging(albedoImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stagingAlbedo);
            copyImgToStaging(depthImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stagingDepthF32);
            copyImgToStaging(matIdImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stagingMatId);

            VkMemoryBarrier hostBarrier{};
            hostBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 1, &hostBarrier, 0, nullptr, 0, nullptr);
        }

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, queryPool, 4);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool, 5);

        if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkEndCommandBuffer failed.");
        }

        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commandBuffer;
        if (vkQueueSubmit(queue, 1, &submitInfo, fence) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkQueueSubmit failed.");
        }

        const VkResult waitRes = vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ull);
        if (waitRes != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError,
                        "vkWaitForFences failed, VkResult=" + std::to_string(static_cast<int>(waitRes)));
        }
        const auto cpuEnd = std::chrono::steady_clock::now();
        const double cpuMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuStart).count();

        uint64_t ts[6] = {};
        if (vkGetQueryPoolResults(device, queryPool, 0, 6, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkGetQueryPoolResults failed.");
        }

        GpuFrameTiming ft{};
        ft.frameIndex = frameIdx;
        ft.timestampPeriodNs = result.selectedDevice.timestampPeriodNs;
        ft.timestampValidBits = timestampValidBits;
        ft.cpuRecordSubmitWaitMs = cpuMs;

        auto rec = [&](const char *name, uint64_t t0, uint64_t t1, double &msOut) -> bool {
            uint64_t d = 0;
            double ms = 0.0;
            if (!ticksToMilliseconds(t0, t1, ft.timestampPeriodNs, timestampValidBits, d, ms)) return false;
            ft.passes.push_back(GpuTimingPass{name, t0, t1, d, ms});
            msOut = ms;
            return true;
        };

        double asMs = 0.0, gbufMs = 0.0, rqMs = 0.0, copyMs = 0.0, totalMs = 0.0;
        if (!rec("as_build", ts[0], ts[1], asMs) ||
            !rec("gbuffer_raster", ts[1], ts[2], gbufMs) ||
            !rec("sun_shadow_ray_query", ts[2], ts[3], rqMs) ||
            !rec("readback_copy", ts[3], ts[4], copyMs) ||
            !rec("frame_total", ts[0], ts[5], totalMs)) {
            return fail(ExitCode::DeviceOrInternalError, "Invalid GPU timestamp data.");
        }
        ft.totalGpuMs = totalMs;
        result.timings.push_back(std::move(ft));
    }

    // Step 13: Read back all layers + ray counts from staging memory.
    auto readBufferBytes = [&](const GpuBuffer &src, void *dst, VkDeviceSize bytes) {
        vmaInvalidateAllocation(allocator, src.allocation, 0, bytes);
        std::memcpy(dst, src.allocInfo.pMappedData, static_cast<size_t>(bytes));
    };

    result.finalRgba8.resize(static_cast<size_t>(rgbaBytes));
    result.albedoRgba8.resize(static_cast<size_t>(rgbaBytes));
    result.normalPreviewRgba8.resize(static_cast<size_t>(rgbaBytes));
    result.sunVisibilityRgba8.resize(static_cast<size_t>(rgbaBytes));
    result.depthPreviewRgba8.resize(static_cast<size_t>(rgbaBytes));
    result.depthFloat32.resize(static_cast<size_t>(pixelCount));
    result.materialIds.resize(static_cast<size_t>(pixelCount));

    readBufferBytes(stagingFinal, result.finalRgba8.data(), rgbaBytes);
    readBufferBytes(stagingAlbedo, result.albedoRgba8.data(), rgbaBytes);
    readBufferBytes(stagingNormal, result.normalPreviewRgba8.data(), rgbaBytes);
    readBufferBytes(stagingSunVis, result.sunVisibilityRgba8.data(), rgbaBytes);
    readBufferBytes(stagingDepthPrev, result.depthPreviewRgba8.data(), rgbaBytes);
    readBufferBytes(stagingDepthF32, result.depthFloat32.data(), scalar4Bytes);
    readBufferBytes(stagingMatId, result.materialIds.data(), scalar4Bytes);
    readBufferBytes(rayStatsBuf, &result.rayCounts, sizeof(HybridRayCounts));

    result.finalStats = computeRgba8ImageStats(config.width, config.height, result.finalRgba8.data());
    result.sunVisibilityStats = computeRgba8ImageStats(config.width, config.height, result.sunVisibilityRgba8.data());

    // Analytical center depth & material check for S00 single-block verification.
    if (sceneData.hasAnalyticalCenterRef) {
        result.analyticalDepth.enabled = true;
        result.analyticalDepth.sampleX = config.width / 2u;
        result.analyticalDepth.sampleY = config.height / 2u;
        const size_t centerIdx =
            static_cast<size_t>(result.analyticalDepth.sampleY) * static_cast<size_t>(config.width) +
            static_cast<size_t>(result.analyticalDepth.sampleX);
        result.analyticalDepth.expectedViewZ = sceneData.analyticalCenterViewZ;
        result.analyticalDepth.expectedDepthNdc = sceneData.analyticalCenterDepthNdc;
        result.analyticalDepth.actualDepthNdc = result.depthFloat32[centerIdx];
        result.analyticalDepth.absDepthError =
            std::fabs(result.analyticalDepth.actualDepthNdc - result.analyticalDepth.expectedDepthNdc);
        result.analyticalDepth.expectedMaterialId = sceneData.analyticalCenterMaterialId;
        result.analyticalDepth.actualMaterialId = result.materialIds[centerIdx];
        result.analyticalDepth.passed = (result.analyticalDepth.absDepthError < 1e-4f) &&
                                        (result.analyticalDepth.actualMaterialId == result.analyticalDepth.expectedMaterialId);
    }

    cleanup();

    result.status = "OK";
    result.exitCode = ExitCode::Ok;
    result.activeRenderer = "hybrid";
    result.fallbackReason.clear();
    result.errorMessage.clear();
    return result;
}

nlohmann::json toHybridRayCountsJson(const HybridRenderResult &result) {
    const double occludedRatio = (result.rayCounts.dispatchedRays > 0)
                                     ? (static_cast<double>(result.rayCounts.occludedRays) /
                                        static_cast<double>(result.rayCounts.dispatchedRays))
                                     : 0.0;
    return nlohmann::json{
        {"schema", "renderlab.ray-counts/1"},
        {"scene", result.scene},
        {"sunMode", result.effectiveParams.sunMode},
        {"surfacePixels", result.rayCounts.surfacePixels},
        {"dispatchedRays", result.rayCounts.dispatchedRays},
        {"occludedRays", result.rayCounts.occludedRays},
        {"litRays", result.rayCounts.litRays},
        {"occludedRatio", occludedRatio},
    };
}

nlohmann::json toHybridTimingsJson(const HybridRenderResult &result) {
    nlohmann::json frames = nlohmann::json::array();
    std::vector<double> asSeries, gbufSeries, rqSeries, copySeries, totalSeries, cpuSeries;
    for (const auto &f : result.timings) {
        nlohmann::json passes = nlohmann::json::array();
        for (const auto &p : f.passes) {
            passes.push_back({
                {"name", p.name},
                {"deltaTicks", p.deltaTicks},
                {"durationMs", p.durationMs},
            });
            if (p.name == "as_build") asSeries.push_back(p.durationMs);
            else if (p.name == "gbuffer_raster") gbufSeries.push_back(p.durationMs);
            else if (p.name == "sun_shadow_ray_query") rqSeries.push_back(p.durationMs);
            else if (p.name == "readback_copy") copySeries.push_back(p.durationMs);
        }
        totalSeries.push_back(f.totalGpuMs);
        cpuSeries.push_back(f.cpuRecordSubmitWaitMs);
        frames.push_back({
            {"frameIndex", f.frameIndex},
            {"timestampPeriodNs", f.timestampPeriodNs},
            {"timestampValidBits", f.timestampValidBits},
            {"cpuRecordSubmitWaitMs", f.cpuRecordSubmitWaitMs},
            {"totalGpuMs", f.totalGpuMs},
            {"passes", passes},
        });
    }

    return nlohmann::json{
        {"schema", "renderlab.gpu-timings/1"},
        {"scene", result.scene},
        {"width", result.width},
        {"height", result.height},
        {"frameGeneration", false},
        {"summary", {
            {"asBuildMs", summarizePassSeries(asSeries)},
            {"gbufferRasterMs", summarizePassSeries(gbufSeries)},
            {"sunShadowRayQueryMs", summarizePassSeries(rqSeries)},
            {"readbackCopyMs", summarizePassSeries(copySeries)},
            {"gpuTotalMs", summarizePassSeries(totalSeries)},
            {"cpuRecordSubmitWaitMs", summarizePassSeries(cpuSeries)},
        }},
        {"frames", frames},
    };
}

nlohmann::json toHybridRunJson(const HybridRenderResult &result,
                               const std::string &finalPngSha256,
                               const std::string &sunVisPngSha256) {
    nlohmann::json j{
        {"schema", "renderlab.result/1"},
        {"milestone", "M1b"},
        {"status", result.status},
        {"exitCode", static_cast<int>(result.exitCode)},
        {"requestedRenderer", result.requestedRenderer},
        {"activeRenderer", result.activeRenderer},
        {"fallbackReason", result.fallbackReason},
        {"errorMessage", result.errorMessage},
        {"frameGeneration", false},
        {"scene", result.scene},
        {"resolution", {{"width", result.width}, {"height", result.height}}},
        {"frames", result.frames},
        {"geometry", {{"vertexCount", result.vertexCount}, {"triangleCount", result.triangleCount}, {"sharedRasterAndAsBuffers", true}}},
        {"effectiveConfig", toJson(result.effectiveParams)},
        {"shaders", {
            {"m1b_gbuffer_vert_sha256", result.gbufferVertSha256},
            {"m1b_gbuffer_frag_sha256", result.gbufferFragSha256},
            {"m1b_sun_shadow_comp_sha256", result.sunShadowCompSha256},
        }},
        {"rayCounts", toHybridRayCountsJson(result)},
        {"outputs", {
            {"finalPng", "final.png"},
            {"finalPngSha256", finalPngSha256},
            {"sunVisibilityPng", "sun-visibility.png"},
            {"sunVisibilityPngSha256", sunVisPngSha256},
            {"albedoPng", "albedo.png"},
            {"normalPng", "normal.png"},
            {"depthPreviewPng", "depth-preview.png"},
            {"depthBin", "depth.bin"},
            {"materialIdBin", "material-id.bin"},
            {"rayCountsJson", "ray-counts.json"},
            {"gpuTimingsJson", "gpu-timings.json"},
            {"effectiveConfigJson", "effective-config.json"},
        }},
    };

    if (result.hasSelectedDevice) {
        j["device"] = toJson(result.selectedDevice);
    }
    if (result.analyticalDepth.enabled) {
        j["analyticalDepthCheck"] = {
            {"sampleX", result.analyticalDepth.sampleX},
            {"sampleY", result.analyticalDepth.sampleY},
            {"expectedViewZ", result.analyticalDepth.expectedViewZ},
            {"expectedDepthNdc", result.analyticalDepth.expectedDepthNdc},
            {"actualDepthNdc", result.analyticalDepth.actualDepthNdc},
            {"absDepthError", result.analyticalDepth.absDepthError},
            {"expectedMaterialId", result.analyticalDepth.expectedMaterialId},
            {"actualMaterialId", result.analyticalDepth.actualMaterialId},
            {"passed", result.analyticalDepth.passed},
        };
    }
    return j;
}

} // namespace hybrid_core
