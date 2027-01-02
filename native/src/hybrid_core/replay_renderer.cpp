#include "hybrid_core/replay_renderer.hpp"

#include "hybrid_core/ddgi_grid.hpp"
#include "hybrid_core/frame_contract.hpp"
#include "hybrid_core/image_io.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/rlscene.hpp"
#include "hybrid_core/rlscene_format.hpp"
#include "hybrid_core/vulkan_doctor.hpp"

#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#include <vk_mem_alloc.h>

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace hybrid_core {

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kMaxSceneTextures = 64u;
static_assert(sizeof(HybridRayCounts) == 16 && sizeof(ReplayProbeStats) == 20);
constexpr VkDeviceSize kStatsBytes = sizeof(HybridRayCounts) + sizeof(ReplayProbeStats);

struct ReplayGBufferPushConstants {
    glm::mat4 viewProj;
    glm::vec4 sectionOffsetCamRel;
};
static_assert(sizeof(ReplayGBufferPushConstants) == 80, "ReplayGBufferPushConstants must be 80 bytes");

struct ReplayLightingUniforms {
    glm::mat4 invViewProj;
    glm::vec4 sunDirAndIrradiance;
    glm::vec4 params0;         // shadowBias, ambientScale, exposure, reserved
    glm::vec4 fogColorAndRain; // rgb = fogColor, a = rainGradient
    uint32_t flags[4];         // width, height, traceSunRays, debugView
    int32_t cameraCellOrigin[4]; // xyz = splitCameraHalfCell origin, w = sceneVersion
    float cameraCellFrac[4];     // xyz = splitCameraHalfCell frac, w = softShadowSunHalfAngleRad
};
static_assert(sizeof(ReplayLightingUniforms) == 160, "ReplayLightingUniforms must be 160 bytes");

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

struct GpuSection {
    std::string id;
    std::array<double, 3> originBlocks{0.0, 0.0, 0.0};
    uint32_t vertexCount = 0;
    uint32_t indexCount = 0;
    uint32_t triangleCount = 0;
    GpuBuffer vertexBuf{};
    GpuBuffer indexBuf{};
    GpuBuffer blasBuf{};
    VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
    VkDeviceAddress vertexBufAddr = 0;
    VkDeviceAddress indexBufAddr = 0;
    VkDeviceAddress blasDeviceAddr = 0;
    VkDeviceSize blasBuildScratchSize = 0;
    bool blasBuilt = false;
};

uint64_t alignUp(uint64_t value, uint64_t alignment) {
    if (alignment <= 1) return value;
    return (value + alignment - 1ull) & ~(alignment - 1ull);
}

bool loadSpirvFile(const fs::path &path,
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
    info.size = std::max<VkDeviceSize>(size, 16ull);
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

bool writeTextFile(const fs::path &path, const std::string &content, std::string &errOut) {
    std::error_code ec;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            errOut = "Failed to create directory for " + path.string() + ": " + ec.message();
            return false;
        }
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        errOut = "Failed to open text file for writing: " + path.string();
        return false;
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!ofs.good()) {
        errOut = "Write error for text file: " + path.string();
        return false;
    }
    return true;
}

bool writeBinaryFile(const fs::path &path, const void *data, size_t bytes, std::string &errOut) {
    std::error_code ec;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            errOut = "Failed to create directory for " + path.string() + ": " + ec.message();
            return false;
        }
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        errOut = "Failed to open binary file for writing: " + path.string();
        return false;
    }
    if (bytes > 0) {
        ofs.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(bytes));
    }
    if (!ofs.good()) {
        errOut = "Write error for binary file: " + path.string();
        return false;
    }
    return true;
}

bool sha256File(const fs::path &path, std::string &hashOut, std::string &errOut) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        errOut = "Failed to open file for SHA-256: " + path.string();
        return false;
    }
    const std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(sz));
    if (sz > 0 && !ifs.read(reinterpret_cast<char *>(data.data()), sz)) {
        errOut = "Failed to read file for SHA-256: " + path.string();
        return false;
    }
    hashOut = sha256Hex(data.data(), data.size());
    return true;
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

std::string formatFrameDirName(uint32_t frameIndex) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "frame_%04u", frameIndex);
    return std::string(buf);
}

} // namespace

