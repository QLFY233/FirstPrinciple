#include "hybrid_core/compare.hpp"
#include "hybrid_core/image_io.hpp"
#include "hybrid_core/m1b_renderer.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/offscreen_renderer.hpp"
#include "hybrid_core/procedural_scene.hpp"
#include "hybrid_core/replay_renderer.hpp"
#include "hybrid_core/rlscene.hpp"
#include "hybrid_core/types.hpp"
#include "hybrid_core/vulkan_doctor.hpp"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#endif

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr const char *kRenderLabVersion = "0.3.0-m1c";

std::filesystem::path getExecutableDir(const char *argv0) {
#ifdef _WIN32
    std::wstring buf(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (len > 0 && len < buf.size()) {
        buf.resize(len);
        return std::filesystem::path(buf).parent_path();
    }
#endif
    if (argv0 != nullptr && argv0[0] != '\0') {
        std::error_code ec;
        auto p = std::filesystem::weakly_canonical(std::filesystem::path(argv0), ec);
        if (!ec && p.has_parent_path()) {
            return p.parent_path();
        }
    }
    return std::filesystem::current_path();
}

bool writeTextFile(const std::filesystem::path &path, const std::string &content, std::string &errOut) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            errOut = "Failed to create directory for " + path.string() + ": " + ec.message();
            return false;
        }
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        errOut = "Failed to open file for writing: " + path.string();
        return false;
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!ofs.good()) {
        errOut = "Failed while writing file: " + path.string();
        return false;
    }
    return true;
}

bool writeBinaryFile(const std::filesystem::path &path, const void *data, size_t bytes, std::string &errOut) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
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
        errOut = "Failed while writing binary file: " + path.string();
        return false;
    }
    return true;
}

bool sha256File(const std::filesystem::path &path, std::string &hashOut, std::string &errOut) {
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
    hashOut = hybrid_core::sha256Hex(data.data(), data.size());
    return true;
}

