#include "hybrid_core/compare.hpp"
#include "hybrid_core/image_io.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/procedural_scene.hpp"
#include "hybrid_core/types.hpp"

#include <glm/glm.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void check(bool cond, const char *expr, const std::string &msg = "") {
    if (!cond) {
        std::cerr << "FAIL: " << expr;
        if (!msg.empty()) std::cerr << " -- " << msg;
        std::cerr << "\n";
        ++gFailures;
    }
}

#define CHECK(cond) check((cond), #cond)
#define CHECK_MSG(cond, msg) check((cond), #cond, (msg))

hybrid_core::DeviceCapabilityProbe makeFullHybridProbe() {
    hybrid_core::DeviceCapabilityProbe p{};
    p.apiVersion = (1u << 22) | (4u << 12) | 341u;
    p.hasBufferDeviceAddress = true;
    p.hasTimelineSemaphore = true;
    p.hasScalarBlockLayout = true;
    p.hasDescriptorIndexing = true;
    p.hasDynamicRendering = true;
    p.hasSynchronization2 = true;
    p.hasAccelerationStructureExt = true;
    p.hasAccelerationStructureFeature = true;
    p.hasRayQueryExt = true;
    p.hasRayQueryFeature = true;
    p.hasDeferredHostOperationsExt = true;
    p.hasMemoryBudgetExt = true;
    p.timestampPeriodNs = 1.0f;
    p.timestampComputeAndGraphics = true;
    p.queueFamilies = {
        hybrid_core::QueueFamilyReport{0, 16, 64, true, true, true},
    };
    return p;
}