ReplayResult replayRlScene(const ReplayConfig &config) {
    ReplayResult result{};
    result.sceneDir = config.sceneDir;
    result.effectiveParams = config.params;
    result.ddgi = config.ddgi;
    result.ddgiFeedback = config.ddgiFeedback;
    result.requestedRenderer = "hybrid";
    result.activeRenderer = "none";

    const fs::path outPath(config.outDir);
    auto writeRunJsonSafe = [&]() {
        if (!config.outDir.empty()) {
            std::string dummyErr;
            writeTextFile(outPath / "run.json", toReplayRunJson(result).dump(2) + "\n", dummyErr);
        }
    };

    if (config.ddgiFeedback && !config.ddgi) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "--ddgi-feedback requires --ddgi.";
        return result;
    }
    if (config.sceneDir.empty() || config.outDir.empty()) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Replay requires --scene <dir> and --out <dir>.";
        writeRunJsonSafe();
        return result;
    }

    // Step 1: Strictly validate & load `.rlscene` v1.
    RlScene scene{};
    std::string loadErr;
    if (!loadRlScene(config.sceneDir, scene, loadErr)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = loadErr;
        writeRunJsonSafe();
        return result;
    }
    result.sceneId = scene.manifest.id;
    result.sceneDir = scene.sceneDir;

    // Map frameIndex -> RlFrameRecord.
    std::unordered_map<uint32_t, const rlscene_v1::RlFrameRecord *> frameMap;
    frameMap.reserve(scene.frames.size());
    for (const auto &fr : scene.frames) {
        frameMap[fr.frameIndex] = &fr;
    }

    // Clamp frame range to [manifest.frameFirst, manifest.frameLast].
    uint32_t fStart = scene.manifest.frameFirst;
    uint32_t fEnd = scene.manifest.frameLast;
    if (config.hasFrameRange) {
        if (config.frameStart > config.frameEnd) {
            result.status = "ERROR";
            result.exitCode = ExitCode::InvalidArgsOrScene;
            result.errorMessage = "Invalid --frames range: start > end.";
            writeRunJsonSafe();
            return result;
        }
        fStart = std::max(config.frameStart, scene.manifest.frameFirst);
        fEnd = std::min(config.frameEnd, scene.manifest.frameLast);
        if (fStart > fEnd) {
            result.status = "ERROR";
            result.exitCode = ExitCode::InvalidArgsOrScene;
            result.errorMessage = "Requested --frames range does not overlap scene frames [" +
                                  std::to_string(scene.manifest.frameFirst) + ", " +
                                  std::to_string(scene.manifest.frameLast) + "].";
            writeRunJsonSafe();
            return result;
        }
    }
    result.frameStart = fStart;
    result.frameEnd = fEnd;

    const auto firstFrameIt = frameMap.find(fStart);
    if (firstFrameIt == frameMap.end()) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Start frame not found in frames.bin.";
        writeRunJsonSafe();
        return result;
    }
    const uint32_t renderW = (config.widthOverride > 0u) ? config.widthOverride : firstFrameIt->second->width;
    const uint32_t renderH = (config.heightOverride > 0u) ? config.heightOverride : firstFrameIt->second->height;
    if (renderW == 0u || renderH == 0u || renderW > 8192u || renderH > 8192u) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Invalid replay resolution.";
        writeRunJsonSafe();
        return result;
    }
    result.width = renderW;
    result.height = renderH;

    HybridLocalLightMode localMode = HybridLocalLightMode::Legacy;
    if (config.params.localLightMode == "game") {
        localMode = HybridLocalLightMode::Game;
    } else if (config.params.localLightMode == "reference") {
        localMode = HybridLocalLightMode::Reference;
    } else if (config.params.localLightMode == "game-sample3plus1") {
        localMode = HybridLocalLightMode::GameSample3Plus1;
    } else if (config.params.localLightMode != "legacy") {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Unsupported local_light.mode: " + config.params.localLightMode;
        writeRunJsonSafe();
        return result;
    }
    const bool isGameMode = (localMode == HybridLocalLightMode::Game);
    const bool isSample3Plus1Mode = (localMode == HybridLocalLightMode::GameSample3Plus1);
    const bool isGamePipelineMode = isGameMode || isSample3Plus1Mode;
    const bool isRefMode = (localMode == HybridLocalLightMode::Reference);
    if (isSample3Plus1Mode && config.params.maxLocalRaysExplicit &&
        config.params.maxLocalRaysPerPx != kHybridDefaultMaxLocalRaysPerPx) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "local_light.mode=game-sample3plus1 requires local_light.max_rays=4.";
        writeRunJsonSafe();
        return result;
    }
    if (!isGamePipelineMode && !isRefMode && (config.dumpLinearLocal || config.hasProbePixel)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "--dump-linear-local and --probe-pixel require --local-light-mode game, game-sample3plus1, or reference.";
        writeRunJsonSafe();
        return result;
    }
    const bool enableLinearLocal = isGamePipelineMode || isRefMode;
    const bool enableProbeDiag = isGamePipelineMode || isRefMode;
    const uint32_t probeX = config.hasProbePixel ? config.probeX : (renderW / 2u);
    const uint32_t probeY = config.hasProbePixel ? config.probeY : (renderH / 2u);
    if (config.hasProbePixel && (probeX >= renderW || probeY >= renderH)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::InvalidArgsOrScene;
        result.errorMessage = "Probe pixel (" + std::to_string(probeX) + "," + std::to_string(probeY) +
                              ") out of bounds for " + std::to_string(renderW) + "x" + std::to_string(renderH) + ".";
        writeRunJsonSafe();
        return result;
    }
    const uint32_t effectiveMaxLocalRays =
        isSample3Plus1Mode
            ? kHybridDefaultMaxLocalRaysPerPx
            : (isGameMode
                   ? (config.params.maxLocalRaysExplicit
                          ? std::min(config.params.maxLocalRaysPerPx, kHybridGameMaxLocalRays)
                          : kHybridDefaultMaxLocalRaysPerPx)
                   : config.params.maxLocalRaysPerPx);
    result.effectiveParams.maxLocalRaysPerPx = effectiveMaxLocalRays;
    if (isSample3Plus1Mode) {
        result.effectiveParams.visCacheEnabled = false;
    }
    result.dumpLinearLocal = enableLinearLocal;
    result.probeEnabled = enableProbeDiag;
    result.probeX = probeX;
    result.probeY = probeY;

    std::set<uint32_t> dumpFrameSet;
    for (uint32_t df : config.dumpFrames) {
        if (df >= fStart && df <= fEnd) {
            dumpFrameSet.insert(df);
        }
    }
    if (dumpFrameSet.empty()) {
        dumpFrameSet.insert(fEnd);
    }

    // Step 2: Doctor capability gate.
    const DoctorReport doctor = runVulkanDoctor(config.deviceIndex);
    if (config.requireHybridCapabilities && doctor.exitCode != ExitCode::Ok) {
        result.status = "BLOCKED";
        result.exitCode = doctor.exitCode;
        result.fallbackReason = doctor.blockedReason;
        result.errorMessage = doctor.blockedReason;
        writeRunJsonSafe();
        return result;
    }
    if (doctor.selectedDeviceIndex < 0 ||
        static_cast<size_t>(doctor.selectedDeviceIndex) >= doctor.devices.size()) {
        result.status = "BLOCKED";
        result.exitCode = ExitCode::BlockedCapability;
        result.fallbackReason = "No suitable Vulkan physical device selected.";
        result.errorMessage = result.fallbackReason;
        writeRunJsonSafe();
        return result;
    }
    result.hasSelectedDevice = true;
    result.selectedDevice = doctor.devices[static_cast<size_t>(doctor.selectedDeviceIndex)];

    // Step 3: Load M1c + M4a + M4b + P0-1 SPIR-V shaders.
    const fs::path shaderDir(config.shaderDir);
    std::vector<uint32_t> gbufVertSpv, gbufFragSpv, shadowCompSpv, clusterMarkCompSpv, clusterCompSpv;
    std::vector<uint32_t> localGameSpv, localRefSpv;
    std::vector<uint32_t> cacheCommitSpv;
    std::vector<uint32_t> updateSpv, resolveSpv;
    std::string spvErr;
    if ((config.ddgi &&
         (!loadSpirvFile(shaderDir / "replay_ddgi_update_comp.spv", updateSpv, result.ddgiUpdateSha256, spvErr) ||
          !loadSpirvFile(shaderDir / "replay_ddgi_resolve_comp.spv", resolveSpv, result.ddgiResolveSha256, spvErr))) ||
        (isGamePipelineMode &&
         !loadSpirvFile(shaderDir / "replay_local_game_comp.spv", localGameSpv, result.localGameCompSha256, spvErr)) ||
        (isRefMode &&
         !loadSpirvFile(shaderDir / "replay_local_reference_comp.spv", localRefSpv, result.localRefCompSha256, spvErr)) ||
        !loadSpirvFile(shaderDir / "m1c_gbuffer_vert.spv", gbufVertSpv, result.gbufferVertSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "m1c_gbuffer_frag.spv", gbufFragSpv, result.gbufferFragSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "m1c_sun_shadow_comp.spv", shadowCompSpv, result.sunShadowCompSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "replay_vis_cache_commit_comp.spv", cacheCommitSpv, result.visCacheCommitSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "hybrid_cluster_mark_comp.spv", clusterMarkCompSpv, result.clusterMarkCompSha256, spvErr) ||
        !loadSpirvFile(shaderDir / "hybrid_light_cluster_comp.spv", clusterCompSpv, result.lightClusterCompSha256, spvErr)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::ShaderOrInterfaceMismatch;
        result.errorMessage = spvErr;
        writeRunJsonSafe();
        return result;
    }

    std::error_code fsEc;
    fs::create_directories(outPath, fsEc);
    if (fsEc) {
        result.status = "ERROR";
        result.exitCode = ExitCode::DeviceOrInternalError;
        result.errorMessage = "Failed to create output directory: " + fsEc.message();
        return result;
    }

    // Step 4: Initialize Vulkan instance, device, VMA.
    if (volkInitialize() != VK_SUCCESS) {
        result.status = "BLOCKED";
        result.exitCode = ExitCode::BlockedCapability;
        result.fallbackReason = "volkInitialize() failed.";
        result.errorMessage = result.fallbackReason;
        writeRunJsonSafe();
        return result;
    }

    uint32_t loaderApiVersion = VK_API_VERSION_1_2;
    if (vkEnumerateInstanceVersion != nullptr) {
        vkEnumerateInstanceVersion(&loaderApiVersion);
    }
    const uint32_t instanceApi = std::min(loaderApiVersion, VK_API_VERSION_1_4);

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Radiante RenderLab M1c Replay";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 3, 0);
    appInfo.pEngineName = "hybrid_core";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 3, 0);
    appInfo.apiVersion = instanceApi;

    VkInstanceCreateInfo instInfo{};
    instInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;

    GpuBuffer uboBuf{}, rayStatsBuf{};
    GpuBuffer localLightsBuf{}, allLocalLightsBuf{}, probeDiagBuf{}, diagUboBuf{};
    GpuBuffer clusterGridBuf{}, clusterUboBuf{}, localLightStatsBuf{};
    GpuBuffer sectionAddresses{}, gridFrame{}, atlas{}, indirect{}, stagingIndirect{};
    auto grid = config.ddgi ? std::make_unique<DdgiGrid>() : nullptr;
    auto gridUpload = config.ddgi ? std::make_unique<DdgiGrid::Frame>() : nullptr;
    GpuBuffer tileActiveSliceMaskBuf{}, visCacheBuf{};
    GpuBuffer blasScratchBuf{}, instanceBuf{}, tlasBuf{}, tlasScratchBuf{};
    GpuBuffer stagingFinal{}, stagingAlbedo{}, stagingNormal{}, stagingSunVis{}, stagingDepthPrev{}, stagingDepthF32{}, stagingMatId{}, stagingLocalDirect{};
    VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
    uint32_t tlasInstanceCapacity = 0;

    std::map<std::string, GpuSection> gpuSections;

    GpuImage whiteFallbackImg{};
    std::vector<GpuImage> uploadedTextures;
    GpuImage depthImg{}, albedoImg{}, normalRoughImg{}, matIdImg{};
    GpuImage finalImg{}, sunVisImg{}, normalPrevImg{}, depthPrevImg{}, localDirectImg{};

    VkSampler nearestSampler = VK_NULL_HANDLE;
    VkSampler texSampler = VK_NULL_HANDLE;
    VkRenderPass gbufferRenderPass = VK_NULL_HANDLE;
    VkFramebuffer gbufferFramebuffer = VK_NULL_HANDLE;
    VkShaderModule gbufVertMod = VK_NULL_HANDLE;
    VkShaderModule gbufFragMod = VK_NULL_HANDLE;
    VkShaderModule shadowCompMod = VK_NULL_HANDLE;
    VkShaderModule localGameCompMod = VK_NULL_HANDLE;
    VkShaderModule localRefCompMod = VK_NULL_HANDLE;
    VkShaderModule cacheCommitMod = VK_NULL_HANDLE;
    VkShaderModule clusterMarkCompMod = VK_NULL_HANDLE;
    VkShaderModule clusterCompMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout gbufDescLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout clusterMarkDescLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout clusterDescLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout compDescLayout = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet gbufDescSet = VK_NULL_HANDLE;
    VkDescriptorSet clusterMarkDescSet = VK_NULL_HANDLE;
    VkDescriptorSet clusterDescSet = VK_NULL_HANDLE;
    VkDescriptorSet compDescSet = VK_NULL_HANDLE;
    VkPipelineLayout gbufPipeLayout = VK_NULL_HANDLE;
    VkPipeline gbufPipeline = VK_NULL_HANDLE;
    VkPipelineLayout clusterMarkPipeLayout = VK_NULL_HANDLE;
    VkPipeline clusterMarkPipeline = VK_NULL_HANDLE;
    VkPipelineLayout clusterPipeLayout = VK_NULL_HANDLE;
    VkPipeline clusterPipeline = VK_NULL_HANDLE;
    VkPipelineLayout compPipeLayout = VK_NULL_HANDLE;
    VkPipeline compPipeline = VK_NULL_HANDLE;
    VkPipeline localGamePipeline = VK_NULL_HANDLE;
    VkPipeline localRefPipeline = VK_NULL_HANDLE;
    VkPipeline cacheCommitPipeline = VK_NULL_HANDLE;
    VkShaderModule updateModule = VK_NULL_HANDLE, resolveModule = VK_NULL_HANDLE;
    VkPipeline updatePipeline = VK_NULL_HANDLE, resolvePipeline = VK_NULL_HANDLE;
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkQueryPool queryPool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    auto destroySectionResources = [&](GpuSection &sec) {
        if (sec.blas != VK_NULL_HANDLE && vkDestroyAccelerationStructureKHR != nullptr) {
            vkDestroyAccelerationStructureKHR(device, sec.blas, nullptr);
            sec.blas = VK_NULL_HANDLE;
        }
        destroyGpuBuffer(allocator, sec.blasBuf);
        destroyGpuBuffer(allocator, sec.indexBuf);
        destroyGpuBuffer(allocator, sec.vertexBuf);
        sec.vertexCount = 0;
        sec.indexCount = 0;
        sec.triangleCount = 0;
        sec.blasBuilt = false;
    };

    auto cleanup = [&]() {
        if (device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
        }
        for (auto &[id, sec] : gpuSections) {
            destroySectionResources(sec);
        }
        gpuSections.clear();

        if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
        if (queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(device, queryPool, nullptr);
        if (commandPool != VK_NULL_HANDLE) vkDestroyCommandPool(device, commandPool, nullptr);
        if (updatePipeline) vkDestroyPipeline(device, updatePipeline, nullptr);
        if (resolvePipeline) vkDestroyPipeline(device, resolvePipeline, nullptr);
        if (updateModule) vkDestroyShaderModule(device, updateModule, nullptr);
        if (resolveModule) vkDestroyShaderModule(device, resolveModule, nullptr);
        if (compPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, compPipeline, nullptr);
        if (localGamePipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, localGamePipeline, nullptr);
        if (localRefPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, localRefPipeline, nullptr);
        if (cacheCommitPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, cacheCommitPipeline, nullptr);
        if (compPipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, compPipeLayout, nullptr);
        if (clusterPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, clusterPipeline, nullptr);
        if (clusterPipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, clusterPipeLayout, nullptr);
        if (clusterMarkPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, clusterMarkPipeline, nullptr);
        if (clusterMarkPipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, clusterMarkPipeLayout, nullptr);
        if (gbufPipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, gbufPipeline, nullptr);
        if (gbufPipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, gbufPipeLayout, nullptr);
        if (descPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descPool, nullptr);
        if (compDescLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, compDescLayout, nullptr);
        if (clusterDescLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, clusterDescLayout, nullptr);
        if (clusterMarkDescLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, clusterMarkDescLayout, nullptr);
        if (gbufDescLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, gbufDescLayout, nullptr);
        if (clusterCompMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, clusterCompMod, nullptr);
        if (clusterMarkCompMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, clusterMarkCompMod, nullptr);
        if (shadowCompMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, shadowCompMod, nullptr);
        if (localGameCompMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, localGameCompMod, nullptr);
        if (localRefCompMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, localRefCompMod, nullptr);
        if (cacheCommitMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, cacheCommitMod, nullptr);
        if (gbufFragMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, gbufFragMod, nullptr);
        if (gbufVertMod != VK_NULL_HANDLE) vkDestroyShaderModule(device, gbufVertMod, nullptr);
        if (gbufferFramebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device, gbufferFramebuffer, nullptr);
        if (gbufferRenderPass != VK_NULL_HANDLE) vkDestroyRenderPass(device, gbufferRenderPass, nullptr);
        if (texSampler != VK_NULL_HANDLE) vkDestroySampler(device, texSampler, nullptr);
        if (nearestSampler != VK_NULL_HANDLE) vkDestroySampler(device, nearestSampler, nullptr);

        if (tlas != VK_NULL_HANDLE && vkDestroyAccelerationStructureKHR != nullptr) {
            vkDestroyAccelerationStructureKHR(device, tlas, nullptr);
        }

        for (auto &img : uploadedTextures) {
            destroyGpuImage(device, allocator, img);
        }
        uploadedTextures.clear();
        destroyGpuImage(device, allocator, whiteFallbackImg);

        destroyGpuImage(device, allocator, localDirectImg);
        destroyGpuImage(device, allocator, depthPrevImg);
        destroyGpuImage(device, allocator, normalPrevImg);
        destroyGpuImage(device, allocator, sunVisImg);
        destroyGpuImage(device, allocator, finalImg);
        destroyGpuImage(device, allocator, matIdImg);
        destroyGpuImage(device, allocator, normalRoughImg);
        destroyGpuImage(device, allocator, albedoImg);
        destroyGpuImage(device, allocator, depthImg);

        destroyGpuBuffer(allocator, stagingLocalDirect);
        destroyGpuBuffer(allocator, stagingMatId);
        destroyGpuBuffer(allocator, stagingDepthF32);
        destroyGpuBuffer(allocator, stagingDepthPrev);
        destroyGpuBuffer(allocator, stagingSunVis);
        destroyGpuBuffer(allocator, stagingNormal);
        destroyGpuBuffer(allocator, stagingAlbedo);
        destroyGpuBuffer(allocator, stagingFinal);
        destroyGpuBuffer(allocator, tlasScratchBuf);
        destroyGpuBuffer(allocator, tlasBuf);
        destroyGpuBuffer(allocator, instanceBuf);
        destroyGpuBuffer(allocator, blasScratchBuf);
        destroyGpuBuffer(allocator, visCacheBuf);
        destroyGpuBuffer(allocator, sectionAddresses);
        destroyGpuBuffer(allocator, gridFrame);
        destroyGpuBuffer(allocator, atlas);
        destroyGpuBuffer(allocator, indirect);
        destroyGpuBuffer(allocator, stagingIndirect);
        destroyGpuBuffer(allocator, tileActiveSliceMaskBuf);
        destroyGpuBuffer(allocator, localLightStatsBuf);
        destroyGpuBuffer(allocator, clusterUboBuf);
        destroyGpuBuffer(allocator, clusterGridBuf);
        destroyGpuBuffer(allocator, diagUboBuf);
        destroyGpuBuffer(allocator, probeDiagBuf);
        destroyGpuBuffer(allocator, allLocalLightsBuf);
        destroyGpuBuffer(allocator, localLightsBuf);
        destroyGpuBuffer(allocator, rayStatsBuf);
        destroyGpuBuffer(allocator, uboBuf);

        if (allocator != VK_NULL_HANDLE) vmaDestroyAllocator(allocator);
        if (device != VK_NULL_HANDLE) vkDestroyDevice(device, nullptr);
        if (instance != VK_NULL_HANDLE) vkDestroyInstance(instance, nullptr);
    };

    auto fail = [&](ExitCode code, const std::string &msg) -> ReplayResult {
        cleanup();
        result.status = (code == ExitCode::BlockedCapability) ? "BLOCKED" : "ERROR";
        result.exitCode = code;
        result.errorMessage = msg;
        if (code == ExitCode::BlockedCapability) {
            result.fallbackReason = msg;
        }
        writeRunJsonSafe();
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

    // Verify required Vulkan 1.2 features including shaderSampledImageArrayNonUniformIndexing.
    VkPhysicalDeviceVulkan12Features supportedVk12{};
    supportedVk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    VkPhysicalDeviceFeatures2 supportedFeatures2{};
    supportedFeatures2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    supportedFeatures2.pNext = &supportedVk12;
    vkGetPhysicalDeviceFeatures2(phys, &supportedFeatures2);
    if (supportedVk12.shaderSampledImageArrayNonUniformIndexing != VK_TRUE) {
        return fail(ExitCode::BlockedCapability,
                    "Physical device lacks shaderSampledImageArrayNonUniformIndexing required by M1c.");
    }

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
    vk12Features.descriptorIndexing = supportedVk12.descriptorIndexing;
    vk12Features.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;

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
                    "vkCreateDevice failed enabling M1c Hybrid features, VkResult=" +
                        std::to_string(static_cast<int>(devRes)));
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

    // Step 5: Create command pool, command buffer, query pool, fence.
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
    qpInfo.queryCount = config.ddgi ? 10 : 8;
    if (vkCreateQueryPool(device, &qpInfo, nullptr, &queryPool) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateQueryPool failed.");
    }

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(device, &fenceInfo, nullptr, &fence) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateFence failed.");
    }

    // Step 6: Create samplers & upload 1x1 white fallback + scene textures.
    {
        VkSamplerCreateInfo sampInfo{};
        sampInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sampInfo.magFilter = VK_FILTER_NEAREST;
        sampInfo.minFilter = VK_FILTER_NEAREST;
        sampInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(device, &sampInfo, nullptr, &nearestSampler) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateSampler failed for nearestSampler.");
        }

        sampInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sampInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sampInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        if (vkCreateSampler(device, &sampInfo, nullptr, &texSampler) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateSampler failed for texSampler.");
        }
    }

    struct PendingTexUpload {
        GpuImage *dstImg = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        GpuBuffer staging{};
    };
    std::vector<PendingTexUpload> pendingUploads;

    auto enqueueTexUpload = [&](GpuImage &img, uint32_t w, uint32_t h, const uint8_t *rgba) -> bool {
        if (!createGpuImage(device,
                            allocator,
                            w,
                            h,
                            VK_FORMAT_R8G8B8A8_SRGB,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT,
                            img)) {
            return false;
        }
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(h) * 4ull;
        PendingTexUpload up{};
        up.dstImg = &img;
        up.width = w;
        up.height = h;
        if (!createGpuBuffer(allocator, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, false, up.staging)) {
            return false;
        }
        std::memcpy(up.staging.allocInfo.pMappedData, rgba, static_cast<size_t>(bytes));
        vmaFlushAllocation(allocator, up.staging.allocation, 0, bytes);
        pendingUploads.push_back(up);
        return true;
    };

    const uint8_t whitePixel[4] = {255u, 255u, 255u, 255u};
    if (!enqueueTexUpload(whiteFallbackImg, 1u, 1u, whitePixel)) {
        for (auto &u : pendingUploads) destroyGpuBuffer(allocator, u.staging);
        return fail(ExitCode::DeviceOrInternalError, "Failed to create 1x1 white fallback texture.");
    }

    std::array<VkImageView, kMaxSceneTextures> texSlotViews{};
    texSlotViews.fill(whiteFallbackImg.view);
    uploadedTextures.resize(scene.textures.size());
    for (size_t i = 0; i < scene.textures.size(); ++i) {
        const auto &t = scene.textures[i];
        if (t.id >= kMaxSceneTextures) continue;
        if (!enqueueTexUpload(uploadedTextures[i], t.width, t.height, t.rgba8.data())) {
            for (auto &u : pendingUploads) destroyGpuBuffer(allocator, u.staging);
            return fail(ExitCode::DeviceOrInternalError, "Failed to stage scene texture id=" + std::to_string(t.id));
        }
        texSlotViews[t.id] = uploadedTextures[i].view;
    }

    // Submit one-time texture upload batch.
    {
        vkResetFences(device, 1, &fence);
        vkResetCommandBuffer(commandBuffer, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(commandBuffer, &bi) != VK_SUCCESS) {
            for (auto &u : pendingUploads) destroyGpuBuffer(allocator, u.staging);
            return fail(ExitCode::DeviceOrInternalError, "vkBeginCommandBuffer failed for texture upload.");
        }
        for (const auto &u : pendingUploads) {
            cmdImageBarrier(commandBuffer, *u.dstImg,
                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, VK_ACCESS_TRANSFER_WRITE_BIT);
            VkBufferImageCopy region{};
            region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            region.imageSubresource.layerCount = 1;
            region.imageExtent = {u.width, u.height, 1};
            vkCmdCopyBufferToImage(commandBuffer, u.staging.buffer, u.dstImg->image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            cmdImageBarrier(commandBuffer, *u.dstImg,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        }
        if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS) {
            for (auto &u : pendingUploads) destroyGpuBuffer(allocator, u.staging);
            return fail(ExitCode::DeviceOrInternalError, "vkEndCommandBuffer failed for texture upload.");
        }
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &commandBuffer;
        if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS ||
            vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ull) != VK_SUCCESS) {
            for (auto &u : pendingUploads) destroyGpuBuffer(allocator, u.staging);
            return fail(ExitCode::DeviceOrInternalError, "Texture upload submit/wait failed.");
        }
        for (auto &u : pendingUploads) destroyGpuBuffer(allocator, u.staging);
        pendingUploads.clear();
    }

    // Step 7: Create G-buffer & compute output images + staging/uniform/stats buffers.
    const VkImageUsageFlags gbufColorUsage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags gbufDepthUsage =
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageUsageFlags storageOutUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    if (!createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_D32_SFLOAT, gbufDepthUsage, VK_IMAGE_ASPECT_DEPTH_BIT, depthImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, gbufColorUsage, VK_IMAGE_ASPECT_COLOR_BIT, albedoImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, normalRoughImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R32_UINT, gbufColorUsage, VK_IMAGE_ASPECT_COLOR_BIT, matIdImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, finalImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, sunVisImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, normalPrevImg) ||
        !createGpuImage(device, allocator, renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, depthPrevImg) ||
        !createGpuImage(device, allocator, enableLinearLocal ? renderW : 1u, enableLinearLocal ? renderH : 1u,
                        VK_FORMAT_R32G32B32A32_SFLOAT, storageOutUsage, VK_IMAGE_ASPECT_COLOR_BIT, localDirectImg)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to create M1c G-buffer or compute output images.");
    }

    const VkDeviceSize pixelCount = static_cast<VkDeviceSize>(renderW) * static_cast<VkDeviceSize>(renderH);
    const VkDeviceSize rgbaBytes = pixelCount * 4ull;
    const VkDeviceSize linearLocalBytes = enableLinearLocal ? (pixelCount * 4ull * sizeof(float)) : 16ull;
    const VkDeviceSize scalar4Bytes = pixelCount * 4ull;
    const uint32_t clusterGridX = (renderW + kHybridClusterTileSize - 1u) / kHybridClusterTileSize;
    const uint32_t clusterGridY = (renderH + kHybridClusterTileSize - 1u) / kHybridClusterTileSize;
    const uint32_t clusterTotalCount = std::max<uint32_t>(clusterGridX * clusterGridY * kHybridClusterGridZ, 1u);
    const VkDeviceSize localLightsBufBytes = static_cast<VkDeviceSize>(kHybridMaxActiveLights) * sizeof(HybridLocalLight);
    size_t maxSceneLightsEstimate = scene.initialLights.size();
    for (const auto &ev : scene.events) {
        if (ev.op == "light.upsert") ++maxSceneLightsEstimate;
    }
    const uint32_t maxPreTruncLightsCap =
        static_cast<uint32_t>(std::max<size_t>(maxSceneLightsEstimate, kHybridMaxActiveLights));
    const VkDeviceSize allLocalLightsBufBytes =
        static_cast<VkDeviceSize>(maxPreTruncLightsCap) * sizeof(HybridLocalLight);
    const uint32_t maxProbeRecords = std::max<uint32_t>(maxPreTruncLightsCap, 16u);
    const VkDeviceSize probeDiagBufBytes =
        sizeof(HybridProbePixelHeader) + static_cast<VkDeviceSize>(maxProbeRecords) * sizeof(HybridProbeLightRecord);
    const VkDeviceSize clusterGridBufBytes = static_cast<VkDeviceSize>(clusterTotalCount) * sizeof(HybridCluster);
    const VkDeviceSize tileMaskBufBytes =
        static_cast<VkDeviceSize>(std::max<uint32_t>(clusterGridX * clusterGridY, 1u)) * sizeof(uint32_t);
    const VkDeviceSize visCacheBufBytes = kHybridVisCacheBytes;

    if (!createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingFinal) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingAlbedo) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingNormal) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingSunVis) ||
        !createGpuBuffer(allocator, rgbaBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingDepthPrev) ||
        !createGpuBuffer(allocator, scalar4Bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingDepthF32) ||
        !createGpuBuffer(allocator, scalar4Bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingMatId) ||
        !createGpuBuffer(allocator, linearLocalBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingLocalDirect) ||
        !createGpuBuffer(allocator, sizeof(ReplayLightingUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, uboBuf) ||
        !createGpuBuffer(allocator, kStatsBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, rayStatsBuf) ||
        !createGpuBuffer(allocator, localLightsBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, localLightsBuf) ||
        !createGpuBuffer(allocator, allLocalLightsBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, allLocalLightsBuf) ||
        !createGpuBuffer(allocator, probeDiagBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, probeDiagBuf) ||
        !createGpuBuffer(allocator, sizeof(HybridReplayDiagUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, false, diagUboBuf) ||
        !createGpuBuffer(allocator, clusterGridBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, false, clusterGridBuf) ||
        !createGpuBuffer(allocator, sizeof(HybridClusterUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, false, clusterUboBuf) ||
        !createGpuBuffer(allocator, sizeof(HybridLocalLightStats), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, localLightStatsBuf) ||
        !createGpuBuffer(allocator, tileMaskBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, false, tileActiveSliceMaskBuf) ||
        !createGpuBuffer(allocator, visCacheBufBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, false, visCacheBuf)) {
        return fail(ExitCode::DeviceOrInternalError, "Failed to create staging/uniform/stats/local-light/cache buffers.");
    }

    if (config.ddgi) {
        const auto maxSections = scene.initialSections.size() +
            std::count_if(scene.events.begin(), scene.events.end(), [](const auto &e) { return e.op == "section.patch"; });
        const VkDeviceSize atlasBytes = 4ull * DdgiGrid::count * DdgiGrid::probeBytes;
        const VkDeviceSize tableBytes = std::max<size_t>(1, maxSections) * 2 * sizeof(VkDeviceAddress);
        const VkDeviceSize indirectBytes = pixelCount * sizeof(glm::vec4);
        if (std::max({atlasBytes, tableBytes, indirectBytes}) > props2.properties.limits.maxStorageBufferRange ||
            props2.properties.limits.maxPerStageDescriptorSamplers < kMaxSceneTextures + 4) {
            return fail(ExitCode::BlockedCapability, "Insufficient storage buffer range or samplers for DDGI.");
        }
        if (!createGpuBuffer(allocator, tableBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, sectionAddresses) ||
            !createGpuBuffer(allocator, sizeof(DdgiGrid::Frame), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, false, gridFrame) ||
            !createGpuBuffer(allocator, atlasBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, false, atlas) ||
            !createGpuBuffer(allocator, indirectBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             false, false, indirect) ||
            !createGpuBuffer(allocator, indirectBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true, stagingIndirect)) {
            return fail(ExitCode::DeviceOrInternalError, "Failed to allocate DDGI resources.");
        }
    }

    // Zero-initialize device-local visibility cache (1 MiB) and tile active-slice mask once at replay start.
    {
        vkResetFences(device, 1, &fence);
        vkResetCommandBuffer(commandBuffer, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(commandBuffer, &bi) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkBeginCommandBuffer failed for visCache zero-clear.");
        }
        vkCmdFillBuffer(commandBuffer, tileActiveSliceMaskBuf.buffer, 0, tileMaskBufBytes, 0u);
        vkCmdFillBuffer(commandBuffer, visCacheBuf.buffer, 0, visCacheBufBytes, 0u);
        VkBufferMemoryBarrier clearBarriers[2]{};
        clearBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        clearBarriers[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        clearBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        clearBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        clearBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        clearBarriers[0].buffer = tileActiveSliceMaskBuf.buffer;
        clearBarriers[0].offset = 0;
        clearBarriers[0].size = tileMaskBufBytes;
        clearBarriers[1] = clearBarriers[0];
        clearBarriers[1].buffer = visCacheBuf.buffer;
        clearBarriers[1].size = visCacheBufBytes;
        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 2, clearBarriers, 0, nullptr);
        if (vkEndCommandBuffer(commandBuffer) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkEndCommandBuffer failed for visCache zero-clear.");
        }
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &commandBuffer;
        if (vkQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS ||
            vkWaitForFences(device, 1, &fence, VK_TRUE, 10'000'000'000ull) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "visCache zero-clear submit/wait failed.");
        }
    }

    // Step 8: RenderPass & Framebuffer.
    VkAttachmentDescription attachments[4]{};
    attachments[0].format = VK_FORMAT_R8G8B8A8_UNORM;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    attachments[1] = attachments[0];
    attachments[1].format = VK_FORMAT_R16G16B16A16_SFLOAT;
    attachments[2] = attachments[0];
    attachments[2].format = VK_FORMAT_R32_UINT;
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
        return fail(ExitCode::DeviceOrInternalError, "vkCreateRenderPass failed for M1c G-buffer.");
    }

    VkImageView fbViews[4] = {albedoImg.view, normalRoughImg.view, matIdImg.view, depthImg.view};
    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = gbufferRenderPass;
    fbInfo.attachmentCount = 4;
    fbInfo.pAttachments = fbViews;
    fbInfo.width = renderW;
    fbInfo.height = renderH;
    fbInfo.layers = 1;
    if (vkCreateFramebuffer(device, &fbInfo, nullptr, &gbufferFramebuffer) != VK_SUCCESS) {
        return fail(ExitCode::DeviceOrInternalError, "vkCreateFramebuffer failed for M1c G-buffer.");
    }

    // Step 9: Descriptor layouts, descriptor pool, descriptor sets, shaders, pipelines.
    auto makeShaderMod = [&](const std::vector<uint32_t> &spv, VkShaderModule &mod) -> bool {
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = spv.size() * sizeof(uint32_t);
        ci.pCode = spv.data();
        return vkCreateShaderModule(device, &ci, nullptr, &mod) == VK_SUCCESS;
    };
    if (!makeShaderMod(gbufVertSpv, gbufVertMod) ||
        !makeShaderMod(gbufFragSpv, gbufFragMod) ||
        !makeShaderMod(shadowCompSpv, shadowCompMod) ||
        (isGamePipelineMode && !makeShaderMod(localGameSpv, localGameCompMod)) ||
        (isRefMode && !makeShaderMod(localRefSpv, localRefCompMod)) ||
        !makeShaderMod(cacheCommitSpv, cacheCommitMod) ||
        !makeShaderMod(clusterMarkCompSpv, clusterMarkCompMod) ||
        !makeShaderMod(clusterCompSpv, clusterCompMod) ||
        (config.ddgi && (!makeShaderMod(updateSpv, updateModule) || !makeShaderMod(resolveSpv, resolveModule)))) {
        return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateShaderModule failed for replay shaders.");
    }

    {
        VkDescriptorSetLayoutBinding gbufBinding{};
        gbufBinding.binding = 0;
        gbufBinding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        gbufBinding.descriptorCount = kMaxSceneTextures;
        gbufBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        if (config.ddgi) gbufBinding.stageFlags |= VK_SHADER_STAGE_COMPUTE_BIT;

        VkDescriptorSetLayoutCreateInfo gbufDsl{};
        gbufDsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        gbufDsl.bindingCount = 1;
        gbufDsl.pBindings = &gbufBinding;
        if (vkCreateDescriptorSetLayout(device, &gbufDsl, nullptr, &gbufDescLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorSetLayout failed for G-buffer textures.");
        }
    }

    {
        // Fixed contract for hybrid_cluster_mark.comp set 0 bindings 0..3.
        VkDescriptorSetLayoutBinding markBindings[4]{};
        markBindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        markBindings[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        markBindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        markBindings[3] = {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

        VkDescriptorSetLayoutCreateInfo markDsl{};
        markDsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        markDsl.bindingCount = 4;
        markDsl.pBindings = markBindings;
        if (vkCreateDescriptorSetLayout(device, &markDsl, nullptr, &clusterMarkDescLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorSetLayout failed for cluster mark.");
        }
    }

    {
        // Fixed contract for hybrid_light_cluster.comp set 0 bindings 0..4.
        VkDescriptorSetLayoutBinding clusterBindings[5]{};
        clusterBindings[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        clusterBindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        clusterBindings[2] = {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        clusterBindings[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        clusterBindings[4] = {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

        VkDescriptorSetLayoutCreateInfo clusterDsl{};
        clusterDsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        clusterDsl.bindingCount = 5;
        clusterDsl.pBindings = clusterBindings;
        if (vkCreateDescriptorSetLayout(device, &clusterDsl, nullptr, &clusterDescLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorSetLayout failed for light clustering.");
        }
    }

    {
        VkDescriptorSetLayoutBinding compBindings[24]{};
        compBindings[0] = {0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[3] = {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[4] = {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[5] = {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[6] = {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[7] = {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[8] = {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[9] = {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[10] = {10, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[11] = {11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[12] = {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[13] = {13, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[14] = {14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[15] = {15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        for (uint32_t i = 16; i < 20; ++i) {
            compBindings[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        compBindings[20] = {20, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[21] = {21, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[22] = {22, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        compBindings[23] = {23, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};

        VkDescriptorSetLayoutCreateInfo compDsl{};
        compDsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        compDsl.bindingCount = 24;
        compDsl.pBindings = compBindings;
        if (vkCreateDescriptorSetLayout(device, &compDsl, nullptr, &compDescLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorSetLayout failed for compute.");
        }
    }

    {
        VkDescriptorPoolSize poolSizes[5] = {
            {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxSceneTextures + 6u},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 5},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 17},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 5},
        };
        VkDescriptorPoolCreateInfo dpInfo{};
        dpInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpInfo.maxSets = 4;
        dpInfo.poolSizeCount = 5;
        dpInfo.pPoolSizes = poolSizes;
        if (vkCreateDescriptorPool(device, &dpInfo, nullptr, &descPool) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreateDescriptorPool failed.");
        }

        VkDescriptorSetLayout layouts[4] = {gbufDescLayout, clusterMarkDescLayout, clusterDescLayout, compDescLayout};
        VkDescriptorSet sets[4] = {};
        VkDescriptorSetAllocateInfo dsAlloc{};
        dsAlloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsAlloc.descriptorPool = descPool;
        dsAlloc.descriptorSetCount = 4;
        dsAlloc.pSetLayouts = layouts;
        if (vkAllocateDescriptorSets(device, &dsAlloc, sets) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkAllocateDescriptorSets failed.");
        }
        gbufDescSet = sets[0];
        clusterMarkDescSet = sets[1];
        clusterDescSet = sets[2];
        compDescSet = sets[3];
    }

    // Write G-buffer texture array descriptor set (all 64 slots valid, unused slots -> 1x1 white fallback).
    {
        std::array<VkDescriptorImageInfo, kMaxSceneTextures> texInfos{};
        for (uint32_t i = 0; i < kMaxSceneTextures; ++i) {
            texInfos[i] = {texSampler, texSlotViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        }
        VkWriteDescriptorSet texWrite{};
        texWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        texWrite.dstSet = gbufDescSet;
        texWrite.dstBinding = 0;
        texWrite.dstArrayElement = 0;
        texWrite.descriptorCount = kMaxSceneTextures;
        texWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        texWrite.pImageInfo = texInfos.data();
        vkUpdateDescriptorSets(device, 1, &texWrite, 0, nullptr);
    }

    // Write static cluster-mark descriptor set (bindings 0..3).
    {
        VkDescriptorImageInfo markDepthInfo{nearestSampler, depthImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo markMatInfo{nearestSampler, matIdImg.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo tileMaskInfo{tileActiveSliceMaskBuf.buffer, 0, tileMaskBufBytes};
        VkDescriptorBufferInfo clusterUboInfo{clusterUboBuf.buffer, 0, sizeof(HybridClusterUBO)};

        VkWriteDescriptorSet mWrites[4]{};
        mWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterMarkDescSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &markDepthInfo, nullptr, nullptr};
        mWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterMarkDescSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &markMatInfo, nullptr, nullptr};
        mWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterMarkDescSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &tileMaskInfo, nullptr};
        mWrites[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterMarkDescSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &clusterUboInfo, nullptr};
        vkUpdateDescriptorSets(device, 4, mWrites, 0, nullptr);
    }

    // Write static light-clustering descriptor set (bindings 0..4).
    {
        VkDescriptorBufferInfo localLightsInfo{localLightsBuf.buffer, 0, localLightsBufBytes};
        VkDescriptorBufferInfo clusterGridInfo{clusterGridBuf.buffer, 0, clusterGridBufBytes};
        VkDescriptorBufferInfo clusterUboInfo{clusterUboBuf.buffer, 0, sizeof(HybridClusterUBO)};
        VkDescriptorBufferInfo localStatsInfo{localLightStatsBuf.buffer, 0, sizeof(HybridLocalLightStats)};
        VkDescriptorBufferInfo tileMaskInfo{tileActiveSliceMaskBuf.buffer, 0, tileMaskBufBytes};

        VkWriteDescriptorSet cWrites[5]{};
        cWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterDescSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &localLightsInfo, nullptr};
        cWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterDescSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &clusterGridInfo, nullptr};
        cWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterDescSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &clusterUboInfo, nullptr};
        cWrites[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterDescSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &localStatsInfo, nullptr};
        cWrites[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, clusterDescSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &tileMaskInfo, nullptr};
        vkUpdateDescriptorSets(device, 5, cWrites, 0, nullptr);
    }

    // Write static compute descriptor bindings 1..15 (binding 0 TLAS updated dynamically whenever TLAS is built/resized).
    {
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
        VkDescriptorBufferInfo statsBufInfo{rayStatsBuf.buffer, 0, kStatsBytes};
        VkDescriptorBufferInfo uboBufInfo{uboBuf.buffer, 0, sizeof(ReplayLightingUniforms)};
        VkDescriptorBufferInfo localLightsInfo{localLightsBuf.buffer, 0, localLightsBufBytes};
        VkDescriptorBufferInfo clusterGridInfo{clusterGridBuf.buffer, 0, clusterGridBufBytes};
        VkDescriptorBufferInfo clusterUboInfo{clusterUboBuf.buffer, 0, sizeof(HybridClusterUBO)};
        VkDescriptorBufferInfo localStatsInfo{localLightStatsBuf.buffer, 0, sizeof(HybridLocalLightStats)};
        VkDescriptorBufferInfo visCacheInfo{visCacheBuf.buffer, 0, visCacheBufBytes};

        VkWriteDescriptorSet writes[15]{};
        for (int i = 0; i < 4; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = compDescSet;
            writes[i].dstBinding = static_cast<uint32_t>(1 + i);
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &sampledInfos[i];
        }
        for (int i = 0; i < 4; ++i) {
            writes[4 + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[4 + i].dstSet = compDescSet;
            writes[4 + i].dstBinding = static_cast<uint32_t>(5 + i);
            writes[4 + i].descriptorCount = 1;
            writes[4 + i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[4 + i].pImageInfo = &storageInfos[i];
        }
        writes[8] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &statsBufInfo, nullptr};
        writes[9] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 10, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboBufInfo, nullptr};
        writes[10] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 11, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &localLightsInfo, nullptr};
        writes[11] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 12, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &clusterGridInfo, nullptr};
        writes[12] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 13, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &clusterUboInfo, nullptr};
        writes[13] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 14, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &localStatsInfo, nullptr};
        writes[14] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 15, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &visCacheInfo, nullptr};

        vkUpdateDescriptorSets(device, 15, writes, 0, nullptr);

        // Binding 19 also exists in the baseline lighting pipeline. Keep the
        // descriptors valid when DDGI is off without allocating a probe atlas.
        const GpuBuffer *buffers[] = {&sectionAddresses, &gridFrame, &atlas, &indirect};
        for (uint32_t i = 0; i < 4; ++i) {
            const auto &buf = config.ddgi ? *buffers[i] : localLightsBuf;
            VkDescriptorBufferInfo info{buf.buffer, 0, buf.size};
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 16u + i,
                                       0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &info, nullptr};
            vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
        }

        VkDescriptorImageInfo localDirectImgInfo{VK_NULL_HANDLE, localDirectImg.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo allLightsInfo{allLocalLightsBuf.buffer, 0, allLocalLightsBufBytes};
        VkDescriptorBufferInfo probeDiagInfo{probeDiagBuf.buffer, 0, probeDiagBufBytes};
        VkDescriptorBufferInfo diagUboInfo{diagUboBuf.buffer, 0, sizeof(HybridReplayDiagUBO)};
        VkWriteDescriptorSet diagWrites[4]{};
        diagWrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 20, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &localDirectImgInfo, nullptr, nullptr};
        diagWrites[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 21, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &allLightsInfo, nullptr};
        diagWrites[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 22, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &probeDiagInfo, nullptr};
        diagWrites[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, compDescSet, 23, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &diagUboInfo, nullptr};
        vkUpdateDescriptorSets(device, 4, diagWrites, 0, nullptr);
    }

    // Create Graphics Pipeline.
    {
        VkPushConstantRange gbufPushRange{};
        gbufPushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
        gbufPushRange.offset = 0;
        gbufPushRange.size = sizeof(ReplayGBufferPushConstants);

        VkPipelineLayoutCreateInfo gbufPlInfo{};
        gbufPlInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        gbufPlInfo.setLayoutCount = 1;
        gbufPlInfo.pSetLayouts = &gbufDescLayout;
        gbufPlInfo.pushConstantRangeCount = 1;
        gbufPlInfo.pPushConstantRanges = &gbufPushRange;
        if (vkCreatePipelineLayout(device, &gbufPlInfo, nullptr, &gbufPipeLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed for M1c G-buffer.");
        }

        VkVertexInputBindingDescription vBind{};
        vBind.binding = 0;
        vBind.stride = rlscene_v1::kVertexStrideBytes;
        vBind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

        using V = rlscene_v1::RlSceneVertex;
        VkVertexInputAttributeDescription vAttrs[9]{};
        vAttrs[0] = {0, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(V, pos))};
        vAttrs[1] = {1, 0, VK_FORMAT_R32G32B32_SFLOAT, static_cast<uint32_t>(offsetof(V, normal))};
        vAttrs[2] = {2, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<uint32_t>(offsetof(V, uv))};
        vAttrs[3] = {3, 0, VK_FORMAT_R32_UINT, static_cast<uint32_t>(offsetof(V, colorRgba8))};
        vAttrs[4] = {4, 0, VK_FORMAT_R32_UINT, static_cast<uint32_t>(offsetof(V, textureId))};
        vAttrs[5] = {5, 0, VK_FORMAT_R32_UINT, static_cast<uint32_t>(offsetof(V, materialId))};
        vAttrs[6] = {6, 0, VK_FORMAT_R32_UINT, static_cast<uint32_t>(offsetof(V, packedFlags))};
        vAttrs[7] = {7, 0, VK_FORMAT_R32_SFLOAT, static_cast<uint32_t>(offsetof(V, roughness))};
        vAttrs[8] = {8, 0, VK_FORMAT_R32_SFLOAT, static_cast<uint32_t>(offsetof(V, emission))};

        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &vBind;
        vertexInput.vertexAttributeDescriptionCount = 9;
        vertexInput.pVertexAttributeDescriptions = vAttrs;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly{};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkViewport viewport{0.0f, 0.0f, static_cast<float>(renderW), static_cast<float>(renderH), 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {renderW, renderH}};
        VkPipelineViewportStateCreateInfo viewportState{};
        viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportState.viewportCount = 1;
        viewportState.pViewports = &viewport;
        viewportState.scissorCount = 1;
        viewportState.pScissors = &scissor;

        VkPipelineRasterizationStateCreateInfo rasterizer{};
        rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
        rasterizer.cullMode = VK_CULL_MODE_NONE; // Paired with `if (!gl_FrontFacing) N = -N;` in m1c_gbuffer.frag
        rasterizer.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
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
            return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateGraphicsPipelines failed for M1c G-buffer.");
        }
    }

    // Create Compute Pipelines (cluster mark + light clustering + lighting/shadow Ray Query).
    {
        VkPipelineLayoutCreateInfo markPlInfo{};
        markPlInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        markPlInfo.setLayoutCount = 1;
        markPlInfo.pSetLayouts = &clusterMarkDescLayout;
        if (vkCreatePipelineLayout(device, &markPlInfo, nullptr, &clusterMarkPipeLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed for cluster mark.");
        }

        VkComputePipelineCreateInfo markPipeInfo{};
        markPipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        markPipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        markPipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        markPipeInfo.stage.module = clusterMarkCompMod;
        markPipeInfo.stage.pName = "main";
        markPipeInfo.layout = clusterMarkPipeLayout;
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &markPipeInfo, nullptr, &clusterMarkPipeline) != VK_SUCCESS) {
            return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateComputePipelines failed for hybrid_cluster_mark.");
        }

        VkPipelineLayoutCreateInfo clusterPlInfo{};
        clusterPlInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        clusterPlInfo.setLayoutCount = 1;
        clusterPlInfo.pSetLayouts = &clusterDescLayout;
        if (vkCreatePipelineLayout(device, &clusterPlInfo, nullptr, &clusterPipeLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed for light clustering.");
        }

        VkComputePipelineCreateInfo clusterPipeInfo{};
        clusterPipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        clusterPipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        clusterPipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        clusterPipeInfo.stage.module = clusterCompMod;
        clusterPipeInfo.stage.pName = "main";
        clusterPipeInfo.layout = clusterPipeLayout;
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &clusterPipeInfo, nullptr, &clusterPipeline) != VK_SUCCESS) {
            return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateComputePipelines failed for hybrid_light_cluster.");
        }

        VkPipelineLayoutCreateInfo compPlInfo{};
        compPlInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        VkDescriptorSetLayout layouts[] = {compDescLayout, gbufDescLayout};
        compPlInfo.setLayoutCount = config.ddgi ? 2 : 1;
        compPlInfo.pSetLayouts = layouts;
        if (vkCreatePipelineLayout(device, &compPlInfo, nullptr, &compPipeLayout) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkCreatePipelineLayout failed for M1c compute.");
        }

        VkComputePipelineCreateInfo compPipeInfo{};
        compPipeInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        compPipeInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        compPipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compPipeInfo.stage.module = shadowCompMod;
        compPipeInfo.stage.pName = "main";
        compPipeInfo.layout = compPipeLayout;
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &compPipeline) != VK_SUCCESS) {
            return fail(ExitCode::ShaderOrInterfaceMismatch, "vkCreateComputePipelines failed for m1c_sun_shadow.");
        }
        compPipeInfo.stage.module = cacheCommitMod;
        if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &cacheCommitPipeline) != VK_SUCCESS)
            return fail(ExitCode::ShaderOrInterfaceMismatch, "Failed to create visibility cache commit pipeline.");
        if (isGamePipelineMode) {
            compPipeInfo.stage.module = localGameCompMod;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &localGamePipeline) != VK_SUCCESS)
                return fail(ExitCode::ShaderOrInterfaceMismatch, "Failed to create replay_local_game pipeline.");
        }
        if (isRefMode) {
            compPipeInfo.stage.module = localRefCompMod;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &localRefPipeline) != VK_SUCCESS)
                return fail(ExitCode::ShaderOrInterfaceMismatch, "Failed to create replay_local_reference pipeline.");
        }
        if (config.ddgi) {
            compPipeInfo.stage.module = updateModule;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &updatePipeline) != VK_SUCCESS)
                return fail(ExitCode::ShaderOrInterfaceMismatch, "Failed to create DDGI update pipeline.");
            compPipeInfo.stage.module = resolveModule;
            if (vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compPipeInfo, nullptr, &resolvePipeline) != VK_SUCCESS)
                return fail(ExitCode::ShaderOrInterfaceMismatch, "Failed to create DDGI resolve pipeline.");
        }
    }

    // Step 10: Helpers for per-section GPU buffers/BLAS and dynamic camera-relative TLAS.
    auto uploadSectionToGpu = [&](const std::string &secId,
                                  const std::array<double, 3> &originBlocks,
                                  const std::vector<rlscene_v1::RlSceneVertex> &verts,
                                  const std::vector<uint32_t> &indices,
                                  GpuSection &outSec) -> bool {
        outSec = GpuSection{};
        outSec.id = secId;
        outSec.originBlocks = originBlocks;
        outSec.vertexCount = static_cast<uint32_t>(verts.size());
        outSec.indexCount = static_cast<uint32_t>(indices.size());
        outSec.triangleCount = outSec.indexCount / 3u;
        if (outSec.triangleCount == 0u || outSec.vertexCount == 0u) {
            outSec.blasBuilt = true;
            return true;
        }

        const VkDeviceSize vbSize = static_cast<VkDeviceSize>(verts.size()) * sizeof(rlscene_v1::RlSceneVertex);
        const VkDeviceSize ibSize = static_cast<VkDeviceSize>(indices.size()) * sizeof(uint32_t);
        const VkBufferUsageFlags vbUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                           VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        const VkBufferUsageFlags ibUsage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                           VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;

        if (!createGpuBuffer(allocator, vbSize, vbUsage, true, false, outSec.vertexBuf) ||
            !createGpuBuffer(allocator, ibSize, ibUsage, true, false, outSec.indexBuf)) {
            destroySectionResources(outSec);
            return false;
        }
        std::memcpy(outSec.vertexBuf.allocInfo.pMappedData, verts.data(), static_cast<size_t>(vbSize));
        std::memcpy(outSec.indexBuf.allocInfo.pMappedData, indices.data(), static_cast<size_t>(ibSize));
        vmaFlushAllocation(allocator, outSec.vertexBuf.allocation, 0, vbSize);
        vmaFlushAllocation(allocator, outSec.indexBuf.allocation, 0, ibSize);

        outSec.vertexBufAddr = getBufferAddress(device, outSec.vertexBuf.buffer);
        outSec.indexBufAddr = getBufferAddress(device, outSec.indexBuf.buffer);

        VkAccelerationStructureGeometryTrianglesDataKHR triData{};
        triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        triData.vertexData.deviceAddress = outSec.vertexBufAddr;
        triData.vertexStride = rlscene_v1::kVertexStrideBytes;
        triData.maxVertex = outSec.vertexCount - 1u;
        triData.indexType = VK_INDEX_TYPE_UINT32;
        triData.indexData.deviceAddress = outSec.indexBufAddr;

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

        const uint32_t primCount = outSec.triangleCount;
        VkAccelerationStructureBuildSizesInfoKHR sizeInfo{};
        sizeInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(device,
                                                VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                &blasBuildInfo,
                                                &primCount,
                                                &sizeInfo);

        outSec.blasBuildScratchSize = sizeInfo.buildScratchSize;
        if (!createGpuBuffer(allocator,
                             sizeInfo.accelerationStructureSize,
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                             false,
                             false,
                             outSec.blasBuf)) {
            destroySectionResources(outSec);
            return false;
        }

        VkAccelerationStructureCreateInfoKHR ci{};
        ci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        ci.buffer = outSec.blasBuf.buffer;
        ci.size = sizeInfo.accelerationStructureSize;
        ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (vkCreateAccelerationStructureKHR(device, &ci, nullptr, &outSec.blas) != VK_SUCCESS) {
            destroySectionResources(outSec);
            return false;
        }

        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
        addrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrInfo.accelerationStructure = outSec.blas;
        outSec.blasDeviceAddr = vkGetAccelerationStructureDeviceAddressKHR(device, &addrInfo);
        outSec.blasBuilt = false;
        return true;
    };

    auto ensureBlasScratch = [&](VkDeviceSize requiredSize) -> bool {
        const VkDeviceSize needed = requiredSize + scratchAlignment;
        if (blasScratchBuf.buffer != VK_NULL_HANDLE && blasScratchBuf.size >= needed) {
            return true;
        }
        destroyGpuBuffer(allocator, blasScratchBuf);
        const VkDeviceSize allocSize = std::max<VkDeviceSize>(needed, 1024ull * 1024ull + scratchAlignment);
        return createGpuBuffer(allocator,
                               allocSize,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                               false,
                               false,
                               blasScratchBuf);
    };

    bool tlasDescriptorDirty = true;
    auto ensureTlasCapacity = [&](uint32_t neededInstances) -> bool {
        const uint32_t minCap = std::max<uint32_t>(neededInstances, 1u);
        if (tlas != VK_NULL_HANDLE && tlasInstanceCapacity >= minCap) {
            return true;
        }
        if (tlas != VK_NULL_HANDLE) {
            vkDestroyAccelerationStructureKHR(device, tlas, nullptr);
            tlas = VK_NULL_HANDLE;
        }
        destroyGpuBuffer(allocator, tlasScratchBuf);
        destroyGpuBuffer(allocator, tlasBuf);
        destroyGpuBuffer(allocator, instanceBuf);

        const uint32_t newCap = std::max<uint32_t>(minCap, std::max<uint32_t>(4u, tlasInstanceCapacity * 2u));
        const VkDeviceSize instBufSize = static_cast<VkDeviceSize>(newCap) * sizeof(VkAccelerationStructureInstanceKHR);
        if (!createGpuBuffer(allocator,
                             instBufSize,
                             VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                 VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR,
                             true,
                             false,
                             instanceBuf)) {
            return false;
        }

        VkAccelerationStructureGeometryInstancesDataKHR instData{};
        instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        instData.arrayOfPointers = VK_FALSE;
        instData.data.deviceAddress = getBufferAddress(device, instanceBuf.buffer);

        VkAccelerationStructureGeometryKHR tlasGeom{};
        tlasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        tlasGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        tlasGeom.geometry.instances = instData;

        VkAccelerationStructureBuildGeometryInfoKHR tlasBuild{};
        tlasBuild.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        tlasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        tlasBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        tlasBuild.geometryCount = 1;
        tlasBuild.pGeometries = &tlasGeom;

        VkAccelerationStructureBuildSizesInfoKHR tlasSizes{};
        tlasSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        vkGetAccelerationStructureBuildSizesKHR(device,
                                                VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                                &tlasBuild,
                                                &newCap,
                                                &tlasSizes);

        if (!createGpuBuffer(allocator,
                             tlasSizes.accelerationStructureSize,
                             VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                             false,
                             false,
                             tlasBuf) ||
            !createGpuBuffer(allocator,
                             tlasSizes.buildScratchSize + scratchAlignment,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                             false,
                             false,
                             tlasScratchBuf)) {
            return false;
        }

        VkAccelerationStructureCreateInfoKHR tlasCi{};
        tlasCi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        tlasCi.buffer = tlasBuf.buffer;
        tlasCi.size = tlasSizes.accelerationStructureSize;
        tlasCi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        if (vkCreateAccelerationStructureKHR(device, &tlasCi, nullptr, &tlas) != VK_SUCCESS) {
            return false;
        }

        tlasInstanceCapacity = newCap;
        tlasDescriptorDirty = true;
        return true;
    };

    // Step 11: Construct initial CPU state at fStart (applying any events with ev.frame < fStart).
    struct ActiveCpuSection {
        std::string id;
        std::array<double, 3> originBlocks{0.0, 0.0, 0.0};
        const std::vector<rlscene_v1::RlSceneVertex> *verts = nullptr;
        const std::vector<uint32_t> *indices = nullptr;
    };
    std::map<std::string, ActiveCpuSection> initialCpuSections;
    for (const auto &s : scene.initialSections) {
        initialCpuSections[s.id] = ActiveCpuSection{s.id, s.originBlocks, &s.vertices, &s.indices};
    }

    RlWeatherState weatherState = scene.manifest.weather;
    bool weatherRainOverridden = false;
    bool weatherSunDirOverridden = false;
    std::array<float, 3> weatherSunDir{0.51f, 0.56f, 0.65f};

    struct LightEpochRecord {
        std::array<double, 3> prevPos{0.0, 0.0, 0.0};
        std::array<float, 3> prevColor{0.0f, 0.0f, 0.0f};
        float prevRange = 0.0f;
        std::array<float, 3> prevDir{0.0f, 0.0f, 0.0f};
        uint16_t epochLo = 1u;
    };

    std::map<uint64_t, RlLocalLight> activeLights;
    std::unordered_map<uint64_t, LightEpochRecord> lightEpochs;
    auto applyLightUpsert = [&](const RlLocalLight &l) {
        auto it = lightEpochs.find(l.id);
        if (it == lightEpochs.end()) {
            lightEpochs.emplace(l.id, LightEpochRecord{l.position, l.color, l.range, l.direction, 1u});
        } else {
            auto &rec = it->second;
            const bool posChanged =
                std::fabs(rec.prevPos[0] - l.position[0]) > 1e-5 ||
                std::fabs(rec.prevPos[1] - l.position[1]) > 1e-5 ||
                std::fabs(rec.prevPos[2] - l.position[2]) > 1e-5;
            const bool colorChanged =
                std::fabs(rec.prevColor[0] - l.color[0]) > 1e-5f ||
                std::fabs(rec.prevColor[1] - l.color[1]) > 1e-5f ||
                std::fabs(rec.prevColor[2] - l.color[2]) > 1e-5f;
            const bool rangeChanged = std::fabs(rec.prevRange - l.range) > 1e-5f;
            const bool dirChanged =
                std::fabs(rec.prevDir[0] - l.direction[0]) > 1e-5f ||
                std::fabs(rec.prevDir[1] - l.direction[1]) > 1e-5f ||
                std::fabs(rec.prevDir[2] - l.direction[2]) > 1e-5f;
            if (posChanged || colorChanged || rangeChanged || dirChanged) {
                rec.epochLo = static_cast<uint16_t>(rec.epochLo + 1u);
                if (rec.epochLo == 0u) rec.epochLo = 1u;
                rec.prevPos = l.position;
                rec.prevColor = l.color;
                rec.prevRange = l.range;
                rec.prevDir = l.direction;
            }
        }
        activeLights[l.id] = l;
    };

    for (const auto &l : scene.initialLights) {
        applyLightUpsert(l);
    }
    std::set<uint64_t> prevFrameSelectedLightIds;
    uint32_t sceneVersion = 1u;

    size_t eventCursor = 0;
    while (eventCursor < scene.events.size() && scene.events[eventCursor].frame < fStart) {
        const auto &ev = scene.events[eventCursor++];
        if (ev.op == "section.remove") {
            initialCpuSections.erase(ev.sectionId);
            ++sceneVersion;
        } else if (ev.op == "section.patch") {
            std::array<double, 3> origin{0.0, 0.0, 0.0};
            auto it = initialCpuSections.find(ev.sectionId);
            if (ev.hasOriginBlocks) origin = ev.originBlocks;
            else if (it != initialCpuSections.end()) origin = it->second.originBlocks;
            initialCpuSections[ev.sectionId] = ActiveCpuSection{ev.sectionId, origin, &ev.vertices, &ev.indices};
            ++sceneVersion;
        } else if (ev.op == "weather.set") {
            if (ev.hasRain) {
                weatherState.rain = ev.rain;
                weatherRainOverridden = true;
            }
            if (ev.hasSunEnabled) weatherState.sunEnabled = ev.sunEnabled;
            if (ev.hasSunDirection) {
                weatherSunDir = ev.sunDirection;
                weatherSunDirOverridden = true;
            }
            if (ev.hasSkyType) weatherState.skyType = ev.skyType;
        } else if (ev.op == "light.upsert") {
            applyLightUpsert(ev.light);
        } else if (ev.op == "light.remove") {
            activeLights.erase(ev.lightId);
            prevFrameSelectedLightIds.erase(ev.lightId);
            lightEpochs.erase(ev.lightId);
            ++sceneVersion;
        }
        ++result.eventsApplied;
    }

    // Upload active sections at fStart to GPU.
    for (const auto &[id, cs] : initialCpuSections) {
        GpuSection gs{};
        if (!uploadSectionToGpu(cs.id, cs.originBlocks, *cs.verts, *cs.indices, gs)) {
            return fail(ExitCode::DeviceOrInternalError, "Failed to upload initial section '" + id + "' to GPU.");
        }
        gpuSections.emplace(id, std::move(gs));
    }

    // Reusable readback buffers on CPU for dumped frames.
    std::vector<uint8_t> finalRgba8, albedoRgba8, normalPrevRgba8, sunVisRgba8, depthPrevRgba8;
    std::vector<float> depthFloat32;
    std::vector<uint32_t> materialIds;

    // Step 12: Execute replay frame loop [fStart .. fEnd].
    const uint32_t totalFrames = fEnd - fStart + 1u;
    result.frameSummaries.reserve(totalFrames);
    result.timings.reserve(totalFrames);
    ReplayLightingUniforms previousLighting{};
    uint32_t previousSky = 0;

    for (uint32_t f = fStart; f <= fEnd; ++f) {
        const auto frIt = frameMap.find(f);
        if (frIt == frameMap.end()) {
            return fail(ExitCode::InvalidArgsOrScene, "Missing frame record for frame " + std::to_string(f));
        }
        const rlscene_v1::RlFrameRecord &frameRec = *frIt->second;
        const bool isDumpFrame = (dumpFrameSet.count(f) > 0);
        const auto cpuStart = std::chrono::steady_clock::now();

        // Apply all events.jsonl entries for frame f in seq order BEFORE rendering.
        bool sectionTopologyChanged = false;
        bool resetProbes = f == fStart || (frameRec.flags & rlscene_v1::kFrameFlagHistoryReset) != 0;
        bool localLightEvent = false;
        while (eventCursor < scene.events.size() && scene.events[eventCursor].frame == f) {
            const auto &ev = scene.events[eventCursor++];
            if (ev.op == "section.remove" || ev.op == "section.patch") {
                if (!sectionTopologyChanged) {
                    vkQueueWaitIdle(queue);
                    sectionTopologyChanged = true;
                }
                if (ev.op == "section.remove") {
                    auto it = gpuSections.find(ev.sectionId);
                    if (it != gpuSections.end()) {
                        destroySectionResources(it->second);
                        gpuSections.erase(it);
                    }
                } else {
                    std::array<double, 3> origin{0.0, 0.0, 0.0};
                    auto it = gpuSections.find(ev.sectionId);
                    if (ev.hasOriginBlocks) {
                        origin = ev.originBlocks;
                    } else if (it != gpuSections.end()) {
                        origin = it->second.originBlocks;
                    }
                    if (it != gpuSections.end()) {
                        destroySectionResources(it->second);
                        gpuSections.erase(it);
                    }
                    GpuSection newSec{};
                    if (!uploadSectionToGpu(ev.sectionId, origin, ev.vertices, ev.indices, newSec)) {
                        return fail(ExitCode::DeviceOrInternalError,
                                    "Failed to upload patched section '" + ev.sectionId + "' at frame " + std::to_string(f));
                    }
                    gpuSections.emplace(ev.sectionId, std::move(newSec));
                }
            } else if (ev.op == "weather.set") {
                if (ev.hasRain) {
                    weatherState.rain = ev.rain;
                    weatherRainOverridden = true;
                }
                if (ev.hasSunEnabled) weatherState.sunEnabled = ev.sunEnabled;
                if (ev.hasSunDirection) {
                    weatherSunDir = ev.sunDirection;
                    weatherSunDirOverridden = true;
                }
                if (ev.hasSkyType) weatherState.skyType = ev.skyType;
            } else if (ev.op == "light.upsert") {
                localLightEvent = true;
                applyLightUpsert(ev.light);
            } else if (ev.op == "light.remove") {
                localLightEvent = true;
                activeLights.erase(ev.lightId);
                prevFrameSelectedLightIds.erase(ev.lightId);
                lightEpochs.erase(ev.lightId);
                ++sceneVersion;
            }
            ++result.eventsApplied;
        }
        if (sectionTopologyChanged) {
            ++sceneVersion;
        }

        // Gather active non-empty sections and prepare camera-relative TLAS instances.
        std::vector<GpuSection *> activeNonEmpty;
        activeNonEmpty.reserve(gpuSections.size());
        VkDeviceSize maxBlasScratch = 0;
        uint64_t frameTriangleCount = 0;
        for (auto &[id, sec] : gpuSections) {
            if (sec.triangleCount > 0u) {
                activeNonEmpty.push_back(&sec);
                frameTriangleCount += sec.triangleCount;
                if (!sec.blasBuilt) {
                    maxBlasScratch = std::max(maxBlasScratch, sec.blasBuildScratchSize);
                }
            }
        }

        if (maxBlasScratch > 0 && !ensureBlasScratch(maxBlasScratch)) {
            return fail(ExitCode::DeviceOrInternalError, "Failed to allocate BLAS build scratch buffer.");
        }
        if (!ensureTlasCapacity(static_cast<uint32_t>(activeNonEmpty.size()))) {
            return fail(ExitCode::DeviceOrInternalError, "Failed to allocate TLAS buffers.");
        }
        if (tlasDescriptorDirty) {
            VkWriteDescriptorSetAccelerationStructureKHR asWrite{};
            asWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR;
            asWrite.accelerationStructureCount = 1;
            asWrite.pAccelerationStructures = &tlas;

            VkWriteDescriptorSet w{};
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.pNext = &asWrite;
            w.dstSet = compDescSet;
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
            tlasDescriptorDirty = false;
        }

        std::vector<VkAccelerationStructureInstanceKHR> tlasInstances;
        tlasInstances.reserve(activeNonEmpty.size());
        for (uint32_t idx = 0; idx < static_cast<uint32_t>(activeNonEmpty.size()); ++idx) {
            const GpuSection *sec = activeNonEmpty[idx];
            VkAccelerationStructureInstanceKHR inst{};
            inst.transform.matrix[0][0] = 1.0f;
            inst.transform.matrix[0][3] = static_cast<float>(sec->originBlocks[0] - frameRec.cameraPos[0]);
            inst.transform.matrix[1][1] = 1.0f;
            inst.transform.matrix[1][3] = static_cast<float>(sec->originBlocks[1] - frameRec.cameraPos[1]);
            inst.transform.matrix[2][2] = 1.0f;
            inst.transform.matrix[2][3] = static_cast<float>(sec->originBlocks[2] - frameRec.cameraPos[2]);
            inst.instanceCustomIndex = idx & 0xFFFFFFu;
            inst.mask = 0xFFu;
            inst.instanceShaderBindingTableRecordOffset = 0u;
            inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            inst.accelerationStructureReference = sec->blasDeviceAddr;
            tlasInstances.push_back(inst);
        }
        if (!tlasInstances.empty()) {
            const VkDeviceSize copyBytes = tlasInstances.size() * sizeof(VkAccelerationStructureInstanceKHR);
            std::memcpy(instanceBuf.allocInfo.pMappedData, tlasInstances.data(), static_cast<size_t>(copyBytes));
            vmaFlushAllocation(allocator, instanceBuf.allocation, 0, copyBytes);
        }

        // Compute camera matrices (proj * view) and upload frame uniforms.
        glm::mat4 viewMat(1.0f);
        glm::mat4 projMat(1.0f);
        std::memcpy(&viewMat[0][0], frameRec.cameraViewMat, 16u * sizeof(float));
        std::memcpy(&projMat[0][0], frameRec.cameraProjMat, 16u * sizeof(float));
        // .rlscene v1 stores canonical forward-Z [0, 1] projections on disk; convert to reverse-Z [1, 0] at render time.
        projMat = normalizeVulkanReverseZProj(projMat);
        if ((config.widthOverride > 0u || config.heightOverride > 0u) && frameRec.width > 0u && frameRec.height > 0u) {
            const float origAspect = static_cast<float>(frameRec.width) / static_cast<float>(frameRec.height);
            const float newAspect = static_cast<float>(renderW) / static_cast<float>(renderH);
            if (newAspect > 0.0f) {
                projMat[0][0] *= (origAspect / newAspect);
            }
        }
        const glm::mat4 viewProj = projMat * viewMat;
        const glm::mat4 invViewProj = glm::inverse(viewProj);

        const std::array<float, 3> rawSunDir = weatherSunDirOverridden
                                                   ? weatherSunDir
                                                   : std::array<float, 3>{frameRec.sunDirection[0],
                                                                          frameRec.sunDirection[1],
                                                                          frameRec.sunDirection[2]};
        glm::vec3 sunDirVec(rawSunDir[0], rawSunDir[1], rawSunDir[2]);
        const float sunDirLen = glm::length(sunDirVec);
        sunDirVec = (sunDirLen > 1e-6f) ? (sunDirVec / sunDirLen) : glm::vec3(0.0f, 1.0f, 0.0f);

        const bool frameSunFlag = (frameRec.flags & rlscene_v1::kFrameFlagSunEnabled) != 0u;
        const bool traceSunRays = (config.params.sunMode == "ray_query") &&
                                  weatherState.sunEnabled &&
                                  frameSunFlag &&
                                  !tlasInstances.empty();
        const float effectiveRain = weatherRainOverridden ? weatherState.rain : frameRec.rainGradient;
        const float effectiveExposure = frameRec.exposure * config.params.exposure;

        HybridDebugView debugViewEnum = HybridDebugView::Off;
        parseHybridDebugView(config.params.debugView, debugViewEnum);

        glm::ivec3 cellOrigin(0);
        glm::vec3 cellFrac(0.0f);
        splitCameraHalfCell(
            glm::dvec3(frameRec.cameraPos[0], frameRec.cameraPos[1], frameRec.cameraPos[2]),
            cellOrigin,
            cellFrac);

        ReplayLightingUniforms ubo{};
        ubo.invViewProj = invViewProj;
        ubo.sunDirAndIrradiance = glm::vec4(sunDirVec, config.params.sunIrradiance);
        ubo.params0 = glm::vec4(config.params.sunBias,
                                config.params.ambientScale,
                                effectiveExposure,
                                config.ddgi ? 1.0f : 0.0f);
        ubo.fogColorAndRain = glm::vec4(frameRec.fogColor[0],
                                        frameRec.fogColor[1],
                                        frameRec.fogColor[2],
                                        effectiveRain);
        ubo.flags[0] = renderW;
        ubo.flags[1] = renderH;
        ubo.flags[2] = traceSunRays ? 1u : 0u;
        ubo.flags[3] = static_cast<uint32_t>(debugViewEnum);
        ubo.cameraCellOrigin[0] = cellOrigin.x;
        ubo.cameraCellOrigin[1] = cellOrigin.y;
        ubo.cameraCellOrigin[2] = cellOrigin.z;
        ubo.cameraCellOrigin[3] = static_cast<int32_t>(sceneVersion);
        ubo.cameraCellFrac[0] = cellFrac.x;
        ubo.cameraCellFrac[1] = cellFrac.y;
        ubo.cameraCellFrac[2] = cellFrac.z;
        ubo.cameraCellFrac[3] = config.params.softShadows ? kHybridSunHalfAngleRad : 0.0f;
        std::memcpy(uboBuf.allocInfo.pMappedData, &ubo, sizeof(ubo));
        vmaFlushAllocation(allocator, uboBuf.allocation, 0, sizeof(ubo));

        // Pack camera-relative active local lights:
        // 1) Pre-truncation full CPU active list (used by reference mode & full per-light diagnostics).
        // 2) Frustum-retained & 1024-capped global active list (used by legacy and game modes).
        const HybridFrustum frustum = HybridFrustum::extractVulkan(viewProj);
        struct CpuLightDiagInfo {
            uint64_t id = 0;
            RlLocalLight src{};
            HybridLocalLight gpu{};
            float luma = 0.0f;
            bool passedRangeAndLuma = false;
            bool passedFrustum = false;
            float cpuRankScore = 0.0f;
            int32_t cpuGlobalRank = -1;
            int32_t global1024Index = -1;
            int32_t preTruncIndex = -1;
            std::string globalDropReason = "none";
        };
        struct RankedLightCandidate {
            uint64_t id = 0;
            float score = 0.0f;
            HybridLocalLight gpu{};
            size_t diagIdx = 0;
        };
        std::vector<CpuLightDiagInfo> cpuLightDiags;
        cpuLightDiags.reserve(activeLights.size());
        std::vector<HybridLocalLight> allPreTruncLights;
        allPreTruncLights.reserve(activeLights.size());
        std::vector<RankedLightCandidate> lightCandidates;
        lightCandidates.reserve(activeLights.size());

        for (const auto &[id, l] : activeLights) {
            CpuLightDiagInfo diag{};
            diag.id = id;
            diag.src = l;
            const float luma = 0.2126f * l.color[0] + 0.7152f * l.color[1] + 0.0722f * l.color[2];
            diag.luma = luma;

            const glm::vec3 relPos(
                static_cast<float>(l.position[0] - frameRec.cameraPos[0]),
                static_cast<float>(l.position[1] - frameRec.cameraPos[1]),
                static_cast<float>(l.position[2] - frameRec.cameraPos[2]));
            const bool wasPrevSelected = (prevFrameSelectedLightIds.count(id) > 0u);
            float priorityBias = std::max(l.priorityBias, 0.0f);
            if (wasPrevSelected && (l.flags & kHybridLightFlagHeldPriority) == 0u && priorityBias < 1e3f) {
                priorityBias *= 1.08f;
            }
            const uint16_t epochLo = lightEpochs.count(id) ? lightEpochs[id].epochLo : 1u;
            const uint32_t packedFlags = packHybridLightFlags(
                static_cast<HybridLocalLightKind>(l.kind),
                static_cast<HybridLocalLightFalloff>(l.falloff),
                (l.flags & 0xF0u) | (wasPrevSelected ? kHybridLightFlagPrevSelected : 0u),
                epochLo);

            HybridLocalLight gpuLight{};
            gpuLight.posRange = glm::vec4(relPos, l.range);
            gpuLight.colorRadius = glm::vec4(l.color[0], l.color[1], l.color[2], std::max(l.radius, 0.03f));
            gpuLight.dirShape = glm::vec4(l.direction[0], l.direction[1], l.direction[2], l.shape);
            setHybridLightStableId(gpuLight, id);
            gpuLight.flagsAndKind = packedFlags;
            gpuLight.priorityBias = priorityBias;
            diag.gpu = gpuLight;

            if (l.range <= 0.0f || luma <= 1e-6f) {
                diag.globalDropReason = "zero_range_or_luma";
                cpuLightDiags.push_back(std::move(diag));
                continue;
            }
            diag.passedRangeAndLuma = true;
            diag.preTruncIndex = static_cast<int32_t>(allPreTruncLights.size());
            allPreTruncLights.push_back(gpuLight);

            const float distSq = glm::dot(relPos, relPos);
            const bool isHeld = (l.flags & kHybridLightFlagHeldPriority) != 0u;
            const float rankScore = isHeld ? 1e30f : ((priorityBias * luma) / std::max(distSq, 1.0f));
            diag.cpuRankScore = rankScore;

            if (!frustum.intersectsSphere(relPos, l.range)) {
                diag.globalDropReason = "frustum_culled";
                cpuLightDiags.push_back(std::move(diag));
                continue;
            }
            diag.passedFrustum = true;
            const size_t diagIdx = cpuLightDiags.size();
            cpuLightDiags.push_back(std::move(diag));
            lightCandidates.push_back(RankedLightCandidate{id, rankScore, gpuLight, diagIdx});
        }

        const uint32_t frustumPassedCount = static_cast<uint32_t>(lightCandidates.size());
        uint32_t droppedOverflowCount = 0u;
        if (lightCandidates.size() > kHybridMaxActiveLights) {
            std::stable_sort(lightCandidates.begin(), lightCandidates.end(),
                             [](const RankedLightCandidate &a, const RankedLightCandidate &b) {
                                 if (a.score != b.score) return a.score > b.score;
                                 return a.id < b.id;
                             });
            for (size_t rank = 0; rank < lightCandidates.size(); ++rank) {
                auto &d = cpuLightDiags[lightCandidates[rank].diagIdx];
                d.cpuGlobalRank = static_cast<int32_t>(rank);
                if (rank >= kHybridMaxActiveLights) {
                    d.globalDropReason = "global_1024_cap";
                }
            }
            droppedOverflowCount = static_cast<uint32_t>(lightCandidates.size() - kHybridMaxActiveLights);
            lightCandidates.resize(kHybridMaxActiveLights);
        } else if (enableProbeDiag && !lightCandidates.empty()) {
            // Compute global rank metadata without permuting gpuLights order (keeps legacy bit-identical).
            std::vector<size_t> order(lightCandidates.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::stable_sort(order.begin(), order.end(),
                             [&](size_t ia, size_t ib) {
                                 const auto &a = lightCandidates[ia];
                                 const auto &b = lightCandidates[ib];
                                 if (a.score != b.score) return a.score > b.score;
                                 return a.id < b.id;
                             });
            for (size_t rank = 0; rank < order.size(); ++rank) {
                cpuLightDiags[lightCandidates[order[rank]].diagIdx].cpuGlobalRank = static_cast<int32_t>(rank);
            }
        }

        std::set<uint64_t> nextSelectedLightIds;
        std::vector<HybridLocalLight> gpuLights;
        gpuLights.reserve(lightCandidates.size());
        for (size_t gi = 0; gi < lightCandidates.size(); ++gi) {
            const auto &c = lightCandidates[gi];
            nextSelectedLightIds.insert(c.id);
            gpuLights.push_back(c.gpu);
            cpuLightDiags[c.diagIdx].global1024Index = static_cast<int32_t>(gi);
        }
        if (config.ddgi) {
            // A light edit cannot change occupancy, transport distances or sky visibility.
            // Reject local history on every cell, including those outside this frame's work list.
            localLightEvent |= nextSelectedLightIds != prevFrameSelectedLightIds;
            resetProbes |= sectionTopologyChanged ||
                           previousLighting.sunDirAndIrradiance != ubo.sunDirAndIrradiance ||
                           previousLighting.fogColorAndRain != ubo.fogColorAndRain ||
                           previousLighting.flags[2] != ubo.flags[2] || previousSky != frameRec.skyType;
            previousLighting = ubo;
            previousSky = frameRec.skyType;
            grid->schedule(glm::dvec3(frameRec.cameraPos[0], frameRec.cameraPos[1], frameRec.cameraPos[2]),
                           resetProbes, *gridUpload, localLightEvent, config.ddgiFeedback);
            std::memcpy(gridFrame.allocInfo.pMappedData, gridUpload.get(), sizeof(DdgiGrid::Frame));
            vmaFlushAllocation(allocator, gridFrame.allocation, 0, gridFrame.size);
            auto *addresses = static_cast<VkDeviceAddress *>(sectionAddresses.allocInfo.pMappedData);
            for (const auto *sec : activeNonEmpty) {
                *addresses++ = sec->vertexBufAddr;
                *addresses++ = sec->indexBufAddr;
            }
            vmaFlushAllocation(allocator, sectionAddresses.allocation, 0, sectionAddresses.size);
        }
        prevFrameSelectedLightIds = std::move(nextSelectedLightIds);

        const uint32_t activeLocalCount = static_cast<uint32_t>(gpuLights.size());
        if (!gpuLights.empty()) {
            const VkDeviceSize copyBytes = static_cast<VkDeviceSize>(gpuLights.size()) * sizeof(HybridLocalLight);
            std::memcpy(localLightsBuf.allocInfo.pMappedData, gpuLights.data(), static_cast<size_t>(copyBytes));
            vmaFlushAllocation(allocator, localLightsBuf.allocation, 0, copyBytes);
        }
        const uint32_t activeAllCount = static_cast<uint32_t>(allPreTruncLights.size());
        if (isRefMode && !allPreTruncLights.empty()) {
            if (activeAllCount > maxPreTruncLightsCap) {
                return fail(ExitCode::DeviceOrInternalError, "Pre-truncation light count exceeded allocated buffer capacity.");
            }
            const VkDeviceSize copyBytes = static_cast<VkDeviceSize>(activeAllCount) * sizeof(HybridLocalLight);
            std::memcpy(allLocalLightsBuf.allocInfo.pMappedData, allPreTruncLights.data(), static_cast<size_t>(copyBytes));
            vmaFlushAllocation(allocator, allLocalLightsBuf.allocation, 0, copyBytes);
        }

        const uint32_t clusterFlags = config.params.activeClusterMask ? kHybridClusterFlagActiveMaskEnabled : 0u;
        const uint32_t visCacheMask = (!isRefMode && !isSample3Plus1Mode && config.params.visCacheEnabled) ? kHybridVisCacheMask : 0u;
        const HybridClusterUBO clusterUbo = makeHybridClusterUBO(
            projMat,
            viewMat,
            renderW,
            renderH,
            activeLocalCount,
            effectiveMaxLocalRays,
            sceneVersion,
            kHybridClusterZNear,
            kHybridClusterZFar,
            kHybridClusterGridZ,
            clusterFlags,
            f,
            visCacheMask,
            kHybridVisCacheDefaultMaxAge);
        std::memcpy(clusterUboBuf.allocInfo.pMappedData, &clusterUbo, sizeof(clusterUbo));
        vmaFlushAllocation(allocator, clusterUboBuf.allocation, 0, sizeof(clusterUbo));

        // Record command buffer for frame f.
        vkResetFences(device, 1, &fence);
        vkResetCommandBuffer(commandBuffer, 0);

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vkBeginCommandBuffer(commandBuffer, &beginInfo) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkBeginCommandBuffer failed.");
        }

        vkCmdResetQueryPool(commandBuffer, queryPool, 0, qpInfo.queryCount);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queryPool, 0);

        // Pass 1: Build any newly created/patched section BLASes + camera-relative TLAS.
        const VkDeviceAddress blasScratchAddr =
            (blasScratchBuf.buffer != VK_NULL_HANDLE)
                ? alignUp(getBufferAddress(device, blasScratchBuf.buffer), scratchAlignment)
                : 0ull;

        for (GpuSection *sec : activeNonEmpty) {
            if (sec->blasBuilt) continue;

            VkAccelerationStructureGeometryTrianglesDataKHR triData{};
            triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            triData.vertexData.deviceAddress = sec->vertexBufAddr;
            triData.vertexStride = rlscene_v1::kVertexStrideBytes;
            triData.maxVertex = sec->vertexCount - 1u;
            triData.indexType = VK_INDEX_TYPE_UINT32;
            triData.indexData.deviceAddress = sec->indexBufAddr;

            VkAccelerationStructureGeometryKHR blasGeom{};
            blasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            blasGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            blasGeom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            blasGeom.geometry.triangles = triData;

            VkAccelerationStructureBuildGeometryInfoKHR blasBuild{};
            blasBuild.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
            blasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            blasBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
            blasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
            blasBuild.dstAccelerationStructure = sec->blas;
            blasBuild.geometryCount = 1;
            blasBuild.pGeometries = &blasGeom;
            blasBuild.scratchData.deviceAddress = blasScratchAddr;

            VkAccelerationStructureBuildRangeInfoKHR blasRange{};
            blasRange.primitiveCount = sec->triangleCount;
            const VkAccelerationStructureBuildRangeInfoKHR *pBlasRange = &blasRange;
            vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &blasBuild, &pBlasRange);

            // Synchronize shared scratch buffer reuse & BLAS->TLAS visibility.
            VkMemoryBarrier blasBarrier{};
            blasBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            blasBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_MEMORY_WRITE_BIT;
            blasBarrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                                        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                                        VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 0, 1, &blasBarrier, 0, nullptr, 0, nullptr);

            sec->blasBuilt = true;
            ++result.blasBuildsTotal;
        }

        // Build per-frame camera-relative TLAS (supports 0 instances gracefully).
        {
            VkAccelerationStructureGeometryInstancesDataKHR instData{};
            instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            instData.arrayOfPointers = VK_FALSE;
            instData.data.deviceAddress = getBufferAddress(device, instanceBuf.buffer);

            VkAccelerationStructureGeometryKHR tlasGeom{};
            tlasGeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            tlasGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            tlasGeom.geometry.instances = instData;

            VkAccelerationStructureBuildGeometryInfoKHR tlasBuild{};
            tlasBuild.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
            tlasBuild.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
            tlasBuild.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
            tlasBuild.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
            tlasBuild.dstAccelerationStructure = tlas;
            tlasBuild.geometryCount = 1;
            tlasBuild.pGeometries = &tlasGeom;
            tlasBuild.scratchData.deviceAddress =
                alignUp(getBufferAddress(device, tlasScratchBuf.buffer), scratchAlignment);

            VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
            tlasRange.primitiveCount = static_cast<uint32_t>(tlasInstances.size());
            const VkAccelerationStructureBuildRangeInfoKHR *pTlasRange = &tlasRange;
            vkCmdBuildAccelerationStructuresKHR(commandBuffer, 1, &tlasBuild, &pTlasRange);

            VkMemoryBarrier asToComp{};
            asToComp.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
            asToComp.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
            asToComp.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                                 0, 1, &asToComp, 0, nullptr, 0, nullptr);
        }

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, queryPool, 1);

        // Pass 2: Raster Primary Visibility -> G-buffer across all active sections.
        VkClearValue clearValues[4]{};
        clearValues[2].color.uint32[0] = 0u;
        clearValues[3].depthStencil.depth = 0.0f;
        clearValues[3].depthStencil.stencil = 0u;

        VkRenderPassBeginInfo rpBegin{};
        rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpBegin.renderPass = gbufferRenderPass;
        rpBegin.framebuffer = gbufferFramebuffer;
        rpBegin.renderArea = {{0, 0}, {renderW, renderH}};
        rpBegin.clearValueCount = 4;
        rpBegin.pClearValues = clearValues;

        vkCmdBeginRenderPass(commandBuffer, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufPipeline);
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, gbufPipeLayout, 0, 1, &gbufDescSet, 0, nullptr);

        for (const GpuSection *sec : activeNonEmpty) {
            const VkDeviceSize vbOffset = 0;
            vkCmdBindVertexBuffers(commandBuffer, 0, 1, &sec->vertexBuf.buffer, &vbOffset);
            vkCmdBindIndexBuffer(commandBuffer, sec->indexBuf.buffer, 0, VK_INDEX_TYPE_UINT32);

            ReplayGBufferPushConstants gpc{};
            gpc.viewProj = viewProj;
            gpc.sectionOffsetCamRel = glm::vec4(
                static_cast<float>(sec->originBlocks[0] - frameRec.cameraPos[0]),
                static_cast<float>(sec->originBlocks[1] - frameRec.cameraPos[1]),
                static_cast<float>(sec->originBlocks[2] - frameRec.cameraPos[2]),
                0.0f);
            vkCmdPushConstants(commandBuffer, gbufPipeLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(gpc), &gpc);
            vkCmdDrawIndexed(commandBuffer, sec->indexCount, 1, 0, 0, 0);
        }
        vkCmdEndRenderPass(commandBuffer);

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, queryPool, 2);

        // Pass 3a: Active-cluster depth-slice marking (hybrid_cluster_mark.comp) when activeClusterMask is enabled.
        if (!isRefMode && config.params.activeClusterMask) {
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, clusterMarkPipeline);
            vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, clusterMarkPipeLayout, 0, 1, &clusterMarkDescSet, 0, nullptr);
            vkCmdDispatch(commandBuffer, clusterUbo.gridX, clusterUbo.gridY, 1u);

            VkBufferMemoryBarrier tileMaskBarrier{};
            tileMaskBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            tileMaskBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            tileMaskBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            tileMaskBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tileMaskBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            tileMaskBarrier.buffer = tileActiveSliceMaskBuf.buffer;
            tileMaskBarrier.offset = 0;
            tileMaskBarrier.size = tileMaskBufBytes;
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 1, &tileMaskBarrier, 0, nullptr);
        }

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool, 3);

        // Pass 3b: Reset ray & local-light counters, then run hybrid_light_cluster.comp.
        vkCmdFillBuffer(commandBuffer, rayStatsBuf.buffer, 0, kStatsBytes, 0u);
        vkCmdFillBuffer(commandBuffer, localLightStatsBuf.buffer, 0, sizeof(HybridLocalLightStats), 0u);
        VkBufferMemoryBarrier statsResetBarriers[2]{};
        statsResetBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        statsResetBarriers[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        statsResetBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        statsResetBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        statsResetBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        statsResetBarriers[0].buffer = rayStatsBuf.buffer;
        statsResetBarriers[0].offset = 0;
        statsResetBarriers[0].size = kStatsBytes;
        statsResetBarriers[1] = statsResetBarriers[0];
        statsResetBarriers[1].buffer = localLightStatsBuf.buffer;
        statsResetBarriers[1].size = sizeof(HybridLocalLightStats);
        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 2, statsResetBarriers, 0, nullptr);

        if (!isRefMode) {
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, clusterPipeline);
            vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, clusterPipeLayout, 0, 1, &clusterDescSet, 0, nullptr);
            vkCmdDispatch(commandBuffer,
                          (clusterUbo.gridX + 3u) / 4u,
                          (clusterUbo.gridY + 3u) / 4u,
                          (clusterUbo.gridZ + 3u) / 4u);

            VkBufferMemoryBarrier clusterToLightBarriers[2]{};
            clusterToLightBarriers[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            clusterToLightBarriers[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            clusterToLightBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            clusterToLightBarriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            clusterToLightBarriers[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            clusterToLightBarriers[0].buffer = clusterGridBuf.buffer;
            clusterToLightBarriers[0].offset = 0;
            clusterToLightBarriers[0].size = clusterGridBufBytes;
            clusterToLightBarriers[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            clusterToLightBarriers[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            clusterToLightBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            clusterToLightBarriers[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            clusterToLightBarriers[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            clusterToLightBarriers[1].buffer = localLightStatsBuf.buffer;
            clusterToLightBarriers[1].offset = 0;
            clusterToLightBarriers[1].size = sizeof(HybridLocalLightStats);
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 2, clusterToLightBarriers, 0, nullptr);
        }

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool, 4);

        if (config.ddgi) {
            VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            auto synchronize = [&] {
                vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &ready, 0, nullptr, 0, nullptr);
            };
            synchronize();
            VkDescriptorSet sets[] = {compDescSet, gbufDescSet};
            vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, compPipeLayout, 0, 2, sets, 0, nullptr);
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, updatePipeline);
            vkCmdDispatch(commandBuffer, DdgiGrid::budget, 1, 1);
            synchronize();
            vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool, 8);
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, resolvePipeline);
            vkCmdDispatch(commandBuffer, (renderW + 7) / 8, (renderH + 7) / 8, 1);
            synchronize();
            vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool, 9);
        }

        // Pass 3c: Compute Lighting + Hardware rayQueryEXT Sun & Local-Light Shadows + Visibility Cache.
        {
            VkBufferMemoryBarrier visCacheBarrier{};
            visCacheBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            visCacheBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            visCacheBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            visCacheBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            visCacheBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            visCacheBarrier.buffer = visCacheBuf.buffer;
            visCacheBarrier.offset = 0;
            visCacheBarrier.size = visCacheBufBytes;
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 1, &visCacheBarrier, 0, nullptr);
        }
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
        if (enableLinearLocal) {
            cmdImageBarrier(commandBuffer, localDirectImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            0, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }
        if (enableProbeDiag && isDumpFrame) {
            vkCmdFillBuffer(commandBuffer, probeDiagBuf.buffer, 0, probeDiagBufBytes, 0u);
            VkBufferMemoryBarrier probeClearBarrier{};
            probeClearBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            probeClearBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            probeClearBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            probeClearBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            probeClearBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            probeClearBarrier.buffer = probeDiagBuf.buffer;
            probeClearBarrier.offset = 0;
            probeClearBarrier.size = probeDiagBufBytes;
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 1, &probeClearBarrier, 0, nullptr);
        }

        const uint32_t dispatchW = (renderW + 7u) / 8u;
        const uint32_t dispatchH = (renderH + 7u) / 8u;
        vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, compPipeLayout, 0, 1, &compDescSet, 0, nullptr);

        if (isRefMode) {
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, localRefPipeline);
            const uint32_t totalSpp = config.params.softShadows ? std::max(config.params.refSpp, 1u) : 1u;
            const uint32_t kLightBatch = 128u;
            const uint32_t kSampleBatch = 32u;

            struct RefPassDesc {
                uint32_t lightOffset;
                uint32_t lightCount;
                uint32_t sampleOffset;
                uint32_t sampleCount;
            };
            std::vector<RefPassDesc> refPasses;
            if (activeAllCount == 0u) {
                refPasses.push_back({0u, 0u, 0u, 1u});
            } else {
                for (uint32_t lOff = 0u; lOff < activeAllCount; lOff += kLightBatch) {
                    const uint32_t lCnt = std::min(kLightBatch, activeAllCount - lOff);
                    for (uint32_t sOff = 0u; sOff < totalSpp; sOff += kSampleBatch) {
                        const uint32_t sCnt = std::min(kSampleBatch, totalSpp - sOff);
                        refPasses.push_back({lOff, lCnt, sOff, sCnt});
                    }
                }
            }

            for (size_t pIdx = 0; pIdx < refPasses.size(); ++pIdx) {
                const auto &rp = refPasses[pIdx];
                HybridReplayDiagUBO diagUbo{};
                diagUbo.probeX = probeX;
                diagUbo.probeY = probeY;
                diagUbo.probeEnabled = (enableProbeDiag && isDumpFrame) ? 1u : 0u;
                diagUbo.maxProbeRecords = maxProbeRecords;
                diagUbo.totalAllLights = activeAllCount;
                diagUbo.batchLightOffset = rp.lightOffset;
                diagUbo.batchLightCount = rp.lightCount;
                diagUbo.sampleOffset = rp.sampleOffset;
                diagUbo.sampleCount = rp.sampleCount;
                diagUbo.totalSpp = totalSpp;
                diagUbo.refSeed = config.params.refSeed;
                diagUbo.passFlags = kHybridDiagFlagWriteLinearLocal;
                if (pIdx == 0u) diagUbo.passFlags |= kHybridDiagFlagFirstPass;
                if (pIdx + 1u == refPasses.size()) diagUbo.passFlags |= kHybridDiagFlagLastPass;

                vkCmdUpdateBuffer(commandBuffer, diagUboBuf.buffer, 0, sizeof(HybridReplayDiagUBO), &diagUbo);
                VkBufferMemoryBarrier uboBarrier{};
                uboBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                uboBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                uboBarrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
                uboBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                uboBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                uboBarrier.buffer = diagUboBuf.buffer;
                uboBarrier.offset = 0;
                uboBarrier.size = sizeof(HybridReplayDiagUBO);
                vkCmdPipelineBarrier(commandBuffer,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 1, &uboBarrier, 0, nullptr);

                vkCmdDispatch(commandBuffer, dispatchW, dispatchH, 1u);

                if (pIdx + 1u < refPasses.size()) {
                    VkMemoryBarrier passBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    passBarrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    passBarrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                    vkCmdPipelineBarrier(commandBuffer,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         0, 1, &passBarrier, 0, nullptr, 0, nullptr);
                }
            }
        } else if (isGamePipelineMode) {
            HybridReplayDiagUBO diagUbo{};
            diagUbo.probeX = probeX;
            diagUbo.probeY = probeY;
            diagUbo.probeEnabled = (enableProbeDiag && isDumpFrame) ? 1u : 0u;
            diagUbo.maxProbeRecords = maxProbeRecords;
            diagUbo.totalAllLights = activeAllCount;
            if (isSample3Plus1Mode) {
                const float clampedAlpha = std::clamp(config.params.sampleUniformAlpha, 0.0f, 1.0f);
                uint32_t alphaBits = 0u;
                std::memcpy(&alphaBits, &clampedAlpha, sizeof(uint32_t));
                diagUbo.sampleOffset = alphaBits;
                diagUbo.refSeed = config.params.refSeed;
            }
            diagUbo.passFlags = kHybridDiagFlagFirstPass | kHybridDiagFlagLastPass | kHybridDiagFlagWriteLinearLocal;
            if (config.params.gameQuadRot) diagUbo.passFlags |= kHybridDiagFlagGameQuadRot;
            if (isSample3Plus1Mode) diagUbo.passFlags |= kHybridDiagFlagSample3Plus1;

            vkCmdUpdateBuffer(commandBuffer, diagUboBuf.buffer, 0, sizeof(HybridReplayDiagUBO), &diagUbo);
            VkBufferMemoryBarrier uboBarrier{};
            uboBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            uboBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            uboBarrier.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
            uboBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            uboBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            uboBarrier.buffer = diagUboBuf.buffer;
            uboBarrier.offset = 0;
            uboBarrier.size = sizeof(HybridReplayDiagUBO);
            vkCmdPipelineBarrier(commandBuffer,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, nullptr, 1, &uboBarrier, 0, nullptr);

            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, localGamePipeline);
            vkCmdDispatch(commandBuffer, dispatchW, dispatchH, 1u);
            if (!isSample3Plus1Mode && visCacheMask && activeLocalCount && clusterUbo.maxLocalRaysPerPx) {
                VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &ready, 0, nullptr, 0, nullptr);
                vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cacheCommitPipeline);
                vkCmdDispatch(commandBuffer, kHybridVisCacheCommitGroups, 1u, 1u);
            }
        } else {
            vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, compPipeline);
            vkCmdDispatch(commandBuffer, dispatchW, dispatchH, 1u);
            if (visCacheMask && activeLocalCount && clusterUbo.maxLocalRaysPerPx) {
                VkMemoryBarrier ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                ready.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &ready, 0, nullptr, 0, nullptr);
                vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, cacheCommitPipeline);
                vkCmdDispatch(commandBuffer, kHybridVisCacheCommitGroups, 1u, 1u);
            }
        }

        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, queryPool, 5);

        // Pass 4: Readback on dumped frames + host visibility barrier for per-frame ray stats.
        if (isDumpFrame) {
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
                region.imageExtent = {renderW, renderH, 1};
                vkCmdCopyImageToBuffer(commandBuffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.buffer, 1, &region);
            };

            copyImgToStaging(finalImg, VK_IMAGE_LAYOUT_GENERAL, stagingFinal);
            copyImgToStaging(sunVisImg, VK_IMAGE_LAYOUT_GENERAL, stagingSunVis);
            copyImgToStaging(normalPrevImg, VK_IMAGE_LAYOUT_GENERAL, stagingNormal);
            copyImgToStaging(depthPrevImg, VK_IMAGE_LAYOUT_GENERAL, stagingDepthPrev);
            copyImgToStaging(albedoImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stagingAlbedo);
            copyImgToStaging(depthImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stagingDepthF32);
            copyImgToStaging(matIdImg, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stagingMatId);
            if (enableLinearLocal) {
                copyImgToStaging(localDirectImg, VK_IMAGE_LAYOUT_GENERAL, stagingLocalDirect);
            }
            if (config.ddgi) {
                VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 1, &barrier, 0, nullptr, 0, nullptr);
                VkBufferCopy copy{0, 0, indirect.size};
                vkCmdCopyBuffer(commandBuffer, indirect.buffer, stagingIndirect.buffer, 1, &copy);
            }
        }

        VkMemoryBarrier hostBarrier{};
        hostBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(commandBuffer,
                             VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &hostBarrier, 0, nullptr, 0, nullptr);

        vkCmdWriteTimestamp(commandBuffer,
                            isDumpFrame ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            queryPool,
                            6);
        vkCmdWriteTimestamp(commandBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queryPool, 7);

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
                        "vkWaitForFences failed at frame " + std::to_string(f) +
                            ", VkResult=" + std::to_string(static_cast<int>(waitRes)));
        }
        const auto cpuEnd = std::chrono::steady_clock::now();
        const double cpuMs = std::chrono::duration<double, std::milli>(cpuEnd - cpuStart).count();

        uint64_t ts[10] = {};
        if (vkGetQueryPoolResults(device, queryPool, 0, qpInfo.queryCount, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
            return fail(ExitCode::DeviceOrInternalError, "vkGetQueryPoolResults failed.");
        }

        GpuFrameTiming ft{};
        ft.frameIndex = f;
        ft.timestampPeriodNs = result.selectedDevice.timestampPeriodNs;
        ft.timestampValidBits = timestampValidBits;
        ft.cpuRecordSubmitWaitMs = cpuMs;

        auto recPass = [&](const char *name, uint64_t t0, uint64_t t1, double &msOut) -> bool {
            uint64_t d = 0;
            double ms = 0.0;
            if (!ticksToMilliseconds(t0, t1, ft.timestampPeriodNs, timestampValidBits, d, ms)) return false;
            ft.passes.push_back(GpuTimingPass{name, t0, t1, d, ms});
            msOut = ms;
            return true;
        };

        double asMs = 0.0, gbufMs = 0.0, clusterMarkMs = 0.0, clusterMs = 0.0, rqMs = 0.0, copyMs = 0.0, totalMs = 0.0;
        double updateMs = 0.0, resolveMs = 0.0;
        if (!recPass("as_build", ts[0], ts[1], asMs) ||
            !recPass("gbuffer_raster", ts[1], ts[2], gbufMs) ||
            !recPass("cluster_mark", ts[2], ts[3], clusterMarkMs) ||
            !recPass("light_cluster", ts[3], ts[4], clusterMs) ||
            (config.ddgi && (!recPass("ddgi_update", ts[4], ts[8], updateMs) ||
                             !recPass("ddgi_resolve", ts[8], ts[9], resolveMs))) ||
            !recPass("sun_shadow_ray_query", ts[config.ddgi ? 9 : 4], ts[5], rqMs) ||
            !recPass("readback_copy", ts[5], ts[6], copyMs) ||
            !recPass("frame_total", ts[0], ts[7], totalMs)) {
            return fail(ExitCode::DeviceOrInternalError, "Invalid GPU timestamp data at frame " + std::to_string(f));
        }
        ft.totalGpuMs = totalMs;
        result.timings.push_back(std::move(ft));

        HybridRayCounts frameRayCounts{};
        vmaInvalidateAllocation(allocator, rayStatsBuf.allocation, 0, kStatsBytes);
        std::memcpy(&frameRayCounts, rayStatsBuf.allocInfo.pMappedData, sizeof(HybridRayCounts));

        HybridLocalLightStats frameLocalStats{};
        vmaInvalidateAllocation(allocator, localLightStatsBuf.allocation, 0, sizeof(HybridLocalLightStats));
        std::memcpy(&frameLocalStats, localLightStatsBuf.allocInfo.pMappedData, sizeof(HybridLocalLightStats));
        frameLocalStats.activeLightCount = isRefMode ? activeAllCount : activeLocalCount;
        frameLocalStats.droppedOverflowCount += isRefMode ? 0u : droppedOverflowCount;

        ReplayFrameSummary summary{};
        summary.frameIndex = f;
        summary.activeSections = static_cast<uint32_t>(activeNonEmpty.size());
        summary.triangleCount = frameTriangleCount;
        summary.rayCounts = frameRayCounts;
        summary.localLightStats = frameLocalStats;
        summary.asBuildMs = asMs;
        summary.gbufferMs = gbufMs;
        summary.clusterMarkMs = clusterMarkMs;
        summary.lightClusterMs = clusterMs;
        summary.ddgiUpdateMs = updateMs;
        summary.ddgiResolveMs = resolveMs;
        summary.ddgiReset = config.ddgi && (resetProbes || localLightEvent);
        summary.ddgiEnvironmentReset = config.ddgi && resetProbes;
        std::memcpy(&summary.probeStats, static_cast<const uint8_t *>(rayStatsBuf.allocInfo.pMappedData) +
                    sizeof(HybridRayCounts), sizeof(ReplayProbeStats));
        const auto &probes = summary.probeStats;
        if (config.ddgi && (probes.traced + probes.disabled != DdgiGrid::budget ||
                            probes.relocated > probes.traced || probes.environmentReused > probes.traced ||
                            probes.reused > probes.environmentReused || (summary.ddgiReset && probes.reused != 0) ||
                            (resetProbes && probes.environmentReused != 0))) {
            return fail(ExitCode::DeviceOrInternalError, "Invalid DDGI counters at frame " + std::to_string(f));
        }
        summary.sunRayQueryMs = rqMs;
        summary.readbackMs = copyMs;
        summary.totalGpuMs = totalMs;
        summary.cpuRecordSubmitWaitMs = cpuMs;
        summary.dumped = isDumpFrame;
        result.frameSummaries.push_back(summary);

        if (isDumpFrame) {
            auto readBuf = [&](const GpuBuffer &src, void *dst, VkDeviceSize bytes) {
                vmaInvalidateAllocation(allocator, src.allocation, 0, bytes);
                std::memcpy(dst, src.allocInfo.pMappedData, static_cast<size_t>(bytes));
            };

            finalRgba8.resize(static_cast<size_t>(rgbaBytes));
            albedoRgba8.resize(static_cast<size_t>(rgbaBytes));
            normalPrevRgba8.resize(static_cast<size_t>(rgbaBytes));
            sunVisRgba8.resize(static_cast<size_t>(rgbaBytes));
            depthPrevRgba8.resize(static_cast<size_t>(rgbaBytes));
            depthFloat32.resize(static_cast<size_t>(pixelCount));
            materialIds.resize(static_cast<size_t>(pixelCount));

            readBuf(stagingFinal, finalRgba8.data(), rgbaBytes);
            readBuf(stagingAlbedo, albedoRgba8.data(), rgbaBytes);
            readBuf(stagingNormal, normalPrevRgba8.data(), rgbaBytes);
            readBuf(stagingSunVis, sunVisRgba8.data(), rgbaBytes);
            readBuf(stagingDepthPrev, depthPrevRgba8.data(), rgbaBytes);
            readBuf(stagingDepthF32, depthFloat32.data(), scalar4Bytes);
            readBuf(stagingMatId, materialIds.data(), scalar4Bytes);

            // Albedo alpha channel encodes emission for compute lighting; force opaque alpha for PNG visualization.
            for (size_t i = 0; i < static_cast<size_t>(pixelCount); ++i) {
                albedoRgba8[i * 4u + 3u] = 255u;
            }

            const fs::path frameDir = outPath / formatFrameDirName(f);
            fs::create_directories(frameDir, fsEc);
            if (fsEc) {
                return fail(ExitCode::DeviceOrInternalError, "Failed to create frame dump dir: " + fsEc.message());
            }

            const double occRatio = (frameRayCounts.dispatchedRays > 0u)
                                        ? (static_cast<double>(frameRayCounts.occludedRays) /
                                           static_cast<double>(frameRayCounts.dispatchedRays))
                                        : 0.0;
            nlohmann::json frameRayJson{
                {"schema", "renderlab.ray-counts/1"},
                {"scene", result.sceneId},
                {"frameIndex", f},
                {"sunMode", config.params.sunMode},
                {"surfacePixels", frameRayCounts.surfacePixels},
                {"dispatchedRays", frameRayCounts.dispatchedRays},
                {"occludedRays", frameRayCounts.occludedRays},
                {"litRays", frameRayCounts.litRays},
                {"ddgiProbesTraced", probes.traced},
                {"ddgiProbesDisabled", probes.disabled},
                {"ddgiProbesRelocated", probes.relocated},
                {"ddgiProbesReused", probes.reused},
                {"ddgiEnvironmentReused", probes.environmentReused},
                {"ddgiPrimaryRays", probes.traced * 64u},
                {"occludedRatio", occRatio},
                {"active_local_lights", frameLocalStats.activeLightCount},
                {"local_rays_dispatched", frameLocalStats.localRaysDispatched},
                {"local_rays_lit", frameLocalStats.localRaysLit},
                {"local_rays_occluded", frameLocalStats.localRaysOccluded},
                {"cluster_overflows", frameLocalStats.clusterOverflows},
                {"max_cluster_count", frameLocalStats.maxClusterCount},
                {"skipped_no_evidence", frameLocalStats.skippedNoEvidence},
                {"vis_cache_hits", frameLocalStats.visCacheHits},
                {"vis_cache_misses", frameLocalStats.visCacheMisses},
                {"vis_cache_writes", frameLocalStats.visCacheWrites},
                {"active_cluster_count", frameLocalStats.activeClusterCount},
            };

            std::string writeErr;
            if (config.ddgi) {
                std::vector<glm::vec4> linear(static_cast<size_t>(pixelCount));
                readBuf(stagingIndirect, linear.data(), indirect.size);
                std::vector<uint8_t> gi(static_cast<size_t>(rgbaBytes), 255);
                std::vector<uint8_t> debug(gi.size(), 255);
                auto unorm = [](float f) { return static_cast<uint8_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f); };
                for (size_t i = 0; i < linear.size(); ++i) {
                    const auto &v = linear[i];
                    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z) || !std::isfinite(v.w))
                        return fail(ExitCode::DeviceOrInternalError, "Non-finite DDGI output at frame " + std::to_string(f));
                    for (int c = 0; c < 3; ++c) gi[i * 4 + c] = unorm(v[c]);
                    debug[i * 4] = (v.w == 0.0f && depthFloat32[i] > 0.0f) ? 255 : 0;
                    debug[i * 4 + 1] = unorm(v.w);
                    debug[i * 4 + 2] = unorm(-v.w);
                }
                if (!writePngRgba8((frameDir / "indirect.png").string(), renderW, renderH, gi.data(), writeErr) ||
                    !writePngRgba8((frameDir / "probes.png").string(), renderW, renderH, debug.data(), writeErr) ||
                    !writeBinaryFile(frameDir / "indirect.bin", linear.data(), indirect.size, writeErr))
                    return fail(ExitCode::DeviceOrInternalError, "Failed to write DDGI dump: " + writeErr);
            }
            if (!writePngRgba8((frameDir / "final.png").string(), renderW, renderH, finalRgba8.data(), writeErr) ||
                !writePngRgba8((frameDir / "sun-visibility.png").string(), renderW, renderH, sunVisRgba8.data(), writeErr) ||
                !writePngRgba8((frameDir / "albedo.png").string(), renderW, renderH, albedoRgba8.data(), writeErr) ||
                !writePngRgba8((frameDir / "normal.png").string(), renderW, renderH, normalPrevRgba8.data(), writeErr) ||
                !writePngRgba8((frameDir / "depth-preview.png").string(), renderW, renderH, depthPrevRgba8.data(), writeErr) ||
                !writeBinaryFile(frameDir / "depth.bin", depthFloat32.data(), depthFloat32.size() * sizeof(float), writeErr) ||
                !writeBinaryFile(frameDir / "material-id.bin", materialIds.data(), materialIds.size() * sizeof(uint32_t), writeErr) ||
                !writeTextFile(frameDir / "ray-counts.json", frameRayJson.dump(2) + "\n", writeErr)) {
                return fail(ExitCode::DeviceOrInternalError, "Failed to write frame dump: " + writeErr);
            }

            if (enableLinearLocal) {
                std::vector<float> linearLocal(static_cast<size_t>(pixelCount) * 4u);
                readBuf(stagingLocalDirect, linearLocal.data(), linearLocalBytes);
                uint64_t linSurfPx = 0;
                double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumLuma = 0.0;
                double maxRgb = 0.0;
                for (size_t i = 0; i < static_cast<size_t>(pixelCount); ++i) {
                    const float r = linearLocal[i * 4u + 0u];
                    const float g = linearLocal[i * 4u + 1u];
                    const float b = linearLocal[i * 4u + 2u];
                    const float a = linearLocal[i * 4u + 3u];
                    if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) || !std::isfinite(a)) {
                        return fail(ExitCode::DeviceOrInternalError,
                                    "Non-finite linear local-light pixel at frame " + std::to_string(f));
                    }
                    if (a > 0.5f) {
                        ++linSurfPx;
                        sumR += r;
                        sumG += g;
                        sumB += b;
                        sumLuma += hybridLocalLumaCpu(glm::vec3(r, g, b));
                        maxRgb = std::max(maxRgb, static_cast<double>(std::max({r, g, b})));
                    }
                }
                const fs::path linBinPath = frameDir / "local-direct-linear.bin";
                if (!writeBinaryFile(linBinPath, linearLocal.data(), static_cast<size_t>(linearLocalBytes), writeErr)) {
                    return fail(ExitCode::DeviceOrInternalError, "Failed to write local-direct-linear.bin: " + writeErr);
                }
                std::string linBinSha;
                if (!sha256File(linBinPath, linBinSha, writeErr)) {
                    return fail(ExitCode::DeviceOrInternalError, writeErr);
                }
                const size_t probeIdx = (static_cast<size_t>(probeY) * renderW + probeX) * 4u;
                nlohmann::json linMeta{
                    {"schema", "renderlab.local-direct-linear/1"},
                    {"frameIndex", f},
                    {"localLightMode", config.params.localLightMode},
                    {"width", renderW},
                    {"height", renderH},
                    {"format", "rgba32f_linear"},
                    {"colorSpace", "linear_hdr_pre_tonemap"},
                    {"dynamicRange", "ieee754_fp32_unclamped"},
                    {"precisionBits", 24},
                    {"channels", {"r", "g", "b", "surfaceValid"}},
                    {"byteLength", linearLocalBytes},
                    {"sha256", linBinSha},
                    {"surfacePixels", linSurfPx},
                    {"meanRgb", {
                        linSurfPx ? (sumR / static_cast<double>(linSurfPx)) : 0.0,
                        linSurfPx ? (sumG / static_cast<double>(linSurfPx)) : 0.0,
                        linSurfPx ? (sumB / static_cast<double>(linSurfPx)) : 0.0,
                    }},
                    {"meanLuma", linSurfPx ? (sumLuma / static_cast<double>(linSurfPx)) : 0.0},
                    {"maxRgb", maxRgb},
                    {"probePixel", {probeX, probeY}},
                    {"probePixelRgb", {
                        linearLocal[probeIdx + 0u],
                        linearLocal[probeIdx + 1u],
                        linearLocal[probeIdx + 2u],
                    }},
                    {"probePixelValid", linearLocal[probeIdx + 3u] > 0.5f},
                };
                if (!writeTextFile(frameDir / "local-direct-linear.json", linMeta.dump(2) + "\n", writeErr)) {
                    return fail(ExitCode::DeviceOrInternalError, "Failed to write local-direct-linear.json: " + writeErr);
                }
            }

            if (enableProbeDiag) {
                vmaInvalidateAllocation(allocator, probeDiagBuf.allocation, 0, probeDiagBufBytes);
                const auto *rawProbe = static_cast<const uint8_t *>(probeDiagBuf.allocInfo.pMappedData);
                HybridProbePixelHeader header{};
                std::memcpy(&header, rawProbe, sizeof(HybridProbePixelHeader));
                const uint32_t gpuRecCount = std::min(header.recordCount, maxProbeRecords);
                std::vector<HybridProbeLightRecord> gpuRecs(gpuRecCount);
                if (gpuRecCount > 0u) {
                    std::memcpy(gpuRecs.data(), rawProbe + sizeof(HybridProbePixelHeader),
                                static_cast<size_t>(gpuRecCount) * sizeof(HybridProbeLightRecord));
                }

                // Map GPU records by lightIndex (global1024Index in game mode, preTruncIndex in reference mode).
                std::unordered_map<uint32_t, const HybridProbeLightRecord *> gpuRecByIdx;
                gpuRecByIdx.reserve(gpuRecs.size());
                for (const auto &r : gpuRecs) {
                    gpuRecByIdx[r.lightIndex] = &r;
                }

                // Extract cluster membership set & exact view-space cluster AABB for probe pixel (in game mode).
                std::set<uint32_t> clusterLightIdxSet;
                glm::vec3 clusterAabbMin(0.0f), clusterAabbMax(0.0f);
                bool hasClusterAabb = false;
                if (header.valid != 0u && !isRefMode) {
                    const uint32_t cCount = std::min(header.clusterCount, kHybridClusterMaxLights);
                    for (uint32_t ci = 0u; ci < cCount; ++ci) {
                        const uint32_t word = header.clusterPackedIdx[ci >> 1u];
                        const uint32_t lIdx = ((ci & 1u) == 0u) ? (word & 0xFFFFu) : (word >> 16u);
                        clusterLightIdxSet.insert(lIdx);
                    }
                    auto unprojectRayAtDepthCpu = [&](glm::vec2 ndcXY, float posDepth) -> glm::vec3 {
                        const glm::vec4 h = clusterUbo.invUnjitteredProj * glm::vec4(ndcXY, 0.5f, 1.0f);
                        const float invW = (std::fabs(h.w) > 1e-6f) ? (1.0f / h.w) : 1.0f;
                        const glm::vec3 p = glm::vec3(h) * invW;
                        const float denom = (std::fabs(p.z) > 1e-6f) ? p.z : -1.0f;
                        return p * (-posDepth / denom);
                    };
                    const glm::vec2 invScr(1.0f / static_cast<float>(std::max(renderW, 1u)),
                                           1.0f / static_cast<float>(std::max(renderH, 1u)));
                    const glm::vec2 uvMin = glm::vec2(static_cast<float>(header.tileX * kHybridClusterTileSize),
                                                      static_cast<float>(header.tileY * kHybridClusterTileSize)) * invScr;
                    const glm::vec2 uvMax = glm::min(
                        glm::vec2(static_cast<float>((header.tileX + 1u) * kHybridClusterTileSize),
                                  static_cast<float>((header.tileY + 1u) * kHybridClusterTileSize)) * invScr,
                        glm::vec2(1.0f));
                    const glm::vec2 ndcMin = uvMin * 2.0f - 1.0f;
                    const glm::vec2 ndcMax = uvMax * 2.0f - 1.0f;
                    const float safeNear = std::max(clusterUbo.zNear, 1e-4f);
                    const float safeFar = std::max(clusterUbo.zFar, safeNear * 2.0f);
                    const float ratio = safeFar / safeNear;
                    const float invGridZ = 1.0f / static_cast<float>(std::max(clusterUbo.gridZ, 1u));
                    const float z0 = (header.sliceZ == 0u) ? 0.0f : (safeNear * std::pow(ratio, static_cast<float>(header.sliceZ) * invGridZ));
                    const float z1 = safeNear * std::pow(ratio, static_cast<float>(header.sliceZ + 1u) * invGridZ);
                    const glm::vec3 corners[8] = {
                        unprojectRayAtDepthCpu({ndcMin.x, ndcMin.y}, z0),
                        unprojectRayAtDepthCpu({ndcMax.x, ndcMin.y}, z0),
                        unprojectRayAtDepthCpu({ndcMin.x, ndcMax.y}, z0),
                        unprojectRayAtDepthCpu({ndcMax.x, ndcMax.y}, z0),
                        unprojectRayAtDepthCpu({ndcMin.x, ndcMin.y}, z1),
                        unprojectRayAtDepthCpu({ndcMax.x, ndcMin.y}, z1),
                        unprojectRayAtDepthCpu({ndcMin.x, ndcMax.y}, z1),
                        unprojectRayAtDepthCpu({ndcMax.x, ndcMax.y}, z1),
                    };
                    clusterAabbMin = corners[0];
                    clusterAabbMax = corners[0];
                    for (int ci = 1; ci < 8; ++ci) {
                        clusterAabbMin = glm::min(clusterAabbMin, corners[ci]);
                        clusterAabbMax = glm::max(clusterAabbMax, corners[ci]);
                    }
                    hasClusterAabb = true;
                }

                const glm::vec3 probePos(header.camRelPosAndLinearDepth);
                const glm::vec3 probeN(header.normalAndRoughness);
                const glm::vec3 probeV(header.viewDirAndSunVis);
                const glm::vec3 probeAlbedo(header.albedoAndDepth);
                const float probeRoughness = header.normalAndRoughness.w;
                const glm::mat3 viewRot(viewMat);

                glm::dvec3 analyticalSum(0.0);
                std::map<std::string, uint32_t> skipReasonCounts;
                nlohmann::json perLightJson = nlohmann::json::array();
                uint32_t lightsEnteredClusterCount = 0u;
                uint32_t lightsTracedCount = 0u;
                uint32_t lightsCacheHitCount = 0u;
                uint32_t lightsSkippedNoEvidenceCount = 0u;

                for (const auto &d : cpuLightDiags) {
                    const glm::vec3 cpuUnshadowed =
                        (header.valid != 0u && d.passedRangeAndLuma)
                            ? evalHybridLocalLightUnshadowedCpu(d.gpu, probePos, probeN, probeV, probeAlbedo, probeRoughness, 0.0f)
                            : glm::vec3(0.0f);
                    analyticalSum += glm::dvec3(cpuUnshadowed);

                    bool inCluster = false;
                    int32_t pixelRank = -1;
                    bool rayTraced = false;
                    bool cacheHit = false;
                    bool cacheMiss = false;
                    bool cacheRefresh = false;
                    bool skippedNoEvidence = false;
                    bool sampledTail = false;
                    float proposalProb = 0.0f;
                    uint32_t skipReason = kHybridProbeSkipZeroOrBelowThreshold;
                    glm::vec3 visRgb(0.0f);
                    glm::vec3 contribRgb(0.0f);
                    float pixelScore = 0.0f;

                    if (isRefMode) {
                        if (!d.passedRangeAndLuma) {
                            skipReason = kHybridProbeSkipZeroOrBelowThreshold;
                        } else {
                            auto it = gpuRecByIdx.find(static_cast<uint32_t>(d.preTruncIndex));
                            if (it != gpuRecByIdx.end()) {
                                const auto &rec = *it->second;
                                pixelRank = (rec.pixelRank == 0xFFFFFFFFu) ? -1 : static_cast<int32_t>(rec.pixelRank);
                                rayTraced = (rec.flags & kHybridProbeFlagRayTraced) != 0u;
                                skipReason = rec.skipReason;
                                visRgb = glm::vec3(rec.visAndPad);
                                contribRgb = glm::vec3(rec.contributedAndPad);
                                pixelScore = rec.unshadowedAndScore.w;
                            }
                        }
                    } else {
                        if (!d.passedRangeAndLuma) {
                            skipReason = kHybridProbeSkipZeroOrBelowThreshold;
                        } else if (!d.passedFrustum) {
                            skipReason = kHybridProbeSkipDroppedFrustum;
                        } else if (d.global1024Index < 0) {
                            skipReason = kHybridProbeSkipDroppedGlobal1024Cap;
                        } else {
                            const uint32_t gIdx = static_cast<uint32_t>(d.global1024Index);
                            inCluster = (clusterLightIdxSet.count(gIdx) > 0u);
                            if (!inCluster) {
                                bool intersectsCluster = false;
                                if (hasClusterAabb) {
                                    const glm::vec3 lightViewPos = glm::vec3(viewMat * glm::vec4(glm::vec3(d.gpu.posRange), 1.0f));
                                    const glm::vec3 closest = glm::clamp(lightViewPos, clusterAabbMin, clusterAabbMax);
                                    const glm::vec3 diff = lightViewPos - closest;
                                    const float distSq = glm::dot(diff, diff);
                                    const float maxR = d.gpu.posRange.w;
                                    if (distSq <= maxR * maxR) {
                                        intersectsCluster = true;
                                        if ((d.gpu.flagsAndKind & kHybridLightFlagOneSidedFace) != 0u) {
                                            const glm::vec3 dirView = viewRot * glm::vec3(d.gpu.dirShape);
                                            if (glm::dot(dirView, dirView) > 1e-6f) {
                                                const glm::vec3 pVert(
                                                    dirView.x >= 0.0f ? clusterAabbMax.x : clusterAabbMin.x,
                                                    dirView.y >= 0.0f ? clusterAabbMax.y : clusterAabbMin.y,
                                                    dirView.z >= 0.0f ? clusterAabbMax.z : clusterAabbMin.z);
                                                if (glm::dot(pVert - lightViewPos, dirView) <= -0.02f) {
                                                    intersectsCluster = false;
                                                }
                                            }
                                        }
                                    }
                                }
                                skipReason = intersectsCluster
                                                 ? kHybridProbeSkipDroppedCluster8Cap
                                                 : kHybridProbeSkipDroppedClusterRangeOrHalfspace;
                            } else {
                                auto it = gpuRecByIdx.find(gIdx);
                                if (it != gpuRecByIdx.end()) {
                                    const auto &rec = *it->second;
                                    pixelRank = (rec.pixelRank == 0xFFFFFFFFu) ? -1 : static_cast<int32_t>(rec.pixelRank);
                                    rayTraced = (rec.flags & kHybridProbeFlagRayTraced) != 0u;
                                    cacheHit = (rec.flags & kHybridProbeFlagVisCacheHit) != 0u;
                                    cacheMiss = (rec.flags & kHybridProbeFlagVisCacheMiss) != 0u;
                                    cacheRefresh = (rec.flags & kHybridProbeFlagVisCacheRefresh) != 0u;
                                    skippedNoEvidence = (rec.flags & kHybridProbeFlagSkippedNoEvidence) != 0u;
                                    sampledTail = (rec.flags & kHybridProbeFlagSampledTail) != 0u;
                                    proposalProb = rec.visAndPad.w;
                                    skipReason = rec.skipReason;
                                    visRgb = glm::vec3(rec.visAndPad);
                                    contribRgb = glm::vec3(rec.contributedAndPad);
                                    pixelScore = rec.unshadowedAndScore.w;
                                } else {
                                    skipReason = kHybridProbeSkipZeroOrBelowThreshold;
                                }
                            }
                        }
                    }

                    if (inCluster) ++lightsEnteredClusterCount;
                    if (rayTraced) ++lightsTracedCount;
                    if (cacheHit) ++lightsCacheHitCount;
                    if (skippedNoEvidence) ++lightsSkippedNoEvidenceCount;
                    const std::string reasonStr = hybridProbeSkipReasonName(skipReason);
                    skipReasonCounts[reasonStr] += 1u;

                    perLightJson.push_back({
                        {"stableId", d.id},
                        {"inCpuActiveList", true},
                        {"passedRangeAndLuma", d.passedRangeAndLuma},
                        {"passedFrustum", d.passedFrustum},
                        {"cpuRankScore", d.cpuRankScore},
                        {"cpuGlobalRank", d.cpuGlobalRank},
                        {"enteredGlobal1024", d.global1024Index >= 0},
                        {"global1024Index", d.global1024Index},
                        {"globalDropReason", d.globalDropReason},
                        {"preTruncIndex", d.preTruncIndex},
                        {"enteredCluster", inCluster},
                        {"pixelRank", pixelRank},
                        {"pixelScore", pixelScore},
                        {"rayTraced", rayTraced},
                        {"visCacheHit", cacheHit},
                        {"visCacheMiss", cacheMiss},
                        {"visCacheRefresh", cacheRefresh},
                        {"skippedNoEvidence", skippedNoEvidence},
                        {"sampledTail", sampledTail},
                        {"proposalProb", proposalProb},
                        {"skipReason", reasonStr},
                        {"analyticalUnshadowedRgb", {cpuUnshadowed.r, cpuUnshadowed.g, cpuUnshadowed.b}},
                        {"visibilityRgb", {visRgb.r, visRgb.g, visRgb.b}},
                        {"contributedRgb", {contribRgb.r, contribRgb.g, contribRgb.b}},
                    });
                }

                const glm::dvec3 gpuLocal(header.localDirectAndValid.x, header.localDirectAndValid.y, header.localDirectAndValid.z);
                const glm::dvec3 diffVsAnalytical = gpuLocal - analyticalSum;
                const double absErrAnalytical = std::max({std::fabs(diffVsAnalytical.x), std::fabs(diffVsAnalytical.y), std::fabs(diffVsAnalytical.z)});
                const double analyticalLuma = hybridLocalLumaCpu(glm::vec3(analyticalSum));
                const double gpuLuma = hybridLocalLumaCpu(glm::vec3(gpuLocal));
                const double relLumaErrAnalytical =
                    (analyticalLuma > 1e-12) ? (std::fabs(gpuLuma - analyticalLuma) / analyticalLuma)
                                             : ((gpuLuma > 1e-12) ? 1.0 : 0.0);

                nlohmann::json probeJson{
                    {"schema", "renderlab.probe-diagnostics/1"},
                    {"scene", result.sceneId},
                    {"frameIndex", f},
                    {"pipelineFeatures", {
                        {"localLightMode", config.params.localLightMode},
                        {"shaderPath", isRefMode ? "replay_local_reference.comp" : "replay_local_game.comp"},
                        {"preTruncationTraversal", isRefMode},
                        {"globalMaxActiveLightsCap", isRefMode ? nlohmann::json(nullptr) : nlohmann::json(kHybridMaxActiveLights)},
                        {"clusterMaxLightsCap", isRefMode ? nlohmann::json(nullptr) : nlohmann::json(kHybridClusterMaxLights)},
                        {"maxLocalRaysPerPx", isRefMode ? nlohmann::json(nullptr) : nlohmann::json(effectiveMaxLocalRays)},
                        {"maxProbeRankCount", (isRefMode || isSample3Plus1Mode) ? nlohmann::json(nullptr) : nlohmann::json(kHybridGameMaxProbeCount)},
                        {"minProbeScoreRatio", (isRefMode || isSample3Plus1Mode) ? nlohmann::json(nullptr) : nlohmann::json(kHybridGameMinProbeScoreRatio)},
                        {"visCacheConfigured", !isRefMode && !isSample3Plus1Mode && config.params.visCacheEnabled},
                        {"visCacheOnlyOverBudget", isGameMode},
                        {"perPixelRotation", isGameMode},
                        {"subsampledCacheRefresh", isGameMode},
                        {"sample3Plus1", isSample3Plus1Mode},
                        {"sampleUniformAlpha", isSample3Plus1Mode ? nlohmann::json(config.params.sampleUniformAlpha) : nlohmann::json(nullptr)},
                        {"smallFlameMaxDiskRadius", kHybridGameSmallFlameMaxDiskRadius},
                        {"softShadows", config.params.softShadows},
                        {"softShadowSampler", isRefMode ? "halton23_pcg_cranley_patterson_fp32" : "hybridStableShadowSample"},
                        {"refSpp", isRefMode ? (config.params.softShadows ? config.params.refSpp : 1u) : 1u},
                        {"refSeed", (isRefMode || isSample3Plus1Mode) ? config.params.refSeed : 0u},
                        {"gameQuadRot", isGamePipelineMode && config.params.gameQuadRot},
                        {"activeClusterMask", !isRefMode && config.params.activeClusterMask},
                    }},
                    {"frameLightCounts", {
                        {"cpuActiveLights", activeLights.size()},
                        {"preTruncationLights", activeAllCount},
                        {"frustumPassedLights", frustumPassedCount},
                        {"global1024Lights", activeLocalCount},
                        {"globalDroppedOverflow", droppedOverflowCount},
                    }},
                    {"probePixel", {
                        {"x", probeX},
                        {"y", probeY},
                        {"valid", header.valid != 0u},
                        {"matId", header.matId},
                        {"depthNdc", header.albedoAndDepth.w},
                        {"linearDepth", header.camRelPosAndLinearDepth.w},
                        {"camRelPos", {probePos.x, probePos.y, probePos.z}},
                        {"normal", {probeN.x, probeN.y, probeN.z}},
                        {"viewDir", {probeV.x, probeV.y, probeV.z}},
                        {"albedo", {probeAlbedo.r, probeAlbedo.g, probeAlbedo.b}},
                        {"roughness", probeRoughness},
                        {"cluster", {
                            {"tileX", header.tileX},
                            {"tileY", header.tileY},
                            {"sliceZ", header.sliceZ},
                            {"clusterId", header.clusterId},
                            {"count", header.clusterCount},
                            {"overflow", header.clusterOverflow},
                        }},
                        {"selection", {
                            {"candCount", header.candCount},
                            {"maxLocalRays", header.maxLocalRays},
                            {"visCacheActive", header.visCacheEnabled != 0u},
                            {"maxProbeCount", header.maxProbeCount},
                            {"minProbeScore", header.finalSrgbAndMinProbe.w},
                            {"rotCand", header.rotCand},
                        }},
                        {"gpuLocalDirectLinearRgb", {gpuLocal.x, gpuLocal.y, gpuLocal.z}},
                        {"gpuLocalDirectLinearLuma", gpuLuma},
                        {"gpuFinalSrgb", {header.finalSrgbAndMinProbe.x, header.finalSrgbAndMinProbe.y, header.finalSrgbAndMinProbe.z}},
                        {"analyticalUnoccludedSumRgb", {analyticalSum.x, analyticalSum.y, analyticalSum.z}},
                        {"analyticalUnoccludedSumLuma", analyticalLuma},
                        {"maxAbsErrorVsAnalyticalUnoccluded", absErrAnalytical},
                        {"relLumaErrorVsAnalyticalUnoccluded", relLumaErrAnalytical},
                    }},
                    {"summary", {
                        {"lightsEnteredCluster", lightsEnteredClusterCount},
                        {"lightsRayTraced", lightsTracedCount},
                        {"lightsVisCacheHit", lightsCacheHitCount},
                        {"lightsSkippedNoEvidence", lightsSkippedNoEvidenceCount},
                        {"skipReasonCounts", skipReasonCounts},
                    }},
                    {"lights", perLightJson},
                };
                if (!writeTextFile(frameDir / "probe-diagnostics.json", probeJson.dump(2) + "\n", writeErr)) {
                    return fail(ExitCode::DeviceOrInternalError, "Failed to write probe-diagnostics.json: " + writeErr);
                }
            }

            result.dumpedFrames.push_back(f);
            result.lastDumpedFrame = f;
            result.hasLastDumpedFrame = true;
        }
    }

    result.framesRendered = static_cast<uint32_t>(result.frameSummaries.size());

    // Step 13: Copy last dumped frame files directly to `<out>/` root so `renderlab compare` works out of the box.
    if (result.hasLastDumpedFrame) {
        const fs::path lastDir = outPath / formatFrameDirName(result.lastDumpedFrame);
        std::vector<const char *> rootFiles = {
            "final.png",
            "sun-visibility.png",
            "albedo.png",
            "normal.png",
            "depth-preview.png",
            "depth.bin",
            "material-id.bin",
        };
        if (config.ddgi) rootFiles.insert(rootFiles.end(), {"indirect.png", "probes.png", "indirect.bin"});
        if (enableLinearLocal) rootFiles.insert(rootFiles.end(), {"local-direct-linear.bin", "local-direct-linear.json"});
        if (enableProbeDiag) rootFiles.push_back("probe-diagnostics.json");
        for (const char *name : rootFiles) {
            fs::copy_file(lastDir / name, outPath / name, fs::copy_options::overwrite_existing, fsEc);
            if (fsEc) {
                return fail(ExitCode::DeviceOrInternalError,
                            std::string("Failed to copy ") + name + " to output root: " + fsEc.message());
            }
        }
        std::string hashErr;
        if (!sha256File(outPath / "final.png", result.lastFinalPngSha256, hashErr) ||
            !sha256File(outPath / "sun-visibility.png", result.lastSunVisPngSha256, hashErr)) {
            return fail(ExitCode::DeviceOrInternalError, hashErr);
        }
    }

    // Step 14: Write frames.csv, gpu-timings.json, ray-counts.json, effective-config.json, run.json.
    {
        std::ostringstream csv;
        csv << "frameIndex,activeSections,triangleCount,surfacePixels,dispatchedRays,occludedRays,"
            << "active_local_lights,local_rays_dispatched,local_rays_lit,local_rays_occluded,"
            << "cluster_overflows,max_cluster_count,skipped_no_evidence,"
            << "vis_cache_hits,vis_cache_misses,vis_cache_writes,active_cluster_count,"
            << "asBuildMs,gbufferMs,clusterMarkMs,lightClusterMs,sunRayQueryMs,totalGpuMs,ddgiUpdateMs,ddgiResolveMs,ddgiReset,"
            << "probesTraced,probesRelocated,probesDisabled,probesReused,ddgiEnvironmentReset,environmentReused\n";
        csv << std::fixed << std::setprecision(4);
        for (const auto &s : result.frameSummaries) {
            csv << s.frameIndex << ","
                << s.activeSections << ","
                << s.triangleCount << ","
                << s.rayCounts.surfacePixels << ","
                << s.rayCounts.dispatchedRays << ","
                << s.rayCounts.occludedRays << ","
                << s.localLightStats.activeLightCount << ","
                << s.localLightStats.localRaysDispatched << ","
                << s.localLightStats.localRaysLit << ","
                << s.localLightStats.localRaysOccluded << ","
                << s.localLightStats.clusterOverflows << ","
                << s.localLightStats.maxClusterCount << ","
                << s.localLightStats.skippedNoEvidence << ","
                << s.localLightStats.visCacheHits << ","
                << s.localLightStats.visCacheMisses << ","
                << s.localLightStats.visCacheWrites << ","
                << s.localLightStats.activeClusterCount << ","
                << s.asBuildMs << ","
                << s.gbufferMs << ","
                << s.clusterMarkMs << ","
                << s.lightClusterMs << ","
                << s.sunRayQueryMs << ","
                << s.totalGpuMs << "," << s.ddgiUpdateMs << "," << s.ddgiResolveMs << "," << s.ddgiReset << ","
                << s.probeStats.traced << "," << s.probeStats.relocated << "," << s.probeStats.disabled << ","
                << s.probeStats.reused << "," << s.ddgiEnvironmentReset << "," << s.probeStats.environmentReused << "\n";
        }
        std::string writeErr;
        auto effective = toJson(result.effectiveParams);
        effective["ddgi"] = config.ddgi;
        effective["ddgi_feedback"] = config.ddgiFeedback;
        if (!writeTextFile(outPath / "frames.csv", csv.str(), writeErr) ||
            !writeTextFile(outPath / "gpu-timings.json", toReplayTimingsJson(result).dump(2) + "\n", writeErr) ||
            !writeTextFile(outPath / "ray-counts.json", toReplayRayCountsJson(result).dump(2) + "\n", writeErr) ||
            !writeTextFile(outPath / "effective-config.json", effective.dump(2) + "\n", writeErr)) {
            return fail(ExitCode::DeviceOrInternalError, writeErr);
        }
    }

    cleanup();

    result.status = "OK";
    result.exitCode = ExitCode::Ok;
    result.activeRenderer = "hybrid";
    result.fallbackReason.clear();
    result.errorMessage.clear();

    std::string runErr;
    if (!writeTextFile(outPath / "run.json", toReplayRunJson(result).dump(2) + "\n", runErr)) {
        result.status = "ERROR";
        result.exitCode = ExitCode::DeviceOrInternalError;
        result.errorMessage = runErr;
    }
    return result;
}

