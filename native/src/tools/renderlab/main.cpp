#include "hybrid_core/image_io.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/offscreen_renderer.hpp"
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

constexpr const char *kRenderLabVersion = "0.1.0-m1a";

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

void printHelp() {
    std::cout
        << "Radiante RenderLab " << kRenderLabVersion << " (headless Vulkan offscreen host)\n"
        << "\n"
        << "Usage:\n"
        << "  renderlab doctor [--json <path>] [--device <index>]\n"
        << "  renderlab render [--scene triangle] [--width 1280] [--height 720] [--frames 5]\n"
        << "                   [--device <index>] [--shader-dir <dir>] [--out <dir>]\n"
        << "                   [--require-renderer hybrid]\n"
        << "  renderlab --version\n"
        << "  renderlab --help\n"
        << "\n"
        << "Exit codes:\n"
        << "  0  Success\n"
        << "  2  Invalid arguments or unsupported scene\n"
        << "  3  BLOCKED: missing Vulkan loader, device, or required Hybrid capabilities\n"
        << "  4  Shader or interface mismatch\n"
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

int cmdRender(int argc, char **argv) {
    hybrid_core::OffscreenRenderConfig cfg{};
    std::string outDir = "results/m1a";
    std::string requireRenderer = "hybrid";

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--scene") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --scene\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            cfg.scene = argv[++i];
        } else if (arg == "--width") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], cfg.width)) {
                std::cerr << "Invalid value for --width\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--height") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], cfg.height)) {
                std::cerr << "Invalid value for --height\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--frames") {
            if (i + 1 >= argc || !parseUint32Arg(argv[++i], cfg.frames)) {
                std::cerr << "Invalid value for --frames\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--device") {
            if (i + 1 >= argc || !parseIntArg(argv[++i], cfg.deviceIndex) || cfg.deviceIndex < 0) {
                std::cerr << "Invalid value for --device\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
        } else if (arg == "--shader-dir") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --shader-dir\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            cfg.shaderDir = argv[++i];
        } else if (arg == "--out") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --out\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
            outDir = argv[++i];
        } else if (arg == "--require-renderer") {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for --require-renderer\n";
                return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
            }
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

    if (cfg.shaderDir.empty()) {
        const std::filesystem::path exeDir = getExecutableDir(argv[0]);
        const std::filesystem::path candidate1 = exeDir / "shaders" / "world" / "hybrid";
        const std::filesystem::path candidate2 = exeDir.parent_path() / "shaders" / "world" / "hybrid";
        if (std::filesystem::exists(candidate1)) {
            cfg.shaderDir = candidate1.string();
        } else if (std::filesystem::exists(candidate2)) {
            cfg.shaderDir = candidate2.string();
        } else {
            cfg.shaderDir = candidate1.string();
        }
    }

    const hybrid_core::OffscreenRenderResult result = hybrid_core::renderOffscreen(cfg);

    const std::filesystem::path outPath(outDir);
    std::error_code ec;
    std::filesystem::create_directories(outPath, ec);
    if (ec) {
        std::cerr << "Failed to create output directory '" << outDir << "': " << ec.message() << "\n";
        return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
    }

    const std::filesystem::path colorPngPath = outPath / "color.png";
    const std::filesystem::path timingsPath = outPath / "gpu-timings.json";
    const std::filesystem::path runJsonPath = outPath / "run.json";

    std::string colorPngSha256;
    std::string writeErr;

    if (result.exitCode == hybrid_core::ExitCode::Ok) {
        if (!hybrid_core::writePngRgba8(colorPngPath.string(),
                                        result.width,
                                        result.height,
                                        result.rgba8Pixels.data(),
                                        writeErr)) {
            std::cerr << "Error writing PNG: " << writeErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }
        if (!sha256File(colorPngPath, colorPngSha256, writeErr)) {
            std::cerr << "Error hashing PNG: " << writeErr << "\n";
            return static_cast<int>(hybrid_core::ExitCode::DeviceOrInternalError);
        }
        const std::string timingsText = hybrid_core::toGpuTimingsJson(result).dump(2) + "\n";
        if (!writeTextFile(timingsPath, timingsText, writeErr)) {
            std::cerr << "Error writing gpu-timings.json: " << writeErr << "\n";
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
        std::cerr << "Wrote diagnostic run.json: " << runJsonPath.string() << "\n";
        return static_cast<int>(result.exitCode);
    }

    const auto timingsSummary = hybrid_core::toGpuTimingsJson(result)["summary"]["gpuTotalMs"];
    std::cout << "=== RenderLab Offscreen Render (" << result.scene << ") ===\n";
    std::cout << "Status: " << result.status << " | Active Renderer: " << result.activeRenderer << "\n";
    std::cout << "Device: " << result.selectedDevice.deviceName
              << " (API " << result.selectedDevice.apiVersion << ")\n";
    std::cout << "Resolution: " << result.width << "x" << result.height << " | Frames: " << result.frames << "\n";
    std::cout << std::fixed << std::setprecision(4);
    std::cout << "GPU Total (ms): min=" << timingsSummary["minMs"].get<double>()
              << " p50=" << timingsSummary["p50Ms"].get<double>()
              << " max=" << timingsSummary["maxMs"].get<double>() << "\n";
    std::cout << "Image Stats: nonZeroPixels=" << result.imageStats.nonZeroPixels << "/"
              << result.imageStats.totalPixels << " | centerRGBA=("
              << static_cast<int>(result.imageStats.centerPixelRgba8[0]) << ","
              << static_cast<int>(result.imageStats.centerPixelRgba8[1]) << ","
              << static_cast<int>(result.imageStats.centerPixelRgba8[2]) << ","
              << static_cast<int>(result.imageStats.centerPixelRgba8[3]) << ")\n";
    std::cout << "Outputs:\n";
    std::cout << "  " << colorPngPath.string() << " (sha256=" << colorPngSha256 << ")\n";
    std::cout << "  " << timingsPath.string() << "\n";
    std::cout << "  " << runJsonPath.string() << "\n";

    return static_cast<int>(result.exitCode);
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
    if (cmd == "render") {
        return cmdRender(argc, argv);
    }

    std::cerr << "Unknown command: " << cmd << "\n";
    printHelp();
    return static_cast<int>(hybrid_core::ExitCode::InvalidArgsOrScene);
}