bool parseUint32Arg(const std::string &s, uint32_t &out) {
    try {
        size_t pos = 0;
        const unsigned long v = std::stoul(s, &pos, 10);
        if (pos != s.size() || v > 0xFFFFFFFFul) return false;
        out = static_cast<uint32_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseUint64Arg(const std::string &s, uint64_t &out) {
    try {
        size_t pos = 0;
        const unsigned long long v = std::stoull(s, &pos, 10);
        if (pos != s.size()) return false;
        out = static_cast<uint64_t>(v);
        return true;
    } catch (...) {
        return false;
    }
}

bool parseIntArg(const std::string &s, int &out) {
    try {
        size_t pos = 0;
        const int v = std::stoi(s, &pos, 10);
        if (pos != s.size()) return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

bool parseDoubleArg(const std::string &s, double &out) {
    try {
        size_t pos = 0;
        const double v = std::stod(s, &pos);
        if (pos != s.size()) return false;
        out = v;
        return true;
    } catch (...) {
        return false;
    }
}

void printHelp() {
    std::cout
        << "Radiante RenderLab " << kRenderLabVersion << " (headless Vulkan Hybrid offscreen host)\n"
        << "\n"
        << "Usage:\n"
        << "  renderlab doctor [--json <path>] [--device <index>]\n"
        << "  renderlab validate --scene <dir> [--json <path>]\n"
        << "  renderlab generate-fixture --out <dir> [--preset default|m4a-local-light|m4b-soft-shadow-cache|m5-ddgi|local-light-diag]\n"
        << "                             [--scenario equal|front6-occluded|global-cap|soft-penumbra|all-occluded] [--lights N] [--frames N]\n"
        << "  renderlab render [--scene triangle|single-block|room] [--width 1280] [--height 720]\n"
        << "                   [--frames 5] [--device <index>] [--shader-dir <dir>] [--out <dir>]\n"
        << "                   [--config <json>] [--set key=value ...] [--dump all]\n"
        << "                   [--require-renderer hybrid]\n"
        << "  renderlab replay --scene <dir> [--frames A:B] [--dump-frames 0,60,120,179]\n"
        << "                   [--width W] [--height H] [--device <index>] [--shader-dir <dir>]\n"
        << "                   [--config <json>] [--set key=value ...] [--soft-shadows [on|off]]\n"
        << "                   [--local-light-mode legacy|game|game-sample3plus1|reference] [--ref-spp N] [--ref-seed N]\n"
        << "                   [--probe-pixel X,Y] [--dump-linear-local]\n"
        << "                   [--active-cluster-mask on|off] [--ddgi [--ddgi-feedback]] [--require-renderer hybrid]\n"
        << "                   --out <dir>\n"
        << "  renderlab compare --reference <dirA> --candidate <dirB> [--profile inspect|regression]\n"
        << "                    [--expect-same-geometry] [--expect-shadow-diff]\n"
        << "                    [--min-shadow-diff 0.005] [--max-depth-diff 1e-5]\n"
        << "                    [--max-mae 0.002] [--max-diff 0.02] [--max-material-mismatches 0]\n"
        << "                    [--out <dir>]\n"
        << "  renderlab --version\n"
        << "  renderlab --help\n"
        << "\n"
        << "Exit codes:\n"
        << "  0  Success\n"
        << "  2  Invalid arguments or unsupported scene\n"
        << "  3  BLOCKED: missing Vulkan loader, device, or required Hybrid capabilities\n"
        << "  4  Shader or interface mismatch\n"
        << "  5  Visual / geometry regression failed\n"
        << "  6  Performance regression failed\n"
        << "  7  Device lost or internal error\n";
}

void printDoctorSummary(const hybrid_core::DoctorReport &report) {
    std::cout << "=== RenderLab Doctor (" << report.schema << ") ===\n";
    std::cout << "Status: " << report.status << " (exitCode=" << static_cast<int>(report.exitCode) << ")\n";
    std::cout << "Vulkan Loader: " << (report.loaderAvailable ? "available" : "UNAVAILABLE");
    if (!report.instanceApiVersion.empty()) {
        std::cout << " (instance API " << report.instanceApiVersion << ")";
    }
    std::cout << "\n";

    if (!report.blockedReason.empty()) {
        std::cout << "Blocked Reason: " << report.blockedReason << "\n";
    }

    std::cout << "Devices enumerated: " << report.devices.size() << "\n";
    for (const auto &dev : report.devices) {
        const double vramMiB = static_cast<double>(dev.totalDeviceLocalBytes) / (1024.0 * 1024.0);
        std::cout << "\n  [" << dev.index << "] " << dev.deviceName << " (" << dev.deviceType << ")\n";
        std::cout << "      API: " << dev.apiVersion << " | Vendor: 0x" << std::hex << dev.vendorId
                  << " | Device: 0x" << dev.deviceId << std::dec << "\n";
        if (!dev.driverName.empty() || !dev.driverInfo.empty()) {
            std::cout << "      Driver: " << dev.driverName << " (" << dev.driverInfo << ")\n";
        }
        std::cout << "      UUID: " << dev.deviceUuid;
        if (dev.luidValid) {
            std::cout << " | LUID: " << dev.deviceLuid;
        }
        std::cout << "\n";
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "      Device-Local VRAM: " << vramMiB << " MiB";
        if (dev.memoryBudgetExtensionSupported) {
            const double budgetMiB = static_cast<double>(dev.totalDeviceLocalBudgetBytes) / (1024.0 * 1024.0);
            const double usageMiB = static_cast<double>(dev.totalDeviceLocalUsageBytes) / (1024.0 * 1024.0);
            std::cout << " (VK_EXT_memory_budget: budget=" << budgetMiB << " MiB, usage=" << usageMiB << " MiB)";
        } else {
            std::cout << " (VK_EXT_memory_budget unavailable)";
        }
        std::cout << "\n";
        std::cout << "      timestampPeriod: " << dev.timestampPeriodNs
                  << " ns | selectedQueueFamily: " << dev.selectedQueueFamilyIndex << "\n";
        std::cout << "      Hybrid Capable: " << (dev.hybridCapable ? "YES" : "NO");
        if (!dev.missingRequired.empty()) {
            std::cout << " (missing: ";
            for (size_t i = 0; i < dev.missingRequired.size(); ++i) {
                if (i > 0) std::cout << ", ";
                std::cout << dev.missingRequired[i];
            }
            std::cout << ")";
        }
        std::cout << "\n";
    }

    if (report.selectedDeviceIndex >= 0) {
        std::cout << "\nSelected Device Index: " << report.selectedDeviceIndex << "\n";
    }
}

int cmdDoctor(int argc, char **argv) {
    std::string jsonPath;
    int deviceIndex = -1;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--json") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --json\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            jsonPath = argv[++i];
        } else if (arg == "--device") {
            if (i + 1 >= argc || !parseIntArg(argv[++i], deviceIndex) || deviceIndex < 0) {
                std::cerr << "Invalid value for --device\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else {
            std::cerr << "Unknown doctor argument: " << arg << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    const hybrid_core::DoctorReport report = hybrid_core::runVulkanDoctor(deviceIndex);
    printDoctorSummary(report);

    if (!jsonPath.empty()) {
        std::string err;
        const std::string serialized = hybrid_core::toJson(report).dump(2) + "\n";
        if (!writeTextFile(jsonPath, serialized, err)) {
            std::cerr << "Error: " << err << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }
        std::cout << "Wrote doctor JSON: " << jsonPath << "\n";
    }

    return static_cast<int>(report.exitCode);
}

std::string resolveDefaultShaderDir(const char *argv0) {
    const std::filesystem::path exeDir = getExecutableDir(argv0);
    const std::filesystem::path candidate1 = exeDir / "shaders" / "world" / "hybrid";
    const std::filesystem::path candidate2 = exeDir.parent_path() / "shaders" / "world" / "hybrid";
    if (std::filesystem::exists(candidate1)) return candidate1.string();
    if (std::filesystem::exists(candidate2)) return candidate2.string();
    return candidate1.string();
}

int cmdRender(int argc, char **argv) {
    std::string scene = "triangle";
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t frames = 5;
    int deviceIndex = -1;
    std::string shaderDir;
    std::string outDir = "results/render";
    std::string requireRenderer = "hybrid";
    std::string configJsonPath;
    std::vector<std::string> setOverrides;
    std::string dumpMode = "all";

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--scene") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            scene = argv[++i];
        } else if (arg == "--width") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], width)) {
                std::cerr << "Invalid value for --width\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--height") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], height)) {
                std::cerr << "Invalid value for --height\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--frames") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], frames)) {
                std::cerr << "Invalid value for --frames\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--device") {
            if (i + 1 >= argc || !parseIntArg(argv[++i], deviceIndex) || deviceIndex < 0) {
                std::cerr << "Invalid value for --device\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--shader-dir") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            shaderDir = argv[++i];
        } else if (arg == "--out") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            outDir = argv[++i];
        } else if (arg == "--config") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            configJsonPath = argv[++i];
        } else if (arg == "--set") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            setOverrides.emplace_back(argv[++i]);
        } else if (arg == "--dump") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            dumpMode = argv[++i];
        } else if (arg == "--require-renderer") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            requireRenderer = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else {
            std::cerr << "Unknown render argument: " << arg << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    if (requireRenderer != "hybrid") {
        std::cerr << "Unsupported --require-renderer '" << requireRenderer << "'. Expected 'hybrid'.\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }
    if (dumpMode != "all" && dumpMode != "final") {
        std::cerr << "Unsupported --dump '" << dumpMode << "'. Expected 'all' or 'final'.\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    if (shaderDir.empty()) {
        shaderDir = resolveDefaultShaderDir(argv[0]);
    }

    const std::filesystem::path outPath(outDir);
    std::error_code ec;
    std::filesystem::create_directories(outPath, ec);
    if (ec) {
        std::cerr << "Failed to create output directory '" << outDir << "': " << ec.message() << "\n";
        return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
    }

    // Legacy M1a triangle path preserved intact.
    if (scene == "triangle") {
        hybrid_core::OffscreenRenderConfig cfg{};
        cfg.width = width;
        cfg.height = height;
        cfg.frames = frames;
        cfg.deviceIndex = deviceIndex;
        cfg.scene = scene;
        cfg.shaderDir = shaderDir;

        const hybrid_core::OffscreenRenderResult result = hybrid_core::renderOffscreen(cfg);
        const std::filesystem::path colorPngPath = outPath / "color.png";
        const std::filesystem::path timingsPath = outPath / "gpu-timings.json";
        const std::filesystem::path runJsonPath = outPath / "run.json";
        std::string colorPngSha256, writeErr;

        if (result.exitCode == hybrid_core::ExitCode::Ok) {
            if (!hybrid_core::writePngRgba8(colorPngPath.string(), result.width, result.height, result.rgba8Pixels.data(), writeErr) ||
                !sha256File(colorPngPath, colorPngSha256, writeErr) ||
                !writeTextFile(timingsPath, hybrid_core::toGpuTimingsJson(result).dump(2) + "\n", writeErr)) {
                std::cerr << "Error writing M1a outputs: " << writeErr << "\n";
                return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
            }
        }
        const std::string runText = hybrid_core::toRunJson(
                                        result,
                                        result.exitCode == hybrid_core::ExitCode::Ok ? "color.png" : "",
                                        colorPngSha256,
                                        result.exitCode == hybrid_core::ExitCode::Ok ? "gpu-timings.json" : "")
                                        .dump(2) +
                                    "\n";
        if (!writeTextFile(runJsonPath, runText, writeErr)) {
            std::cerr << "Error writing run.json: " << writeErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }
        if (result.exitCode != hybrid_core::ExitCode::Ok) {
            std::cerr << "Render " << result.status << " (exitCode=" << static_cast<int>(result.exitCode)
                      << "): " << result.errorMessage << "\n";
            return static_cast<int>(result.exitCode);
        }
        std::cout << "=== RenderLab Offscreen Render (triangle) ===\n";
        std::cout << "Outputs: " << colorPngPath.string() << " (sha256=" << colorPngSha256 << ")\n";
        return 0;
    }

    // M1b Hybrid scenes ("single-block", "room"): apply --config then --set overrides.
    hybrid_core::HybridRenderConfig hcfg{};
    hcfg.width = width;
    hcfg.height = height;
    hcfg.frames = frames;
    hcfg.deviceIndex = deviceIndex;
    hcfg.scene = scene;
    hcfg.shaderDir = shaderDir;

    std::string cfgErr;
    if (!configJsonPath.empty() && !hybrid_core::loadSceneParamsJsonFile(configJsonPath, hcfg.params, cfgErr)) {
        std::cerr << "Config error: " << cfgErr << "\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }
    for (const auto &kv : setOverrides) {
        if (!hybrid_core::applySceneParamOverride(hcfg.params, kv, cfgErr)) {
            std::cerr << "Config override error: " << cfgErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    const hybrid_core::HybridRenderResult result = hybrid_core::renderHybridM1b(hcfg);

    std::string finalSha, sunVisSha, writeErr;
    if (result.exitCode == hybrid_core::ExitCode::Ok) {
        const auto finalPngPath = outPath / "final.png";
        const auto sunVisPngPath = outPath / "sun-visibility.png";
        if (!hybrid_core::writePngRgba8(finalPngPath.string(), result.width, result.height, result.finalRgba8.data(), writeErr) ||
            !sha256File(finalPngPath, finalSha, writeErr) ||
            !hybrid_core::writePngRgba8(sunVisPngPath.string(), result.width, result.height, result.sunVisibilityRgba8.data(), writeErr) ||
            !sha256File(sunVisPngPath, sunVisSha, writeErr)) {
            std::cerr << "Error writing primary PNGs: " << writeErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }

        if (dumpMode == "all") {
            if (!hybrid_core::writePngRgba8((outPath / "albedo.png").string(), result.width, result.height, result.albedoRgba8.data(), writeErr) ||
                !hybrid_core::writePngRgba8((outPath / "normal.png").string(), result.width, result.height, result.normalPreviewRgba8.data(), writeErr) ||
                !hybrid_core::writePngRgba8((outPath / "depth-preview.png").string(), result.width, result.height, result.depthPreviewRgba8.data(), writeErr) ||
                !writeBinaryFile(outPath / "depth.bin", result.depthFloat32.data(), result.depthFloat32.size() * sizeof(float), writeErr) ||
                !writeBinaryFile(outPath / "material-id.bin", result.materialIds.data(), result.materialIds.size() * sizeof(uint32_t), writeErr)) {
                std::cerr << "Error writing M1b layer dumps: " << writeErr << "\n";
                return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
            }
        }

        if (!writeTextFile(outPath / "ray-counts.json", hybrid_core::toHybridRayCountsJson(result).dump(2) + "\n", writeErr) ||
            !writeTextFile(outPath / "gpu-timings.json", hybrid_core::toHybridTimingsJson(result).dump(2) + "\n", writeErr) ||
            !writeTextFile(outPath / "effective-config.json", hybrid_core::toJson(result.effectiveParams).dump(2) + "\n", writeErr)) {
            std::cerr << "Error writing M1b JSON metadata: " << writeErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }
    }

    if (!writeTextFile(outPath / "run.json", hybrid_core::toHybridRunJson(result, finalSha, sunVisSha).dump(2) + "\n", writeErr)) {
        std::cerr << "Error writing run.json: " << writeErr << "\n";
        return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
    }

    if (result.exitCode != hybrid_core::ExitCode::Ok) {
        std::cerr << "Render " << result.status << " (exitCode=" << static_cast<int>(result.exitCode)
                  << "): " << result.errorMessage << "\n";
        return static_cast<int>(result.exitCode);
    }

    const auto timingSummary = hybrid_core::toHybridTimingsJson(result)["summary"];
    std::cout << "=== RenderLab Hybrid M1b (" << result.scene << ") ===\n";
    std::cout << "Device: " << result.selectedDevice.deviceName << " (API " << result.selectedDevice.apiVersion << ")\n";
    std::cout << "Resolution: " << result.width << "x" << result.height << " | Frames: " << result.frames
              << " | Shared Geometry: " << result.vertexCount << " verts / " << result.triangleCount << " tris\n";
    std::cout << "Config: sun.mode=" << result.effectiveParams.sunMode
              << " wall.present=" << (result.effectiveParams.wallPresent ? "true" : "false")
              << " pillar.present=" << (result.effectiveParams.pillarPresent ? "true" : "false") << "\n";
    std::cout << "Ray Counts: surfacePixels=" << result.rayCounts.surfacePixels
              << " dispatchedRays=" << result.rayCounts.dispatchedRays
              << " occludedRays=" << result.rayCounts.occludedRays
              << " litRays=" << result.rayCounts.litRays << "\n";
    std::cout << std::fixed << std::setprecision(4);
    std::cout << "GPU P50 (ms): as_build=" << timingSummary["asBuildMs"]["p50Ms"].get<double>()
              << " gbuffer=" << timingSummary["gbufferRasterMs"]["p50Ms"].get<double>()
              << " sun_ray_query=" << timingSummary["sunShadowRayQueryMs"]["p50Ms"].get<double>()
              << " total=" << timingSummary["gpuTotalMs"]["p50Ms"].get<double>() << "\n";
    if (result.analyticalDepth.enabled) {
        std::cout << std::setprecision(7);
        std::cout << "Analytical Center Depth: expected=" << result.analyticalDepth.expectedDepthNdc
                  << " actual=" << result.analyticalDepth.actualDepthNdc
                  << " absErr=" << result.analyticalDepth.absDepthError
                  << " matId=" << result.analyticalDepth.actualMaterialId
                  << " (" << (result.analyticalDepth.passed ? "PASS" : "FAIL") << ")\n";
    }
    std::cout << "Output dir: " << outPath.string() << "\n";

    if (result.analyticalDepth.enabled && !result.analyticalDepth.passed) {
        std::cerr << "Analytical depth check FAILED!\n";
        return static_cast<int>(hybrid_core::ExitCode::VisualRegression);
    }
    return 0;
}

int cmdCompare(int argc, char **argv) {
    hybrid_core::CompareOptions opt{};

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--reference") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            opt.referenceDir = argv[++i];
        } else if (arg == "--candidate") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            opt.candidateDir = argv[++i];
        } else if (arg == "--out") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            opt.outDir = argv[++i];
        } else if (arg == "--profile") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            opt.profile = argv[++i];
        } else if (arg == "--expect-same-geometry") {
            opt.expectSameGeometry = true;
        } else if (arg == "--expect-shadow-diff") {
            opt.expectShadowDiff = true;
        } else if (arg == "--min-shadow-diff") {
            if (i + 1 >= argc || !parseDoubleArg(argv[++i], opt.minShadowChangedRatio)) {
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--max-depth-diff") {
            if (i + 1 >= argc || !parseDoubleArg(argv[++i], opt.maxDepthDiff)) {
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--max-mae") {
            if (i + 1 >= argc || !parseDoubleArg(argv[++i], opt.maxFinalMae)) {
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--max-diff") {
            if (i + 1 >= argc || !parseDoubleArg(argv[++i], opt.maxFinalMaxDiff)) {
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--max-material-mismatches") {
            if (i + 1 >= argc || !parseUint64Arg(argv[++i], opt.maxMaterialMismatches)) {
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else {
            std::cerr << "Unknown compare argument: " << arg << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    if (opt.referenceDir.empty() || opt.candidateDir.empty()) {
        std::cerr << "compare requires --reference <dirA> and --candidate <dirB>\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    const hybrid_core::CompareResult res = hybrid_core::compareRenderDirectories(opt);
    std::cout << "=== RenderLab Compare (" << res.profile << ") ===\n";
    std::cout << "Status: " << res.status << " (exitCode=" << static_cast<int>(res.exitCode) << ")\n";
    std::cout << std::fixed << std::setprecision(6);
    if (res.finalDiff.compared) {
        std::cout << "Final RGB: changedPixels=" << res.finalDiff.changedPixels << "/" << res.finalDiff.totalPixels
                  << " (" << (res.finalDiff.changedPixelRatio * 100.0) << "%)"
                  << " MAE=" << res.finalDiff.meanAbsDiff
                  << " MaxDiff=" << res.finalDiff.maxAbsDiff << "\n";
    }
    if (res.sunVisDiff.compared) {
        std::cout << "Sun Visibility: changedPixels=" << res.sunVisDiff.changedPixels << "/" << res.sunVisDiff.totalPixels
                  << " (" << (res.sunVisDiff.changedPixelRatio * 100.0) << "%)"
                  << " MAE=" << res.sunVisDiff.meanAbsDiff << "\n";
    }
    if (res.depthDiff.compared) {
        std::cout << "Depth (D32F): changedPixels=" << res.depthDiff.changedPixels
                  << " maxAbsDiff=" << res.depthDiff.maxAbsDiff
                  << " p95AbsDiff=" << res.depthDiff.p95AbsDiff << "\n";
    }
    if (res.materialDiff.compared) {
        std::cout << "Material ID: mismatchedPixels=" << res.materialDiff.mismatchedPixels
                  << " (" << (res.materialDiff.mismatchedRatio * 100.0) << "%)\n";
    }
    if (res.linearLocalDiff.compared) {
        std::cout << "Linear Local Direct (FP32): surfacePixels=" << res.linearLocalDiff.surfacePixels
                  << " MAE=" << res.linearLocalDiff.meanAbsError
                  << " RMSE=" << res.linearLocalDiff.rmse
                  << " MaxErr=" << res.linearLocalDiff.maxAbsError
                  << " RelLumaErr=" << (res.linearLocalDiff.relativeLumaError * 100.0) << "%"
                  << " SignedBias=" << (res.linearLocalDiff.signedLumaBiasRatio * 100.0) << "%"
                  << " leakPx=" << res.linearLocalDiff.leakPixels
                  << " deficitPx=" << res.linearLocalDiff.deficitPixels << "\n";
    }
    if (!res.errorMessage.empty()) {
        std::cerr << "Detail: " << res.errorMessage << "\n";
    }
    return static_cast<int>(res.exitCode);
}

bool parseFrameRangeArg(const std::string &s, uint32_t &startOut, uint32_t &endOut) {
    const size_t colon = s.find(':');
    if (colon == std::string::npos) {
        if (!parseUint32Arg(s, startOut)) return false;
        endOut = startOut;
        return true;
    }
    if (colon == 0 || colon + 1 >= s.size() || s.find(':', colon + 1) != std::string::npos) {
        return false;
    }
    if (!parseUint32Arg(s.substr(0, colon), startOut) || !parseUint32Arg(s.substr(colon + 1), endOut)) {
        return false;
    }
    return startOut <= endOut;
}

bool parseUint32ListArg(const std::string &s, std::vector<uint32_t> &out) {
    out.clear();
    if (s.empty()) return false;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t comma = s.find(',', pos);
        if (comma == std::string::npos) comma = s.size();
        const std::string token = s.substr(pos, comma - pos);
        uint32_t v = 0;
        if (token.empty() || !parseUint32Arg(token, v)) return false;
        out.push_back(v);
        if (comma == s.size()) break;
        pos = comma + 1;
    }
    return !out.empty();
}

int cmdValidate(int argc, char **argv) {
    std::string sceneDir;
    std::string jsonPath;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--scene") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --scene\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            sceneDir = argv[++i];
        } else if (arg == "--json") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --json\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            jsonPath = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else {
            std::cerr << "Unknown validate argument: " << arg << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    if (sceneDir.empty()) {
        std::cerr << "validate requires --scene <dir>\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    hybrid_core::RlValidationReport report{};
    std::string err;
    const bool ok = hybrid_core::validateRlScene(sceneDir, report, err);

    std::cout << "=== RenderLab Scene Validate (" << (report.manifest.schema.empty() ? "unknown" : report.manifest.schema) << ") ===\n";
    std::cout << "Status: " << (ok ? "OK" : "ERROR") << " (exitCode=" << static_cast<int>(report.exitCode) << ")\n";
    if (ok) {
        std::cout << "Scene ID: " << report.manifest.id << " | Frames: [" << report.manifest.frameFirst
                  << ".." << report.manifest.frameLast << "] (" << report.frameCount << " records)\n";
        std::cout << "Buffers: " << report.bufferCount
                  << " | Textures: " << report.textureCount
                  << " | Initial Sections: " << report.initialSectionCount
                  << " (" << report.totalInitialVertices << " verts / " << report.totalInitialTriangles << " tris)\n";
        std::cout << "Events: " << report.eventCount
                  << " | Verified Bytes: " << report.totalVerifiedBytes << "\n";
    } else {
        std::cerr << "Validation Error: " << err << "\n";
    }

    if (!jsonPath.empty()) {
        std::string wErr;
        if (!writeTextFile(jsonPath, hybrid_core::toJson(report).dump(2) + "\n", wErr)) {
            std::cerr << "Error writing validation JSON: " << wErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }
    }

    return static_cast<int>(report.exitCode);
}

int cmdGenerateFixture(int argc, char **argv) {
    std::string outDir;
    std::string preset = "default";
    std::string scenario = "equal";
    uint32_t lights = 0;
    uint32_t frames = 0;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--out") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --out\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            outDir = argv[++i];
        } else if (arg == "--preset") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --preset\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            preset = argv[++i];
        } else if (arg == "--scenario") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --scenario\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            scenario = argv[++i];
        } else if (arg == "--lights") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], lights) || lights == 0) {
                std::cerr << "Invalid value for --lights\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--frames") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], frames) || frames == 0) {
                std::cerr << "Invalid value for --frames\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else {
            std::cerr << "Unknown generate-fixture argument: " << arg << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    if (outDir.empty()) {
        std::cerr << "generate-fixture requires --out <dir>\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    std::string err;
    bool ok = false;
    if (preset == "default") {
        if (frames == 0) frames = 180u;
        ok = hybrid_core::generateProceduralRlSceneFixture(outDir, frames, err);
    } else if (preset == "m4a-local-light") {
        if (frames == 0) frames = 80u;
        ok = hybrid_core::generateM4aLocalLightFixture(outDir, frames, err);
    } else if (preset == "m4b-soft-shadow-cache") {
        if (frames == 0) frames = 60u;
        ok = hybrid_core::generateM4bSoftShadowCacheFixture(outDir, frames, err);
    } else if (preset == "m5-ddgi") {
        if (frames == 0) frames = 256u;
        if (frames < 16u || frames > 100000u) {
            std::cerr << "m5-ddgi requires 16..100000 frames.\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
        ok = hybrid_core::generateM5DdgiFixture(outDir, frames, err);
    } else if (preset == "local-light-diag") {
        if (frames == 0) {
            if (scenario == "global-cap") frames = 4u;
            else if (scenario == "soft-penumbra") frames = 2u;
            else frames = 16u;
        }
        if (lights == 0) {
            if (scenario == "global-cap") lights = 1025u;
            else if (scenario == "front6-occluded") lights = 7u;
            else if (scenario == "all-occluded") lights = 8u;
            else if (scenario == "soft-penumbra") lights = 1u;
            else lights = 4u;
        }
        ok = hybrid_core::generateLocalLightDiagFixture(outDir, scenario, lights, frames, err);
    } else {
        std::cerr << "Unknown --preset '" << preset << "'. Supported: default, m4a-local-light, m4b-soft-shadow-cache, m5-ddgi, local-light-diag\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    if (!ok) {
        std::cerr << "Fixture generation failed: " << err << "\n";
        return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
    }

    std::cout << "=== RenderLab Procedural .rlscene Fixture Generated ===\n";
    std::cout << "Output: " << outDir << " | Preset: " << preset << " | Frames: " << frames
              << " | Schema: " << hybrid_core::rlscene_v1::kSchema << "\n";
    return 0;
}

int cmdReplay(int argc, char **argv) {
    hybrid_core::ReplayConfig cfg{};
    std::string requireRenderer = "hybrid";
    std::string configJsonPath;
    std::vector<std::string> setOverrides;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--scene") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            cfg.sceneDir = argv[++i];
        } else if (arg == "--out") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            cfg.outDir = argv[++i];
        } else if (arg == "--frames") {
            if (i + 1 >= argc || !parseFrameRangeArg(argv[++i], cfg.frameStart, cfg.frameEnd)) {
                std::cerr << "Invalid value for --frames (expected A:B or A)\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            cfg.hasFrameRange = true;
        } else if (arg == "--dump-frames") {
            if (i + 1 >= argc || !parseUint32ListArg(argv[++i], cfg.dumpFrames)) {
                std::cerr << "Invalid value for --dump-frames (expected comma-separated frame indices)\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--width") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], cfg.widthOverride) || cfg.widthOverride == 0) {
                std::cerr << "Invalid value for --width\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--height") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], cfg.heightOverride) || cfg.heightOverride == 0) {
                std::cerr << "Invalid value for --height\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--device") {
            if (i + 1 >= argc || !parseIntArg(argv[++i], cfg.deviceIndex) || cfg.deviceIndex < 0) {
                std::cerr << "Invalid value for --device\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--shader-dir") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            cfg.shaderDir = argv[++i];
        } else if (arg == "--config") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            configJsonPath = argv[++i];
        } else if (arg == "--set") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            setOverrides.emplace_back(argv[++i]);
        } else if (arg == "--soft-shadows") {
            if (i + 1 < argc) {
                const std::string next = argv[i + 1];
                if (next == "on" || next == "off" || next == "true" || next == "false" || next == "1" || next == "0") {
                    setOverrides.emplace_back("shadow.soft=" + next);
                    ++i;
                } else {
                    setOverrides.emplace_back("shadow.soft=true");
                }
            } else {
                setOverrides.emplace_back("shadow.soft=true");
            }
        } else if (arg == "--no-soft-shadows") {
            setOverrides.emplace_back("shadow.soft=false");
        } else if (arg == "--local-light-mode") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --local-light-mode\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            setOverrides.emplace_back(std::string("local_light.mode=") + argv[++i]);
        } else if (arg == "--ref-spp") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --ref-spp\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            setOverrides.emplace_back(std::string("local_light.ref_spp=") + argv[++i]);
        } else if (arg == "--ref-seed") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --ref-seed\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            setOverrides.emplace_back(std::string("local_light.ref_seed=") + argv[++i]);
        } else if (arg == "--probe-pixel") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --probe-pixel (expected X,Y)\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            std::vector<uint32_t> coords;
            if (!parseUint32ListArg(argv[++i], coords) || coords.size() != 2u) {
                std::cerr << "Invalid --probe-pixel (expected X,Y)\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            cfg.hasProbePixel = true;
            cfg.probeX = coords[0];
            cfg.probeY = coords[1];
        } else if (arg == "--dump-linear-local") {
            cfg.dumpLinearLocal = true;
        } else if (arg == "--ddgi") {
            cfg.ddgi = true;
        } else if (arg == "--ddgi-feedback") {
            cfg.ddgiFeedback = true;
        } else if (arg == "--active-cluster-mask") {
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                setOverrides.emplace_back(std::string("cluster.active_mask=") + argv[++i]);
            } else {
                setOverrides.emplace_back("cluster.active_mask=true");
            }
        } else if (arg == "--require-renderer") {
            if (i + 1 >= argc) return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            requireRenderer = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            printHelp();
            return 0;
        } else {
            std::cerr << "Unknown replay argument: " << arg << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }

    if (requireRenderer != "hybrid") {
        std::cerr << "Unsupported --require-renderer '" << requireRenderer << "'. Expected 'hybrid'.\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }
    if (cfg.sceneDir.empty() || cfg.outDir.empty()) {
        std::cerr << "replay requires --scene <dir> and --out <dir>\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    std::string cfgErr;
    bool configDdgi = false;
    bool configFeedback = false;
    if (!configJsonPath.empty() &&
        !hybrid_core::loadSceneParamsJsonFile(configJsonPath, cfg.params, cfgErr, &configDdgi, &configFeedback)) {
        std::cerr << "Config error: " << cfgErr << "\n";
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }
    cfg.ddgi = cfg.ddgi || configDdgi;
    cfg.ddgiFeedback = cfg.ddgiFeedback || configFeedback;
    for (const auto &kv : setOverrides) {
        if (!hybrid_core::applySceneParamOverride(cfg.params, kv, cfgErr)) {
            std::cerr << "Config override error: " << cfgErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
        }
    }
    if (cfg.shaderDir.empty()) {
        cfg.shaderDir = resolveDefaultShaderDir(argv[0]);
    }

    const hybrid_core::ReplayResult res = hybrid_core::replayRlScene(cfg);
    if (res.exitCode != hybrid_core::ExitCode::Ok) {
        std::cerr << "Replay " << res.status << " (exitCode=" << static_cast<int>(res.exitCode)
                  << "): " << res.errorMessage << "\n";
        return static_cast<int>(res.exitCode);
    }

    const auto timingSummary = hybrid_core::toReplayTimingsJson(res)["summary"];
    std::cout << "=== RenderLab Hybrid " << (res.ddgi ? "M5 DDGI" : "M1c") << " Replay (" << res.sceneId << ") ===\n";
    std::cout << "Device: " << res.selectedDevice.deviceName << " (API " << res.selectedDevice.apiVersion << ")\n";
    std::cout << "Resolution: " << res.width << "x" << res.height
              << " | Frames: [" << res.frameStart << ".." << res.frameEnd << "] (" << res.framesRendered << " rendered)\n";
    std::cout << "Events Applied: " << res.eventsApplied
              << " | BLAS Builds: " << res.blasBuildsTotal
              << " | Dumped Frames: " << res.dumpedFrames.size() << "\n";
    std::cout << std::fixed << std::setprecision(4);
    if (res.ddgi) {
        std::cout << "DDGI P50 (ms): update=" << timingSummary["ddgiUpdateMs"]["p50Ms"].get<double>()
                  << " resolve=" << timingSummary["ddgiResolveMs"]["p50Ms"].get<double>() << "\n";
    }
    std::cout << "GPU P50 (ms): as_build=" << timingSummary["asBuildMs"]["p50Ms"].get<double>()
              << " gbuffer=" << timingSummary["gbufferRasterMs"]["p50Ms"].get<double>()
              << " cluster_mark=" << timingSummary["clusterMarkMs"]["p50Ms"].get<double>()
              << " light_cluster=" << timingSummary["lightClusterMs"]["p50Ms"].get<double>()
              << " sun_ray_query=" << timingSummary["sunShadowRayQueryMs"]["p50Ms"].get<double>()
              << " total=" << timingSummary["gpuTotalMs"]["p50Ms"].get<double>() << "\n";
    std::cout << "GPU P95 (ms): as_build=" << timingSummary["asBuildMs"]["p95Ms"].get<double>()
              << " gbuffer=" << timingSummary["gbufferRasterMs"]["p95Ms"].get<double>()
              << " cluster_mark=" << timingSummary["clusterMarkMs"]["p95Ms"].get<double>()
              << " light_cluster=" << timingSummary["lightClusterMs"]["p95Ms"].get<double>()
              << " sun_ray_query=" << timingSummary["sunShadowRayQueryMs"]["p95Ms"].get<double>()
              << " total=" << timingSummary["gpuTotalMs"]["p95Ms"].get<double>() << "\n";
    std::cout << "Output dir: " << cfg.outDir << "\n";
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        printHelp();
        return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    const std::string cmd = argv[1];
    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        printHelp();
        return 0;
    }
    if (cmd == "--version" || cmd == "-v") {
        std::cout << "renderlab " << kRenderLabVersion << " (hybrid_core, headless Vulkan)\n";
        return 0;
    }
    if (cmd == "doctor") {
        return cmdDoctor(argc, argv);
    }
    if (cmd == "validate") {
        return cmdValidate(argc, argv);
    }
    if (cmd == "generate-fixture") {
        return cmdGenerateFixture(argc, argv);
    }
    if (cmd == "render") {
        return cmdRender(argc, argv);
    }
    if (cmd == "replay") {
        return cmdReplay(argc, argv);
    }
    if (cmd == "compare") {
        return cmdCompare(argc, argv);
    }

    std::cerr << "Unknown command: " << cmd << "\n";
    printHelp();
    return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
}