void testSha256KnownVectors() {
    const std::string emptyHash = hybrid_core::sha256Hex(nullptr, 0);
    CHECK_MSG(emptyHash == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", emptyHash);

    const char *abc = "abc";
    const std::string abcHash = hybrid_core::sha256Hex(reinterpret_cast<const uint8_t *>(abc), 3);
    CHECK_MSG(abcHash == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", abcHash);

    const std::string twoBlocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const std::string twoBlocksHash =
        hybrid_core::sha256Hex(reinterpret_cast<const uint8_t *>(twoBlocks.data()), twoBlocks.size());
    CHECK_MSG(twoBlocksHash == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1", twoBlocksHash);
}

void testFormatting() {
    const uint32_t v14 = (1u << 22) | (4u << 12) | 341u;
    CHECK(hybrid_core::formatVulkanVersion(v14) == "1.4.341");

    const uint8_t bytes[4] = {0x00, 0x0f, 0xa5, 0xff};
    CHECK(hybrid_core::formatHexBytes(bytes, 4) == "000fa5ff");
}

void testTimestampConversion() {
    uint64_t delta = 0;
    double ms = 0.0;

    // 1,500,000 ticks at 1.0 ns/tick = 1.5 ms.
    CHECK(hybrid_core::ticksToMilliseconds(1000, 1501000, 1.0f, 64, delta, ms));
    CHECK(delta == 1500000ull);
    CHECK(std::fabs(ms - 1.5) < 1e-9);

    // 36-bit timestamp wrap-around: mask = 0xFFFFFFFFF, start = mask - 99, end = 200 -> delta = 300.
    const uint64_t mask36 = (1ull << 36) - 1ull;
    CHECK(hybrid_core::ticksToMilliseconds(mask36 - 99ull, 200ull, 10.0f, 36, delta, ms));
    CHECK(delta == 300ull);
    CHECK(std::fabs(ms - 0.003) < 1e-9);

    // Invalid period or zero valid bits must return false (never fabricate 0 ms).
    CHECK(!hybrid_core::ticksToMilliseconds(0, 100, 0.0f, 64, delta, ms));
    CHECK(!hybrid_core::ticksToMilliseconds(0, 100, -1.0f, 64, delta, ms));
    CHECK(!hybrid_core::ticksToMilliseconds(0, 100, 1.0f, 0, delta, ms));
}

void testCapabilityEvaluationAndBlockedPolicy() {
    // 1. Fully capable discrete GPU passes with exit code 0.
    {
        hybrid_core::DeviceReport dev{};
        dev.index = 0;
        dev.deviceName = "Synthetic RTX GPU";
        dev.deviceType = "DISCRETE_GPU";
        dev.totalDeviceLocalBytes = 8ull << 30;
        hybrid_core::evaluateDeviceCapabilities(makeFullHybridProbe(), dev);
        CHECK(dev.hybridCapable);
        CHECK(dev.missingRequired.empty());
        CHECK(dev.selectedQueueFamilyIndex == 0);

        hybrid_core::DoctorReport doc{};
        doc.loaderAvailable = true;
        doc.instanceApiVersion = "1.4.341";
        doc.devices.push_back(dev);
        hybrid_core::finalizeDoctorReport(doc);
        CHECK(doc.status == "OK");
        CHECK(doc.exitCode == hybrid_core::ExitCode::Ok);
        CHECK(doc.selectedDeviceIndex == 0);
    }

    // 2. Missing ray_query must be BLOCKED with exit code 3.
    {
        auto probe = makeFullHybridProbe();
        probe.hasRayQueryFeature = false;
        hybrid_core::DeviceReport dev{};
        dev.deviceName = "GTX-No-RayQuery";
        dev.deviceType = "DISCRETE_GPU";
        hybrid_core::evaluateDeviceCapabilities(probe, dev);
        CHECK(!dev.hybridCapable);
        CHECK(dev.missingRequired.size() == 1 && dev.missingRequired[0] == "ray_query");

        hybrid_core::DoctorReport doc{};
        doc.loaderAvailable = true;
        doc.devices.push_back(dev);
        hybrid_core::finalizeDoctorReport(doc);
        CHECK(doc.status == "BLOCKED");
        CHECK(doc.exitCode == hybrid_core::ExitCode::BlockedCapability);
        CHECK(doc.selectedDeviceIndex == -1);
        CHECK(!doc.blockedReason.empty());
    }

    // 3. Missing acceleration_structure or buffer_device_address or gpu_timestamps must be BLOCKED (exit 3).
    {
        auto probe = makeFullHybridProbe();
        probe.hasAccelerationStructureExt = false;
        probe.hasBufferDeviceAddress = false;
        probe.queueFamilies[0].timestampValidBits = 0;
        hybrid_core::DeviceReport dev{};
        hybrid_core::evaluateDeviceCapabilities(probe, dev);
        CHECK(!dev.hybridCapable);
        CHECK(dev.missingRequired.size() == 3);
    }

    // 4. Multi-GPU: iGPU without RT at index 0, dGPU with RT at index 1.
    // Auto-select picks index 1; explicit --device 0 MUST return BLOCKED (exit 3), never silently fall back!
    {
        auto igpuProbe = makeFullHybridProbe();
        igpuProbe.hasRayQueryExt = false;
        igpuProbe.hasRayQueryFeature = false;
        hybrid_core::DeviceReport igpu{};
        igpu.index = 0;
        igpu.deviceName = "Integrated GPU";
        igpu.deviceType = "INTEGRATED_GPU";
        hybrid_core::evaluateDeviceCapabilities(igpuProbe, igpu);

        hybrid_core::DeviceReport dgpu{};
        dgpu.index = 1;
        dgpu.deviceName = "Discrete RTX GPU";
        dgpu.deviceType = "DISCRETE_GPU";
        dgpu.totalDeviceLocalBytes = 8ull << 30;
        hybrid_core::evaluateDeviceCapabilities(makeFullHybridProbe(), dgpu);

        hybrid_core::DoctorReport autoDoc{};
        autoDoc.loaderAvailable = true;
        autoDoc.devices = {igpu, dgpu};
        hybrid_core::finalizeDoctorReport(autoDoc, -1);
        CHECK(autoDoc.status == "OK");
        CHECK(autoDoc.exitCode == hybrid_core::ExitCode::Ok);
        CHECK(autoDoc.selectedDeviceIndex == 1);

        hybrid_core::DoctorReport forcedIgpuDoc{};
        forcedIgpuDoc.loaderAvailable = true;
        forcedIgpuDoc.devices = {igpu, dgpu};
        hybrid_core::finalizeDoctorReport(forcedIgpuDoc, 0);
        CHECK(forcedIgpuDoc.status == "BLOCKED");
        CHECK(forcedIgpuDoc.exitCode == hybrid_core::ExitCode::BlockedCapability);
        CHECK(forcedIgpuDoc.selectedDeviceIndex == -1);
    }

    // 5. Missing Vulkan loader -> BLOCKED exit 3.
    {
        hybrid_core::DoctorReport noLoader{};
        noLoader.loaderAvailable = false;
        hybrid_core::finalizeDoctorReport(noLoader);
        CHECK(noLoader.status == "BLOCKED");
        CHECK(noLoader.exitCode == hybrid_core::ExitCode::BlockedCapability);
        const auto j = hybrid_core::toJson(noLoader);
        CHECK(j["schema"] == "renderlab.doctor/1");
        CHECK(j["status"] == "BLOCKED");
        CHECK(j["exitCode"] == 3);
    }
}

void testImageStatsAndPngWrite() {
    constexpr uint32_t kW = 16;
    constexpr uint32_t kH = 16;
    std::vector<uint8_t> pixels(kW * kH * 4, 0);

    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kW + x) * 4;
            pixels[idx + 0] = static_cast<uint8_t>(x * 16);
            pixels[idx + 1] = static_cast<uint8_t>(y * 16);
            pixels[idx + 2] = 128;
            pixels[idx + 3] = 255;
        }
    }

    const auto stats = hybrid_core::computeRgba8ImageStats(kW, kH, pixels.data());
    CHECK(stats.width == kW && stats.height == kH);
    CHECK(stats.totalPixels == kW * kH);
    CHECK(stats.nonZeroPixels == kW * kH);
    CHECK(stats.centerPixelRgba8[0] == 128);
    CHECK(stats.centerPixelRgba8[1] == 128);
    CHECK(stats.centerPixelRgba8[2] == 128);
    CHECK(stats.centerPixelRgba8[3] == 255);
    CHECK(stats.rgbaSha256.size() == 64);

    const std::filesystem::path tmpPng =
        std::filesystem::temp_directory_path() / "radiante_hybrid_core_test_output.png";
    std::string err;
    CHECK_MSG(hybrid_core::writePngRgba8(tmpPng.string(), kW, kH, pixels.data(), err), err);

    std::ifstream ifs(tmpPng, std::ios::binary);
    CHECK(ifs.is_open());
    uint8_t magic[8] = {};
    ifs.read(reinterpret_cast<char *>(magic), 8);
    ifs.close();
    const uint8_t expectedMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    for (int i = 0; i < 8; ++i) {
        CHECK(magic[i] == expectedMagic[i]);
    }
    std::error_code ec;
    std::filesystem::remove(tmpPng, ec);
}