nlohmann::json toReplayTimingsJson(const ReplayResult &result) {
    std::vector<double> updateSeries, resolveSeries;
    nlohmann::json frames = nlohmann::json::array();
    std::vector<double> asSeries, gbufSeries, clusterMarkSeries, clusterSeries, rqSeries, copySeries, totalSeries, cpuSeries;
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
            else if (p.name == "cluster_mark") clusterMarkSeries.push_back(p.durationMs);
            else if (p.name == "light_cluster") clusterSeries.push_back(p.durationMs);
            else if (p.name == "ddgi_update") updateSeries.push_back(p.durationMs);
            else if (p.name == "ddgi_resolve") resolveSeries.push_back(p.durationMs);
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
        {"scene", result.sceneId},
        {"width", result.width},
        {"height", result.height},
        {"frameGeneration", false},
        {"frameRange", {{"start", result.frameStart}, {"end", result.frameEnd}}},
        {"summary", {
            {"asBuildMs", summarizePassSeries(asSeries)},
            {"gbufferRasterMs", summarizePassSeries(gbufSeries)},
            {"clusterMarkMs", summarizePassSeries(clusterMarkSeries)},
            {"lightClusterMs", summarizePassSeries(clusterSeries)},
            {"ddgiUpdateMs", summarizePassSeries(updateSeries)},
            {"ddgiResolveMs", summarizePassSeries(resolveSeries)},
            {"sunShadowRayQueryMs", summarizePassSeries(rqSeries)},
            {"readbackCopyMs", summarizePassSeries(copySeries)},
            {"gpuTotalMs", summarizePassSeries(totalSeries)},
            {"cpuRecordSubmitWaitMs", summarizePassSeries(cpuSeries)},
        }},
        {"frames", frames},
    };
}

