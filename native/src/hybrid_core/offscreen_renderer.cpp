#include "hybrid_core/offscreen_renderer.hpp"

#include "hybrid_core/metrics.hpp"
#include "hybrid_core/vulkan_doctor.hpp"

#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include <vk_mem_alloc.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace hybrid_core {

namespace {

struct TrianglePushConstants {
    uint32_t width;
    uint32_t height;
    uint32_t frameIndex;
    uint32_t flags;
};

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
        errorOut = "File is not a valid little-endian SPIR-V binary (bad magic): " + path.string();
        return false;
    }

    sha256Out = sha256Hex(raw.data(), raw.size());
    wordsOut.resize(raw.size() / 4);
    std::memcpy(wordsOut.data(), raw.data(), raw.size());
    return true;
}

} // namespace

OffscreenRenderResult renderOffscreen(const OffscreenRenderConfig &config) {
    OffscreenRenderResult result{};
    result.scene = config.scene;
    result.width = config.width;
    result.height = config.height;
    result.frames = config.frames;
    result.requestedRenderer = "hybrid";
    result.activeRenderer = "none";

    if (config.scene != "triangle") {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Unsupported M1a scene '" + config.scene + "'. Expected 'triangle'.";
        return result;
    }
    if (config.width == 0 || config.height == 0 || config.width > 8192 || config.height > 8192 || config.frames == 0) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Invalid render dimensions or frame count.";
        return result;
    }

    // Step 1: Run doctor capability check first; never silently degrade or fake success.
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

    // Step 2: Load and validate SPIR-V shaders before creating GPU resources.
    const std::filesystem::path shaderDir(config.shaderDir);
    const std::filesystem::path vertPath = shaderDir / "m1a_triangle_vert.spv";
    const std::filesystem::path fragPath = shaderDir / "m1a_triangle_frag.spv";
    result.vertShaderPath = vertPath.string();
    result.fragShaderPath = fragPath.string();

    std::vector<uint32_t> vertSpv;
    std::vector<uint32_t> fragSpv;
    std::string spvErr;
    if (!loadSpirvFile(vertPath, vertSpv, result.vertShaderSha256, spvErr) ||
        !loadSpirvFile(fragPath, fragSpv, result.fragShaderSha256, spvErr)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::ShaderOrInterfaceMismatch;
        result.errorMessage = spvErr;
        return result;
    }

    // Step 3: Initialize headless Vulkan instance & logical device (no window, no swapchain).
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
    appInfo.pApplicationName = "Radiante RenderLab";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.pEngineName = "hybrid_core";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.apiVersion = instanceApi;

    VkInstanceCreateInfo instInfo{};
    instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkImage colorImage = VK_NULL_HANDLE;
    VmaAllocation colorAllocation = VK_NULL_HANDLE;
    VkImageView colorView = VK_NULL_HANDLE;
    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VmaAllocation stagingAllocation = VK_NULL_HANDLE;
    VmaAllocationInfo stagingAllocInfo{};
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkShaderModule vertModule = VK_NULL_HANDLE;
    VkShaderModule fragModule = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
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
        if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
        if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
        if (fragModule != VK_NULL_HANDLE) vkDestroyShaderModule(device, fragModule, nullptr);
        if (vertModule != VK_NULL_HANDLE) vkDestroyShaderModule(device, vertModule, nullptr);
        if (framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device, framebuffer, nullptr);
        if (renderPass != VK_NULL_HANDLE) vkDestroyRenderPass(device, renderPass, nullptr);
        if (colorView != VK_NULL_HANDLE) vkDestroyImageView(device, colorView, nullptr);
        if (stagingBuffer != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
            vmaDestroyBuffer(allocator, stagingBuffer, stagingAllocation);
        }
        if (colorImage != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
            vmaDestroyImage(allocator, colorImage, colorAllocation);
        }
        if (allocator != VK_NULL_HANDLE) vmaDestroyAllocator(allocator);
        if (device != VK_NULL_HANDLE) vkDestroyDevice(device, nullptr);
        if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
    };

    auto fail = [&](ExitCode code, const std::string &msg) -> OffscreenRenderResult {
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
        return fail(ExitCode::DeviceOrInternalError, "vkCreateInstance failed during offscreen render.");
    }
    volkLoadInstance(instance);

    uint32_t physCount = 0;
    if (vkEnumeratePhysicalDevices(instance, &physCount, nullptr) != VK_SUCCESS ||
        static_cast<uint32_t>(doctor.selectedDeviceIndex) >= physCount) {
        return fail(ExitCode::DeviceOrInternalError, "Selected physical device index disappeared.");
    }
    std::vector<VkPhysicalDevice> physDevices(physCount);
    vkEnumeratePhysicalDevices(instance, &physCount, physDevices.data());
    VkPhysicalDevice phys = physDevices[static_cast<size_t>(doctor.selectedDeviceIndex)];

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

    // Enable the required Hybrid extensions and features on the logical device to verify driver support end-to-end.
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
                    "vkCreateDevice failed when enabling Hybrid features (BDA + AS + RayQuery), VkResult=" +
                        std::to_string(static_cast<int>(devRes)));
    }
    volkLoadDevice(device);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, queueFamilyIndex, 0, &queue);

    // Step 4: Initialize VMA using Volk's dynamically loaded function pointers.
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

    // Step 5: Create offscreen RGBA8 color target and host-visible readback staging buffer.
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imageInfo.extent = {config.width, config.height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo colorAllocCreate{};
    colorAllocCreate.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    if (vmaCreateImage(allocator, &imageInfo, &colorAllocCreate, &colorImage, &colorAllocation, nullptr) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vmaCreateImage failed for offscreen color target.");
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = colorImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    viewInfo.subresourceRange.baseMipLevel = 0;
    viewInfo.subresourceRange.levelCount = 1;
    viewInfo.subresourceRange.baseArrayLayer = 0;
    viewInfo.subresourceRange.layerCount = 1;

    if (vkCreateImageView(device, &viewInfo, nullptr, &colorView) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateImageView failed.");
    }

    const VkDeviceSize readbackBytes = static_cast<VkDeviceSize>(config.width) * config.height * 4ull;
    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = readbackBytes;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo stagingAllocCreate{};
    stagingAllocCreate.usage = VMA_MEMORY_USAGE_AUTO;
    stagingAllocCreate.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

    if (vmaCreateBuffer(allocator, &bufInfo, &stagingAllocCreate, &stagingBuffer, &stagingAllocation, &stagingAllocInfo) !=
        VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vmaCreateBuffer failed for readback staging buffer.");
    }

    // Step 6: Render pass & framebuffer.
    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = VK_FORMAT_R8G8B8A8_UNORM;
    colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dependencies[2]{};
    dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[0].dstSubpass = 0;
    dependencies[0].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[0].srcAccessMask = 0;
    dependencies[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    dependencies[1].srcSubpass = 0;
    dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependencies[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dependencies[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1;
    rpInfo.pAttachments = &colorAttachment;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 2;
    rpInfo.pDependencies = dependencies;

    if (vkCreateRenderPass(device, &rpInfo, nullptr, &renderPass) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateRenderPass failed.");
    }

    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = renderPass;
    fbInfo.attachmentCount = 1;
    fbInfo.pAttachments = &colorView;
    fbInfo.width = config.width;
    fbInfo.height = config.height;
    fbInfo.layers = 1;

    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &framebuffer) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateFramebuffer failed.");
    }

    // Step 7: Shader modules & graphics pipeline.
    VkShaderModuleCreateInfo vertModInfo{};
    vertModInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vertModInfo.codeSize = vertSpv.size() * sizeof(uint32_t);
    vertModInfo.pCode = vertSpv.data();
    if (vkCreateShaderModule(device, &vertModInfo, nullptr, &vertModule) != VK_SUCCESS) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateShaderModule failed for vertex shader.");
    }

    VkShaderModuleCreateInfo fragModInfo{};
    fragModInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fragModInfo.codeSize = fragSpv.size() * sizeof(uint32_t);
    fragModInfo.pCode = fragSpv.data();
    if (vkCreateShaderModule(device, &fragModInfo, nullptr, &fragModule) != VK_SUCCESS) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateShaderModule failed for fragment shader.");
    }

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(TrianglePushConstants);

    VkPipelineLayoutCreateInfo plInfo{};
    plInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &pushRange;
    if (vkCreatePipelineLayout(device, &plInfo, nullptr, &pipelineLayout) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed.");
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";

    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
    inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkViewport viewport{};
    viewport.x = 0.0f;
    viewport.y = 0.0f;
    viewport.width = static_cast<float>(config.width);
    viewport.height = static_cast<float>(config.height);
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    VkRect2D scissor{};
    scissor.offset = {0, 0};
    scissor.extent = {config.width, config.height};

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;

    VkPipelineRasterizationStateCreateInfo rasterizer{};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.cullMode = VK_CULL_MODE_NONE;
    rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterizer.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    blendAttachment.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo colorBlend{};
    colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;

    VkGraphicsPipelineCreateInfo pipeInfo{};
    pipeInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeInfo.stageCount = 2;
    pipeInfo.pStages = stages;
    pipeInfo.pVertexInputState = &vertexInput;
    pipeInfo.pInputAssemblyState = &inputAssembly;
    pipeInfo.pViewportState = &viewportState;
    pipeInfo.pRasterizationState = &rasterizer;
    pipeInfo.pMultisampleState = &multisample;
    pipeInfo.pColorBlendState = &colorBlend;
    pipeInfo.layout = pipelineLayout;
    pipeInfo.renderPass = renderPass;
    pipeInfo.subpass = 0;

    if (vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeInfo, nullptr, &pipeline) != VK_SUCCESS) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateGraphicsPipelines failed.");
    }

    // Step 8: Command pool, query pool (4 GPU timestamps per frame), and sync fence.
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamilyIndex;
    if (vkCreateCommandPool(device, &poolInfo, nullptr, &commandPool) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateCommandPool failed.");
    }

    VkCommandBufferAllocateInfo cmdAllocInfo{};
    cmdAllocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAllocInfo.commandPool = commandPool;
    cmdAllocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAllocInfo.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(device, &cmdAllocInfo, &commandBuffer) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkAllocateCommandBuffers failed.");
    }

    VkQueryPoolCreateInfo qpInfo{};
    qpInfo.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qpInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpInfo.queryCount = 4;
    if (vkCreateQueryPool(device, &qpInfo, nullptr, &queryPool) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateQueryPool failed for GPU timestamps.");
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateFence failed.");
    }

    // Step 9: Record, execute, time, and read back each requested frame.
    result.timings.reserve(config.frames);
    for (uint32_t frameIdx = 0; frameIdx < config.frames; ++frameIdx) {
        const auto cpuStart = std::chrono::steady_clock::now();

        vkResetFences(device, 1, &fence);
        vkResetCommandBuffer(commandBuffer, 0);

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(commandBuffer, &beginInfo) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkBeginCommandBuffer failed.");
        }

        vkCmdResetQueryPool(commandBuffer, queryPool, 0, 4);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool, 0);

        VkClearValue clearValue{};
        clearValue.color.float32[0] = 0.05f;
        clearValue.color.float32[1] = 0.07f;
        clearValue.color.float32[2] = 0.11f;
        clearValue.color.float32[3] = 1.0f;

        VkRenderPassBeginInfo rpBegin{};
        rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpBegin.renderPass = renderPass;
        rpBegin.framebuffer = framebuffer;
        rpBegin.renderArea.offset = {0, 0};
        rpBegin.renderArea.extent = {config.width, config.height};
        rpBegin.clearValueCount = 1;
        rpBegin.pClearValues = &clearValue;

        vkCmdBeginRenderPass(commandBuffer, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);

        const TrianglePushConstants pc{config.width, config.height, frameIdx, 0u};
        vkCmdPushConstants(commandBuffer,
                           pipelineLayout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0,
                           sizeof(pc),
                           &pc);
        vkCmdDraw(commandBuffer, 3, 1, 0, 0);
        vkCmdEndRenderPass(commandBuffer);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, queryPool, 1);

        VkBufferImageCopy copyRegion{};
        copyRegion.bufferOffset = 0;
        copyRegion.bufferRowLength = 0;
        copyRegion.bufferImageHeight = 0;
        copyRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copyRegion.imageSubresource.mipLevel = 0;
        copyRegion.imageSubresource.baseArrayLayer = 0;
        copyRegion.imageSubresource.layerCount = 1;
        copyRegion.imageOffset = {0, 0, 0};
        copyRegion.imageExtent = {config.width, config.height, 1};

        vkCmdCopyImageToBuffer(commandBuffer,
                               colorImage,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               stagingBuffer,
                               1,
                               &copyRegion);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, queryPool, 2);

        VkBufferMemoryBarrier hostBarrier{};
        hostBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hostBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hostBarrier.buffer = stagingBuffer;
        hostBarrier.offset = 0;
        hostBarrier.size = readbackBytes;

        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT,
                             0,
                             0, nullptr,
                             1, &hostBarrier,
                             0, nullptr);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool, 3);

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
                        "vkWaitForFences failed (VkResult=" + std::to_string(static_cast<int>(waitRes)) + ").");
        }

        const auto cpuEnd = std::chrono::steady_clock::now();
        const double cpuMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuStart).count();

        uint64_t timestamps[4] = {};
        const VkResult qRes = vkGetQueryPoolResults(device,
                                                    queryPool,
                                                    0,
                                                    4,
                                                    sizeof(timestamps),
                                                    timestamps,
                                                    sizeof(uint64_t),
                                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        if (qRes != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError,
                        "vkGetQueryPoolResults failed (VkResult=" + std::to_string(static_cast<int>(qRes)) + ").");
        }

        GpuFrameTiming frameTiming{};
        frameTiming.frameIndex = frameIdx;
        frameTiming.timestampPeriodNs = result.selectedDevice.timestampPeriodNs;
        frameTiming.timestampValidBits = timestampValidBits;
        frameTiming.cpuRecordSubmitWaitMs = cpuMs;

        auto recordPass = [&](const char *name, uint64_t t0, uint64_t t1, double &msOut) -> bool {
            uint64_t delta = 0;
            double ms = 0.0;
            if (!ticksToMilliseconds(t0, t1, frameTiming.timestampPeriodNs, timestampValidBits, delta, ms)) {
                return false;
            }
            frameTiming.passes.push_back(GpuTimingPass{name, t0, t1, delta, ms});
            msOut = ms;
            return true;
        };

        double rasterMs = 0.0, copyMs = 0.0, totalMs = 0.0;
        if (!recordPass("offscreen_raster_triangle", timestamps[0], timestamps[1], rasterMs) ||
            !recordPass("readback_copy", timestamps[1], timestamps[2], copyMs) ||
            !recordPass("frame_total", timestamps[0], timestamps[3], totalMs)) {
            return fail(ExitCode::DeviceOrInternalError, "Invalid GPU timestamp period or valid bit width.");
        }
        frameTiming.totalGpuMs = totalMs;
        result.timings.push_back(std::move(frameTiming));
    }

    // Read back the final rendered frame into host memory.
    vmaInvalidateAllocation(allocator, stagingAllocation, 0, readbackBytes);
    result.rgba8Pixels.resize(static_cast<size_t>(readbackBytes));
    std::memcpy(result.rgba8Pixels.data(), stagingAllocInfo.pMappedData, static_cast<size_t>(readbackBytes));
    result.imageStats = computeRgba8ImageStats(config.width, config.height, result.rgba8Pixels.data());

    cleanup();

    result.status = "OK";
    result.exitCode = ExitCode::Ok;
    result.activeRenderer = "hybrid";
    result.fallbackReason.clear();
    result.errorMessage.clear();
    return result;
}

} // namespace hybrid_core