void testProceduralScenesAndCameraRoundTrip() {
    // 1. S00 single-block analytical camera projection & inverse projection round-trip.
    {
        hybrid_core::HybridSceneParams params{};
        hybrid_core::ProceduralSceneData scene{};
        std::string err;
        CHECK_MSG(hybrid_core::buildProceduralScene("single-block", params, scene, err), err);
        CHECK(scene.hasAnalyticalCenterRef);
        CHECK(scene.vertices.size() == 48); // 2 boxes * 24 vertices
        CHECK(scene.indices.size() == 72);  // 2 boxes * 36 indices
        for (uint32_t idx : scene.indices) {
            CHECK(idx < scene.vertices.size());
        }

        const auto mats = hybrid_core::buildCameraMatrices(scene.camera, 1280, 720);
        const glm::vec3 frontCenter(0.0f, 0.0f, 0.5f);
        const glm::vec4 clip = mats.viewProj * glm::vec4(frontCenter, 1.0f);
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        CHECK(std::fabs(ndc.x) < 1e-6f);
        CHECK(std::fabs(ndc.y) < 1e-6f);
        CHECK(std::fabs(ndc.z - scene.analyticalCenterDepthNdc) < 1e-5f);

        const glm::vec4 recoveredH = mats.invViewProj * glm::vec4(ndc, 1.0f);
        const glm::vec3 recovered = glm::vec3(recoveredH) / recoveredH.w;
        CHECK(glm::length(recovered - frontCenter) < 1e-4f);
    }

    // 2. Room scene: wall.present & pillar.present toggle geometry; pillar sits strictly behind camera eye.
    {
        hybrid_core::HybridSceneParams fullParams{};
        hybrid_core::ProceduralSceneData fullRoom{};
        std::string err;
        CHECK_MSG(hybrid_core::buildProceduralScene("room", fullParams, fullRoom, err), err);
        CHECK(fullRoom.vertices.size() == 6 * 24);

        auto noWallParams = fullParams;
        noWallParams.wallPresent = false;
        hybrid_core::ProceduralSceneData noWallRoom{};
        CHECK_MSG(hybrid_core::buildProceduralScene("room", noWallParams, noWallRoom, err), err);
        CHECK(noWallRoom.vertices.size() == 5 * 24);

        // Verify all pillar vertices (materialId == 6) are strictly behind camera.eye.z.
        int pillarVertCount = 0;
        for (const auto &v : fullRoom.vertices) {
            const float nLen = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
            CHECK(std::fabs(nLen - 1.0f) < 1e-5f);
            if (v.materialId == 6u) {
                ++pillarVertCount;
                CHECK(v.position[2] > fullRoom.camera.eye.z);
            }
        }
        CHECK(pillarVertCount == 24);
    }
}