nlohmann::json toReplayRayCountsJson(const ReplayResult &result) {
    uint64_t totalSurface = 0, totalDispatched = 0, totalOccluded = 0, totalLit = 0;
    uint64_t totalLocalDispatched = 0, totalLocalLit = 0, totalLocalOccluded = 0;
    uint64_t totalClusterOverflows = 0, totalSkippedNoEvidence = 0;
    uint64_t totalVisCacheHits = 0, totalVisCacheMisses = 0, totalVisCacheWrites = 0;
    uint64_t totalActiveClusters = 0;
    uint32_t maxClusterCountOverall = 0;
    for (const auto &s : result.frameSummaries) {
        totalSurface += s.rayCounts.surfacePixels;
        totalDispatched += s.rayCounts.dispatchedRays;
        totalOccluded += s.rayCounts.occludedRays;
        totalLit += s.rayCounts.litRays;
        totalLocalDispatched += s.localLightStats.localRaysDispatched;
        totalLocalLit += s.localLightStats.localRaysLit;
        totalLocalOccluded += s.localLightStats.localRaysOccluded;
        totalClusterOverflows += s.localLightStats.clusterOverflows;
        totalSkippedNoEvidence += s.localLightStats.skippedNoEvidence;
        totalVisCacheHits += s.localLightStats.visCacheHits;
        totalVisCacheMisses += s.localLightStats.visCacheMisses;
        totalVisCacheWrites += s.localLightStats.visCacheWrites;
        totalActiveClusters += s.localLightStats.activeClusterCount;
        maxClusterCountOverall = std::max(maxClusterCountOverall, s.localLightStats.maxClusterCount);
    }

    HybridRayCounts last{};
    HybridLocalLightStats lastLocal{};
    uint32_t lastFrameIdx = result.frameEnd;
    if (!result.frameSummaries.empty()) {
        last = result.frameSummaries.back().rayCounts;
        lastLocal = result.frameSummaries.back().localLightStats;
        lastFrameIdx = result.frameSummaries.back().frameIndex;
    }
    const double lastOccRatio = (last.dispatchedRays > 0u)
                                    ? (static_cast<double>(last.occludedRays) / static_cast<double>(last.dispatchedRays))
                                    : 0.0;
    const double totalOccRatio = (totalDispatched > 0u)
                                     ? (static_cast<double>(totalOccluded) / static_cast<double>(totalDispatched))
                                     : 0.0;

    return nlohmann::json{
        {"schema", "renderlab.ray-counts/1"},
        {"scene", result.sceneId},
        {"frameIndex", lastFrameIdx},
        {"sunMode", result.effectiveParams.sunMode},
        {"surfacePixels", last.surfacePixels},
        {"dispatchedRays", last.dispatchedRays},
        {"occludedRays", last.occludedRays},
        {"litRays", last.litRays},
        {"occludedRatio", lastOccRatio},
        {"active_local_lights", lastLocal.activeLightCount},
        {"local_rays_dispatched", lastLocal.localRaysDispatched},
        {"local_rays_lit", lastLocal.localRaysLit},
        {"local_rays_occluded", lastLocal.localRaysOccluded},
        {"cluster_overflows", lastLocal.clusterOverflows},
        {"max_cluster_count", lastLocal.maxClusterCount},
        {"skipped_no_evidence", lastLocal.skippedNoEvidence},
        {"vis_cache_hits", lastLocal.visCacheHits},
        {"vis_cache_misses", lastLocal.visCacheMisses},
        {"vis_cache_writes", lastLocal.visCacheWrites},
        {"active_cluster_count", lastLocal.activeClusterCount},
        {"totals", {
            {"framesRendered", result.framesRendered},
            {"surfacePixels", totalSurface},
            {"dispatchedRays", totalDispatched},
            {"occludedRays", totalOccluded},
            {"litRays", totalLit},
            {"occludedRatio", totalOccRatio},
            {"local_rays_dispatched", totalLocalDispatched},
            {"local_rays_lit", totalLocalLit},
            {"local_rays_occluded", totalLocalOccluded},
            {"cluster_overflows", totalClusterOverflows},
            {"max_cluster_count", maxClusterCountOverall},
            {"skipped_no_evidence", totalSkippedNoEvidence},
            {"vis_cache_hits", totalVisCacheHits},
            {"vis_cache_misses", totalVisCacheMisses},
            {"vis_cache_writes", totalVisCacheWrites},
            {"active_cluster_count", totalActiveClusters},
        }},
    };
}