void testConfigOverridesAndValidation() {
    hybrid_core::HybridSceneParams params{};
    std::string err;
    CHECK(hybrid_core::applySceneParamOverride(params, "sun.mode=off", err));
    CHECK(params.sunMode == "off");
    CHECK(hybrid_core::applySceneParamOverride(params, "wall.present=false", err));
    CHECK(!params.wallPresent);
    CHECK(hybrid_core::applySceneParamOverride(params, "pillar.present=0", err));
    CHECK(!params.pillarPresent);
    CHECK(hybrid_core::applySceneParamOverride(params, "sun.azimuth_deg=45.5", err));
    CHECK(std::fabs(params.sunAzimuthDeg - 45.5f) < 1e-5f);

    // Unknown keys and bad values must fail loudly.
    CHECK(!hybrid_core::applySceneParamOverride(params, "unknown.key=1", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "sun.mode=magic", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "exposure=-1.0", err));
}

void testCompareEngineAndRegressionRejection() {
    const auto baseTmp = std::filesystem::temp_directory_path() / "radiante_hybrid_compare_test";
    std::error_code ec;
    std::filesystem::remove_all(baseTmp, ec);
    const auto dirA = baseTmp / "A";
    const auto dirB = baseTmp / "B";
    const auto dirOut = baseTmp / "diff";
    std::filesystem::create_directories(dirA, ec);
    std::filesystem::create_directories(dirB, ec);

    constexpr uint32_t kW = 8, kH = 8;
    std::vector<uint8_t> imgA(kW * kH * 4, 100);
    std::vector<uint8_t> imgB = imgA;
    std::vector<uint8_t> sunA(kW * kH * 4, 255);
    std::vector<uint8_t> sunB = sunA;
    for (size_t i = 0; i < (kW * kH) / 2; ++i) {
        sunB[i * 4 + 0] = 0;
        sunB[i * 4 + 1] = 0;
        sunB[i * 4 + 2] = 0;
        imgB[i * 4 + 0] = 20;
    }

    std::vector<float> depthA(kW * kH, 0.5f);
    std::vector<uint32_t> matA(kW * kH, 2u);

    std::string err;
    CHECK(hybrid_core::writePngRgba8((dirA / "final.png").string(), kW, kH, imgA.data(), err));
    CHECK(hybrid_core::writePngRgba8((dirB / "final.png").string(), kW, kH, imgB.data(), err));
    CHECK(hybrid_core::writePngRgba8((dirA / "sun-visibility.png").string(), kW, kH, sunA.data(), err));
    CHECK(hybrid_core::writePngRgba8((dirB / "sun-visibility.png").string(), kW, kH, sunB.data(), err));

    auto writeBin = [](const std::filesystem::path &p, const void *ptr, size_t n) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char *>(ptr), static_cast<std::streamsize>(n));
    };
    writeBin(dirA / "depth.bin", depthA.data(), depthA.size() * sizeof(float));
    writeBin(dirB / "depth.bin", depthA.data(), depthA.size() * sizeof(float));
    writeBin(dirA / "material-id.bin", matA.data(), matA.size() * sizeof(uint32_t));
    writeBin(dirB / "material-id.bin", matA.data(), matA.size() * sizeof(uint32_t));

    // 1. Standard regression on A vs B (which differ in lighting) MUST fail with ExitCode::VisualRegression (5).
    {
        hybrid_core::CompareOptions opt{};
        opt.referenceDir = dirA.string();
        opt.candidateDir = dirB.string();
        opt.outDir = dirOut.string();
        opt.profile = "regression";
        const auto res = hybrid_core::compareRenderDirectories(opt);
        CHECK(res.exitCode == hybrid_core::ExitCode::VisualRegression);
        CHECK(std::filesystem::exists(dirOut / "diff.png"));
        CHECK(std::filesystem::exists(dirOut / "metrics.json"));
    }

    // 2. Same-geometry + shadow-diff contract MUST pass (depth & materialId match, shadows differ).
    {
        hybrid_core::CompareOptions opt{};
        opt.referenceDir = dirA.string();
        opt.candidateDir = dirB.string();
        opt.profile = "regression";
        opt.expectSameGeometry = true;
        opt.expectShadowDiff = true;
        const auto res = hybrid_core::compareRenderDirectories(opt);
        CHECK(res.exitCode == hybrid_core::ExitCode::Ok);
        CHECK(res.depthDiff.maxAbsDiff == 0.0);
        CHECK(res.materialDiff.mismatchedPixels == 0);
        CHECK(res.sunVisDiff.changedPixelRatio > 0.4);
    }

    // 3. Self-comparison A vs A MUST pass with zero diff.
    {
        hybrid_core::CompareOptions opt{};
        opt.referenceDir = dirA.string();
        opt.candidateDir = dirA.string();
        opt.profile = "regression";
        const auto res = hybrid_core::compareRenderDirectories(opt);
        CHECK(res.exitCode == hybrid_core::ExitCode::Ok);
        CHECK(res.finalDiff.changedPixels == 0);
    }

    std::filesystem::remove_all(baseTmp, ec);
}

} // namespace

int main() {
    testSha256KnownVectors();
    testFormatting();
    testTimestampConversion();
    testCapabilityEvaluationAndBlockedPolicy();
    testImageStatsAndPngWrite();
    testProceduralScenesAndCameraRoundTrip();
    testConfigOverridesAndValidation();
    testCompareEngineAndRegressionRejection();

    if (gFailures != 0) {
        std::cerr << "hybrid_core_tests: " << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "hybrid_core_tests: ALL PASSED\n";
    return 0;
}