nlohmann::json toReplayRunJson(const ReplayResult &result) {
    nlohmann::json j{
        {"schema", "renderlab.result/1"},
        {"milestone", result.ddgi ? "M5" : "M1c"},
        {"ddgi", result.ddgi},
        {"ddgiFeedback", result.ddgiFeedback},
        {"status", result.status},
        {"exitCode", static_cast<int>(result.exitCode)},
        {"requestedRenderer", result.requestedRenderer},
        {"activeRenderer", result.activeRenderer},
        {"fallbackReason", result.fallbackReason},
        {"errorMessage", result.errorMessage},
        {"frameGeneration", false},
        {"sceneId", result.sceneId},
        {"sceneDir", result.sceneDir},
        {"resolution", {{"width", result.width}, {"height", result.height}}},
        {"frameRange", {{"start", result.frameStart}, {"end", result.frameEnd}}},
        {"framesRendered", result.framesRendered},
        {"eventsApplied", result.eventsApplied},
        {"blasBuildsTotal", result.blasBuildsTotal},
        {"dumpedFrames", result.dumpedFrames},
        {"lastDumpedFrame", result.hasLastDumpedFrame ? nlohmann::json(result.lastDumpedFrame) : nlohmann::json(nullptr)},
        {"effectiveConfig", toJson(result.effectiveParams)},
        {"shaders", {
            {"m1c_gbuffer_vert_sha256", result.gbufferVertSha256},
            {"m1c_gbuffer_frag_sha256", result.gbufferFragSha256},
            {"m1c_sun_shadow_comp_sha256", result.sunShadowCompSha256},
            {"replay_local_game_comp_sha256", result.localGameCompSha256},
            {"replay_local_reference_comp_sha256", result.localRefCompSha256},
            {"replay_vis_cache_commit_comp_sha256", result.visCacheCommitSha256},
            {"hybrid_cluster_mark_comp_sha256", result.clusterMarkCompSha256},
            {"hybrid_light_cluster_comp_sha256", result.lightClusterCompSha256},
            {"ddgi_update_sha256", result.ddgiUpdateSha256},
            {"ddgi_resolve_sha256", result.ddgiResolveSha256},
        }},
        {"rayCounts", toReplayRayCountsJson(result)},
        {"outputs", {
            {"framesCsv", "frames.csv"},
            {"gpuTimingsJson", "gpu-timings.json"},
            {"rayCountsJson", "ray-counts.json"},
            {"effectiveConfigJson", "effective-config.json"},
            {"finalPng", "final.png"},
            {"finalPngSha256", result.lastFinalPngSha256},
            {"sunVisibilityPng", "sun-visibility.png"},
            {"sunVisibilityPngSha256", result.lastSunVisPngSha256},
            {"albedoPng", "albedo.png"},
            {"normalPng", "normal.png"},
            {"depthPreviewPng", "depth-preview.png"},
            {"depthBin", "depth.bin"},
            {"materialIdBin", "material-id.bin"},
        }},
    };
    j["effectiveConfig"]["ddgi"] = result.ddgi;
    j["effectiveConfig"]["ddgi_feedback"] = result.ddgiFeedback;
    if (result.ddgi) {
        j["outputs"]["indirectPng"] = "indirect.png";
        j["outputs"]["indirectBin"] = "indirect.bin";
        j["outputs"]["probesPng"] = "probes.png";
    }
    if (result.dumpLinearLocal) {
        j["outputs"]["localDirectLinearBin"] = "local-direct-linear.bin";
        j["outputs"]["localDirectLinearJson"] = "local-direct-linear.json";
    }
    if (result.probeEnabled) {
        j["outputs"]["probeDiagnosticsJson"] = "probe-diagnostics.json";
        j["probePixel"] = {{"x", result.probeX}, {"y", result.probeY}};
    }
    if (result.hasSelectedDevice) {
        j["device"] = toJson(result.selectedDevice);
    }
    return j;
}

} // namespace hybrid_core
