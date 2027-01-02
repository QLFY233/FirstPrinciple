#include "hybrid_core/compare.hpp"
#include "hybrid_core/ddgi_grid.hpp"
#include "hybrid_core/frame_contract.hpp"
#include "hybrid_core/image_io.hpp"
#include "hybrid_core/local_light_contract.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/procedural_scene.hpp"
#include "hybrid_core/rlscene.hpp"
#include "hybrid_core/rlscene_format.hpp"
#include "hybrid_core/types.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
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
        // Reverse-Z ordering: near -> 1.0, far -> 0.0, closer surface has strictly larger NDC depth.
        CHECK(std::fabs(hybrid_core::analyticalDepthNdc(scene.camera.nearPlane, scene.camera.nearPlane, scene.camera.farPlane) - 1.0f) < 1e-6f);
        CHECK(std::fabs(hybrid_core::analyticalDepthNdc(scene.camera.farPlane, scene.camera.nearPlane, scene.camera.farPlane) - 0.0f) < 1e-6f);
        const float zCloser = hybrid_core::analyticalDepthNdc(1.0f, scene.camera.nearPlane, scene.camera.farPlane);
        const float zFarther = hybrid_core::analyticalDepthNdc(10.0f, scene.camera.nearPlane, scene.camera.farPlane);
        CHECK(zCloser > zFarther && zFarther > 0.0f && zCloser < 1.0f);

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
    CHECK(hybrid_core::applySceneParamOverride(params, "debug.view=local_light", err));
    CHECK(params.debugView == "local_light");
    CHECK(hybrid_core::applySceneParamOverride(params, "debug.view=cluster_density", err));
    CHECK(params.debugView == "cluster_density");
    CHECK(hybrid_core::applySceneParamOverride(params, "local_light.max_rays=2", err));
    CHECK(params.maxLocalRaysPerPx == 2u);
    CHECK(!params.softShadows);
    CHECK(params.activeClusterMask);
    CHECK(params.visCacheEnabled);
    CHECK(hybrid_core::applySceneParamOverride(params, "shadow.soft=true", err));
    CHECK(params.softShadows);
    CHECK(hybrid_core::applySceneParamOverride(params, "cluster.active_mask=off", err));
    CHECK(!params.activeClusterMask);
    CHECK(hybrid_core::applySceneParamOverride(params, "local_light.vis_cache=0", err));
    CHECK(!params.visCacheEnabled);

    // Unknown keys and bad values must fail loudly.
    CHECK(!hybrid_core::applySceneParamOverride(params, "unknown.key=1", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "sun.mode=magic", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "exposure=-1.0", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "debug.view=invalid_view", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "debug.view=indirect", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "debug.view=probes", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "debug.view=sky_assist", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "local_light.max_rays=9", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "shadow.soft=maybe", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "cluster.active_mask=invalid", err));
    CHECK(!hybrid_core::applySceneParamOverride(params, "local_light.vis_cache=2", err));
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

void testRlSceneFormatRoundTrip() {
    using namespace hybrid_core::rlscene_v1;

    // 1. RlSceneVertex binary encode/decode round-trip.
    RlSceneVertex v{};
    v.pos[0] = 1.25f;
    v.pos[1] = -3.5f;
    v.pos[2] = 7.75f;
    v.normal[0] = 0.0f;
    v.normal[1] = 1.0f;
    v.normal[2] = 0.0f;
    v.uv[0] = 0.25f;
    v.uv[1] = 0.75f;
    v.colorRgba8 = 0x11223344u;
    v.textureId = 5u;
    v.materialId = 12u;
    v.packedFlags = kVertexFlagUseColorLayer | kVertexFlagUseTexture | kVertexFlagEmissive;
    v.roughness = 0.42f;
    v.emission = 3.5f;
    v.lightUvPacked = 0x000F000Cu;
    v.reserved = 0xABCDEF01u;

    uint8_t vbuf[kVertexStrideBytes] = {};
    encodeRlSceneVertex(v, vbuf);
    const RlSceneVertex vDec = decodeRlSceneVertex(vbuf);
    CHECK(vDec.pos[0] == v.pos[0] && vDec.pos[1] == v.pos[1] && vDec.pos[2] == v.pos[2]);
    CHECK(vDec.normal[0] == v.normal[0] && vDec.normal[1] == v.normal[1] && vDec.normal[2] == v.normal[2]);
    CHECK(vDec.uv[0] == v.uv[0] && vDec.uv[1] == v.uv[1]);
    CHECK(vDec.colorRgba8 == v.colorRgba8);
    CHECK(vDec.textureId == v.textureId);
    CHECK(vDec.materialId == v.materialId);
    CHECK(vDec.packedFlags == v.packedFlags);
    CHECK(vDec.roughness == v.roughness);
    CHECK(vDec.emission == v.emission);
    CHECK(vDec.lightUvPacked == v.lightUvPacked);
    CHECK(vDec.reserved == v.reserved);

    // 2. RlFrameRecord binary encode/decode round-trip.
    RlFrameRecord r{};
    r.frameIndex = 42u;
    r.seed = 9999u;
    r.width = 1920u;
    r.height = 1080u;
    r.cameraPos[0] = 123456.7890123;
    r.cameraPos[1] = 64.5;
    r.cameraPos[2] = -987654.3210987;
    for (int i = 0; i < 16; ++i) {
        r.cameraViewMat[i] = static_cast<float>(i) * 0.25f;
        r.cameraProjMat[i] = static_cast<float>(15 - i) * 0.5f;
    }
    r.cameraJitter[0] = 0.125f;
    r.cameraJitter[1] = -0.25f;
    r.gameTime = 12.5f;
    r.rainGradient = 0.35f;
    r.sunDirection[0] = 0.2f;
    r.sunDirection[1] = 0.8f;
    r.sunDirection[2] = 0.5656854f;
    r.skyType = 1u;
    r.windTime = 3.25f;
    r.windStrength = 0.6f;
    r.windWeather = 0.4f;
    r.exposure = 1.15f;
    r.fogColor[0] = 0.5f;
    r.fogColor[1] = 0.6f;
    r.fogColor[2] = 0.7f;
    r.fogColor[3] = 1.0f;
    r.fogStart = 32.0f;
    r.fogEnd = 192.0f;
    r.flags = kFrameFlagSunEnabled | kFrameFlagHistoryReset;

    uint8_t fbuf[kFrameRecordBytes] = {};
    encodeRlFrameRecord(r, fbuf);
    const RlFrameRecord rDec = decodeRlFrameRecord(fbuf);
    CHECK(rDec.frameIndex == r.frameIndex);
    CHECK(rDec.seed == r.seed);
    CHECK(rDec.width == r.width && rDec.height == r.height);
    CHECK(rDec.cameraPos[0] == r.cameraPos[0] && rDec.cameraPos[1] == r.cameraPos[1] && rDec.cameraPos[2] == r.cameraPos[2]);
    for (int i = 0; i < 16; ++i) {
        CHECK(rDec.cameraViewMat[i] == r.cameraViewMat[i]);
        CHECK(rDec.cameraProjMat[i] == r.cameraProjMat[i]);
    }
    CHECK(rDec.sunDirection[1] == r.sunDirection[1]);
    CHECK(rDec.exposure == r.exposure);
    CHECK(rDec.flags == r.flags);

    // 3. InlineSha256 & sanitizeSceneId checks.
    CHECK(InlineSha256::hashBytesHex("", 0) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(InlineSha256::hashBytesHex("abc", 3) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sanitizeSceneId("..my/weird:scene name!") == "my_weird_scene_name_");
    CHECK(sanitizeSceneId("...") == "scene");
}

void testRlSceneFixtureValidateAndLoad() {
    namespace fs = std::filesystem;
    const fs::path tmpDir = fs::temp_directory_path() / "radiante_rlscene_fixture_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);

    std::string err;
    CHECK_MSG(hybrid_core::generateProceduralRlSceneFixture(tmpDir.string(), 180u, err), err);

    hybrid_core::RlValidationReport report{};
    CHECK_MSG(hybrid_core::validateRlScene(tmpDir.string(), report, err), err);
    CHECK(report.valid);
    CHECK(report.exitCode == hybrid_core::ExitCode::Ok);
    CHECK(report.manifest.schema == hybrid_core::rlscene_v1::kSchema);
    CHECK(report.manifest.majorVersion == 1u);
    CHECK(report.manifest.frameFirst == 0u && report.manifest.frameLast == 179u);
    CHECK(report.frameCount == 180u);
    CHECK(report.textureCount == 2u);
    CHECK(report.initialSectionCount == 2u);
    CHECK(report.initialLightCount == 0u); // Backward compatibility: existing v1 fixtures omit lights.
    CHECK(report.eventCount == 2u);
    CHECK(report.totalVerifiedBytes > 0u);

    hybrid_core::RlScene scene{};
    CHECK_MSG(hybrid_core::loadRlScene(tmpDir.string(), scene, err), err);
    CHECK(scene.frames.size() == 180u);
    CHECK(scene.textures.size() == 2u);
    CHECK(scene.textures[0].rgba8.size() == 64u * 64u * 4u);
    CHECK(scene.textures[1].rgba8.size() == 64u * 64u * 4u);
    CHECK(scene.initialSections.size() == 2u);
    CHECK(scene.events.size() == 2u);
    CHECK(scene.events[0].frame == 60u && scene.events[0].op == "section.remove" && scene.events[0].sectionId == "sec_pillar");
    CHECK(scene.events[1].frame == 120u && scene.events[1].op == "section.patch" && scene.events[1].sectionId == "sec_pillar");
    CHECK(!scene.events[1].vertices.empty() && !scene.events[1].indices.empty());

    // Also verify relative-path buffer references (instead of buffer IDs) in manifest.json work cleanly.
    {
        std::ifstream mfs(tmpDir / "manifest.json", std::ios::binary);
        nlohmann::json mj;
        mfs >> mj;
        mfs.close();

        mj["camera"]["framesBuffer"] = "cameras/frames.bin";
        mj["sections"][0]["vertexBuffer"] = "meshes/sec_room_r0.vbuf";
        mj["sections"][0]["indexBuffer"] = "meshes/sec_room_r0.ibuf";
        mj["textures"][0].erase("buffer");

        std::ofstream ofs(tmpDir / "manifest.json", std::ios::binary | std::ios::trunc);
        ofs << mj.dump(2) << "\n";
        ofs.close();

        hybrid_core::RlValidationReport relReport{};
        CHECK_MSG(hybrid_core::validateRlScene(tmpDir.string(), relReport, err), err);
        CHECK(relReport.valid);
    }

    fs::remove_all(tmpDir, ec);
}

void testRlSceneValidationRejections() {
    namespace fs = std::filesystem;
    const fs::path baseTmp = fs::temp_directory_path() / "radiante_rlscene_reject_tests";
    std::error_code ec;
    fs::remove_all(baseTmp, ec);

    auto makeFreshFixture = [&](const std::string &name) -> fs::path {
        const fs::path d = baseTmp / name;
        fs::remove_all(d, ec);
        std::string err;
        CHECK_MSG(hybrid_core::generateProceduralRlSceneFixture(d.string(), 6u, err), err);
        return d;
    };

    auto readManifest = [](const fs::path &d) -> nlohmann::json {
        std::ifstream ifs(d / "manifest.json", std::ios::binary);
        nlohmann::json j;
        ifs >> j;
        return j;
    };
    auto writeManifest = [](const fs::path &d, const nlohmann::json &j) {
        std::ofstream ofs(d / "manifest.json", std::ios::binary | std::ios::trunc);
        ofs << j.dump(2) << "\n";
    };
    auto expectInvalid = [](const fs::path &d, const char *label) {
        hybrid_core::RlValidationReport rep{};
        std::string err;
        const bool ok = hybrid_core::validateRlScene(d.string(), rep, err);
        CHECK_MSG(!ok && rep.exitCode == hybrid_core::ExitCode::InvalidArgsOrScene,
                  std::string("Expected rejection for ") + label + " (got ok=" + (ok ? "true" : "false") + ")");
    };

    // 1. Unknown schema / major != 1
    {
        auto d = makeFreshFixture("bad_schema");
        auto m = readManifest(d);
        m["schema"] = "renderlab.scene/2";
        writeManifest(d, m);
        expectInvalid(d, "schema v2");
    }

    // 2. Path traversal ("..") and absolute/drive paths
    {
        auto d = makeFreshFixture("path_traversal");
        auto m = readManifest(d);
        m["buffers"][0]["path"] = "../outside.bin";
        writeManifest(d, m);
        expectInvalid(d, "path traversal");
    }
    {
        auto d = makeFreshFixture("drive_letter");
        auto m = readManifest(d);
        m["buffers"][0]["path"] = "C:/Windows/win.ini";
        writeManifest(d, m);
        expectInvalid(d, "drive letter path");
    }
    {
        auto d = makeFreshFixture("abs_unix_path");
        auto m = readManifest(d);
        m["buffers"][0]["path"] = "/etc/passwd";
        writeManifest(d, m);
        expectInvalid(d, "absolute unix path");
    }

    // 3. SHA-256 tamper (flip 1 byte in vertex buffer)
    {
        auto d = makeFreshFixture("sha_tamper");
        const fs::path vpath = d / "meshes" / "sec_room_r0.vbuf";
        std::fstream fsio(vpath, std::ios::binary | std::ios::in | std::ios::out);
        char b = 0;
        fsio.read(&b, 1);
        b ^= 0x55;
        fsio.seekp(0);
        fsio.write(&b, 1);
        fsio.close();
        expectInvalid(d, "SHA-256 tamper");
    }

    // 4. byteLength mismatch & count*stride uint64 overflow
    {
        auto d = makeFreshFixture("bytelength_mismatch");
        auto m = readManifest(d);
        m["buffers"][0]["byteLength"] = m["buffers"][0]["byteLength"].get<uint64_t>() + 4ull;
        writeManifest(d, m);
        expectInvalid(d, "byteLength mismatch");
    }
    {
        auto d = makeFreshFixture("count_stride_overflow");
        auto m = readManifest(d);
        m["buffers"][3]["stride"] = 64ull;
        m["buffers"][3]["count"] = std::numeric_limits<uint64_t>::max();
        writeManifest(d, m);
        expectInvalid(d, "count * stride uint64 overflow");
    }

    // 5. Index count not divisible by 3 (with valid matching SHA-256 so geometry check catches it)
    {
        auto d = makeFreshFixture("idx_not_div3");
        const fs::path ipath = d / "meshes" / "sec_pillar_r0.ibuf";
        std::vector<uint8_t> badIdx(8u, 0u); // 2 indices (not divisible by 3)
        {
            std::ofstream ofs(ipath, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char *>(badIdx.data()), static_cast<std::streamsize>(badIdx.size()));
        }
        auto m = readManifest(d);
        for (auto &b : m["buffers"]) {
            if (b["id"] == "sec_pillar_r0_ibuf") {
                b["count"] = 2u;
                b["byteLength"] = 8u;
                b["sha256"] = hybrid_core::rlscene_v1::InlineSha256::hashBytesHex(badIdx.data(), badIdx.size());
            }
        }
        m["sections"][1]["indexCount"] = 2u;
        writeManifest(d, m);
        expectInvalid(d, "indexCount not divisible by 3");
    }

    // 6. Index out of bounds (index >= vertexCount)
    {
        auto d = makeFreshFixture("idx_oob");
        const fs::path ipath = d / "meshes" / "sec_pillar_r0.ibuf";
        std::vector<uint8_t> ibytes;
        {
            std::ifstream ifs(ipath, std::ios::binary | std::ios::ate);
            ibytes.resize(static_cast<size_t>(ifs.tellg()));
            ifs.seekg(0);
            ifs.read(reinterpret_cast<char *>(ibytes.data()), static_cast<std::streamsize>(ibytes.size()));
        }
        hybrid_core::rlscene_v1::detail::writeU32LE(ibytes.data(), 99999u);
        {
            std::ofstream ofs(ipath, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char *>(ibytes.data()), static_cast<std::streamsize>(ibytes.size()));
        }
        auto m = readManifest(d);
        for (auto &b : m["buffers"]) {
            if (b["id"] == "sec_pillar_r0_ibuf") {
                b["sha256"] = hybrid_core::rlscene_v1::InlineSha256::hashBytesHex(ibytes.data(), ibytes.size());
            }
        }
        writeManifest(d, m);
        expectInvalid(d, "index out of bounds");
    }

    // 7. Non-finite vertex position (NaN)
    {
        auto d = makeFreshFixture("nan_vertex");
        const fs::path vpath = d / "meshes" / "sec_pillar_r0.vbuf";
        std::vector<uint8_t> vbytes;
        {
            std::ifstream ifs(vpath, std::ios::binary | std::ios::ate);
            vbytes.resize(static_cast<size_t>(ifs.tellg()));
            ifs.seekg(0);
            ifs.read(reinterpret_cast<char *>(vbytes.data()), static_cast<std::streamsize>(vbytes.size()));
        }
        hybrid_core::rlscene_v1::detail::writeF32LE(vbytes.data(), std::numeric_limits<float>::quiet_NaN());
        {
            std::ofstream ofs(vpath, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char *>(vbytes.data()), static_cast<std::streamsize>(vbytes.size()));
        }
        auto m = readManifest(d);
        for (auto &b : m["buffers"]) {
            if (b["id"] == "sec_pillar_r0_vbuf") {
                b["sha256"] = hybrid_core::rlscene_v1::InlineSha256::hashBytesHex(vbytes.data(), vbytes.size());
            }
        }
        writeManifest(d, m);
        expectInvalid(d, "NaN vertex position");
    }

    // 8. Non-finite frame cameraPos (Inf)
    {
        auto d = makeFreshFixture("inf_camera");
        const fs::path fpath = d / "cameras" / "frames.bin";
        std::vector<uint8_t> fbytes;
        {
            std::ifstream ifs(fpath, std::ios::binary | std::ios::ate);
            fbytes.resize(static_cast<size_t>(ifs.tellg()));
            ifs.seekg(0);
            ifs.read(reinterpret_cast<char *>(fbytes.data()), static_cast<std::streamsize>(fbytes.size()));
        }
        hybrid_core::rlscene_v1::detail::writeF64LE(fbytes.data() + 16, std::numeric_limits<double>::infinity());
        {
            std::ofstream ofs(fpath, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char *>(fbytes.data()), static_cast<std::streamsize>(fbytes.size()));
        }
        auto m = readManifest(d);
        m["buffers"][0]["sha256"] = hybrid_core::rlscene_v1::InlineSha256::hashBytesHex(fbytes.data(), fbytes.size());
        writeManifest(d, m);
        expectInvalid(d, "Inf frame cameraPos");
    }

    // 9. Non-monotonic and duplicate (frame, seq) in events.jsonl
    {
        auto d = makeFreshFixture("non_monotonic_events");
        std::ofstream ofs(d / "events.jsonl", std::ios::binary | std::ios::trunc);
        ofs << R"({"frame":4,"seq":0,"op":"section.remove","id":"sec_pillar"})" << "\n";
        ofs << R"({"frame":2,"seq":0,"op":"section.remove","id":"sec_pillar"})" << "\n";
        ofs.close();
        expectInvalid(d, "non-monotonic event frame");
    }
    {
        auto d = makeFreshFixture("duplicate_event_seq");
        std::ofstream ofs(d / "events.jsonl", std::ios::binary | std::ios::trunc);
        ofs << R"({"frame":2,"seq":0,"op":"section.remove","id":"sec_pillar"})" << "\n";
        ofs << R"({"frame":2,"seq":0,"op":"weather.set","rain":0.5})" << "\n";
        ofs.close();
        expectInvalid(d, "duplicate (frame, seq)");
    }

    fs::remove_all(baseTmp, ec);
}

void testFrameContractHelpers() {
    // 1. Sun shadow mode & debug view enum parsers (exact contract strings + rejection of unknown values).
    {
        hybrid_core::HybridSunShadowMode mode = hybrid_core::HybridSunShadowMode::Off;
        CHECK(hybrid_core::parseHybridSunShadowMode("ray_query", mode) &&
              mode == hybrid_core::HybridSunShadowMode::RayQuery);
        CHECK(hybrid_core::parseHybridSunShadowMode("simple", mode) &&
              mode == hybrid_core::HybridSunShadowMode::Simple);
        CHECK(hybrid_core::hybridSunShadowModeName(hybrid_core::HybridSunShadowMode::Simple) == "simple");
        CHECK(hybrid_core::parseHybridSunShadowMode("off", mode) && mode == hybrid_core::HybridSunShadowMode::Off);
        CHECK(!hybrid_core::parseHybridSunShadowMode("RAY_QUERY", mode));
        CHECK(!hybrid_core::parseHybridSunShadowMode("shadows", mode));

        hybrid_core::HybridDebugView view = hybrid_core::HybridDebugView::Off;
        const std::pair<const char *, hybrid_core::HybridDebugView> kViews[] = {
            {"off", hybrid_core::HybridDebugView::Off},
            {"albedo", hybrid_core::HybridDebugView::Albedo},
            {"normal", hybrid_core::HybridDebugView::Normal},
            {"depth", hybrid_core::HybridDebugView::Depth},
            {"sun_vis", hybrid_core::HybridDebugView::SunVis},
            {"motion", hybrid_core::HybridDebugView::Motion},
            {"material_id", hybrid_core::HybridDebugView::MaterialId},
            {"local_light", hybrid_core::HybridDebugView::LocalLight},
            {"cluster_density", hybrid_core::HybridDebugView::ClusterDensity},
            {"indirect", hybrid_core::HybridDebugView::Indirect},
            {"probes", hybrid_core::HybridDebugView::Probes},
            {"sky_assist", hybrid_core::HybridDebugView::SkyAssist},
        };
        CHECK(static_cast<uint32_t>(hybrid_core::HybridDebugView::LocalLight) == 7u);
        CHECK(static_cast<uint32_t>(hybrid_core::HybridDebugView::ClusterDensity) == 8u);
        CHECK(static_cast<uint32_t>(hybrid_core::HybridDebugView::Indirect) == 9u);
        CHECK(static_cast<uint32_t>(hybrid_core::HybridDebugView::Probes) == 10u);
        CHECK(static_cast<uint32_t>(hybrid_core::HybridDebugView::SkyAssist) == 11u);
        for (const auto &[name, expected] : kViews) {
            CHECK(hybrid_core::parseHybridDebugView(name, view) && view == expected);
            CHECK(hybrid_core::hybridDebugViewName(expected) == name);
        }
        CHECK(!hybrid_core::parseHybridDebugView("wireframe", view));
    }

    // 2. undoRadianteViewFlip is an involution matching diag(-1, 1, -1) * V.
    {
        glm::mat4 v(1.0f);
        v[0] = glm::vec4(-1.0f, 0.0f, 0.0f, 0.0f);
        v[1] = glm::vec4(0.0f, 0.98481f, -0.17365f, 0.0f);
        v[2] = glm::vec4(0.0f, -0.17365f, -0.98481f, 0.0f);
        const glm::mat4 vMc = hybrid_core::undoRadianteViewFlip(v);
        CHECK(std::fabs(vMc[0][0] - 1.0f) < 1e-6f);
        CHECK(std::fabs(vMc[1][1] - 0.98481f) < 1e-6f);
        CHECK(std::fabs(vMc[1][2] - 0.17365f) < 1e-6f);
        CHECK(std::fabs(vMc[2][1] - (-0.17365f)) < 1e-6f);
        CHECK(std::fabs(vMc[2][2] - 0.98481f) < 1e-6f);
        const glm::mat4 roundTrip = hybrid_core::undoRadianteViewFlip(vMc);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(roundTrip[c][r] - v[c][r]) < 1e-6f);
            }
        }
    }

    // 3. normalizeVulkanForwardZProj restores near->0, far->1 for MC 26.4 reverse-Z passed through glToVulkan,
    //    while leaving already forward-Z projections untouched.
    {
        // Real MC 26.4 projection after Buffers::setAndUploadWorldUniformBuffer's glToVulkan:
        glm::mat4 mcProj(0.0f);
        mcProj[0][0] = 0.8033332f;
        mcProj[1][1] = -1.428148f;
        mcProj[2][2] = -0.4999756f;
        mcProj[2][3] = -1.0f;
        mcProj[3][2] = 0.02500122f;

        const glm::mat4 fwd = hybrid_core::normalizeVulkanForwardZProj(mcProj);
        const glm::vec4 cNear = fwd * glm::vec4(0.0f, 0.0f, -2.0f, 1.0f);
        const glm::vec4 cFar = fwd * glm::vec4(0.0f, 0.0f, -50.0f, 1.0f);
        const float zNear = cNear.z / cNear.w;
        const float zFar = cFar.z / cFar.w;
        CHECK(cNear.w > 0.0f && cFar.w > 0.0f);
        CHECK(zNear > 0.0f && zNear < zFar && zFar < 1.0f);

        // Already forward-Z projection must be returned unchanged.
        const glm::mat4 unchanged = hybrid_core::normalizeVulkanForwardZProj(fwd);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(unchanged[c][r] - fwd[c][r]) < 1e-6f);
            }
        }

        // flipProjectionY negates row 1 (clip Y) without altering X, Z, or W.
        const glm::mat4 yFlipped = hybrid_core::flipProjectionY(fwd);
        const glm::vec4 pUp = fwd * glm::vec4(1.0f, 2.0f, -10.0f, 1.0f);
        const glm::vec4 pUpFlip = yFlipped * glm::vec4(1.0f, 2.0f, -10.0f, 1.0f);
        CHECK(std::fabs(pUpFlip.x - pUp.x) < 1e-6f);
        CHECK(std::fabs(pUpFlip.y + pUp.y) < 1e-6f);
        CHECK(std::fabs(pUpFlip.z - pUp.z) < 1e-6f);
        CHECK(std::fabs(pUpFlip.w - pUp.w) < 1e-6f);

        // Sub-pixel jitter shifts NDC XY by (-2*jx/W, -2*jy/H).
        const glm::mat4 jit = hybrid_core::applyVulkanPixelJitter(fwd, glm::vec2(0.25f, -0.5f), 1000u, 500u);
        const glm::vec4 pUnjit = fwd * glm::vec4(0.0f, 0.0f, -10.0f, 1.0f);
        const glm::vec4 pJit = jit * glm::vec4(0.0f, 0.0f, -10.0f, 1.0f);
        CHECK(std::fabs((pJit.x / pJit.w) - (pUnjit.x / pUnjit.w) - (-0.0005f)) < 1e-6f);
        CHECK(std::fabs((pJit.y / pJit.w) - (pUnjit.y / pUnjit.w) - (+0.002f)) < 1e-6f);

        // 3b. normalizeVulkanReverseZProj restores near->1, far->0 from both MC 26.4 glToVulkan*mcRevZ
        //     and canonical .rlscene v1 forward-Z projections, and is idempotent on finite & infinite reverse-Z.
        const glm::mat4 revFromMc = hybrid_core::normalizeVulkanReverseZProj(mcProj);
        const glm::mat4 revFromFwd = hybrid_core::normalizeVulkanReverseZProj(fwd);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(revFromMc[c][r] - revFromFwd[c][r]) < 1e-5f);
            }
        }
        const glm::vec4 rcNear = revFromMc * glm::vec4(0.0f, 0.0f, -2.0f, 1.0f);
        const glm::vec4 rcFar = revFromMc * glm::vec4(0.0f, 0.0f, -50.0f, 1.0f);
        const float rzNear = rcNear.z / rcNear.w;
        const float rzFar = rcFar.z / rcFar.w;
        CHECK(rcNear.w > 0.0f && rcFar.w > 0.0f);
        CHECK(rzNear < 1.0f && rzNear > rzFar && rzFar > 0.0f);
        CHECK(std::fabs(rzNear - (1.0f - zNear)) < 1e-5f);
        CHECK(std::fabs(rzFar - (1.0f - zFar)) < 1e-5f);

        // Idempotent on finite reverse-Z.
        const glm::mat4 revIdem = hybrid_core::normalizeVulkanReverseZProj(revFromMc);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(revIdem[c][r] - revFromMc[c][r]) < 1e-6f);
            }
        }

        // Infinite-far reverse-Z (P[2][2] == 0, P[3][2] == near, P[2][3] == -1): idempotent & sky ray unprojects forward.
        glm::mat4 infRev(0.0f);
        infRev[0][0] = 0.8033332f;
        infRev[1][1] = -1.428148f;
        infRev[2][2] = 0.0f;
        infRev[2][3] = -1.0f;
        infRev[3][2] = 0.05f;
        const glm::mat4 infRevIdem = hybrid_core::normalizeVulkanReverseZProj(infRev);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(infRevIdem[c][r] - infRev[c][r]) < 1e-6f);
            }
        }

        // Infinite-far reverse-Z after Buffers's glToVulkan (z' = 0.5*z + 0.5*w -> P[2][2] = -0.5, P[3][2] = 0.5*near)
        // must round-trip directly back to infRev.
        glm::mat4 glToVkInfRev = infRev;
        glToVkInfRev[2][2] = -0.5f;
        glToVkInfRev[3][2] = 0.025f;
        const glm::mat4 infRevRestored = hybrid_core::normalizeVulkanReverseZProj(glToVkInfRev);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(infRevRestored[c][r] - infRev[c][r]) < 1e-6f);
            }
        }

        // Sky ray reconstruction from ndcZ = 1.0 (near) to ndcZ = 0.5 (mid) points forward (-Z) for both finite & infinite reverse-Z.
        for (const glm::mat4 &p : {revFromMc, hybrid_core::flipProjectionY(revFromMc), infRev}) {
            const glm::mat4 invP = glm::inverse(p);
            const glm::vec4 nearH = invP * glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);
            const glm::vec4 midH = invP * glm::vec4(0.0f, 0.0f, 0.5f, 1.0f);
            CHECK(std::fabs(nearH.w) > 1e-6f && std::fabs(midH.w) > 1e-6f);
            const glm::vec3 dir = glm::normalize(glm::vec3(midH) / midH.w - glm::vec3(nearH) / nearH.w);
            CHECK(std::fabs(dir.x) < 1e-5f && std::fabs(dir.y) < 1e-5f && std::fabs(dir.z - (-1.0f)) < 1e-5f);
        }

        // flipProjectionY & jitter preserve reverse-Z NDC depth.
        const glm::mat4 revFlipJit =
            hybrid_core::applyVulkanPixelJitter(hybrid_core::flipProjectionY(revFromMc), glm::vec2(0.25f, -0.5f), 1000u, 500u);
        const glm::vec4 rBase = revFromMc * glm::vec4(1.0f, 2.0f, -10.0f, 1.0f);
        const glm::vec4 rMod = revFlipJit * glm::vec4(1.0f, 2.0f, -10.0f, 1.0f);
        CHECK(std::fabs((rMod.z / rMod.w) - (rBase.z / rBase.w)) < 1e-6f);

        // applyHandFovScale divides clip XY by handFovScale while leaving Z and W untouched.
        const glm::mat4 handProj = hybrid_core::applyHandFovScale(revFromMc, 0.5f);
        const glm::vec4 rHand = handProj * glm::vec4(1.0f, 2.0f, -10.0f, 1.0f);
        CHECK(std::fabs(rHand.x - 2.0f * rBase.x) < 1e-5f);
        CHECK(std::fabs(rHand.y - 2.0f * rBase.y) < 1e-5f);
        CHECK(std::fabs(rHand.z - rBase.z) < 1e-6f);
        CHECK(std::fabs(rHand.w - rBase.w) < 1e-6f);
        // Invalid or non-positive handFovScale is ignored safely.
        const glm::mat4 handInvalid = hybrid_core::applyHandFovScale(revFromMc, 0.0f);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                CHECK(std::fabs(handInvalid[c][r] - revFromMc[c][r]) < 1e-6f);
            }
        }
    }

    // 4. HybridFrustum Gribb-Hartmann extraction & AABB culling in Vulkan [1, 0] reverse-Z clip space.
    {
        hybrid_core::HybridCamera cam{};
        cam.eye = glm::vec3(0.0f, 0.0f, 0.0f);
        cam.target = glm::vec3(0.0f, 0.0f, -1.0f);
        cam.up = glm::vec3(0.0f, 1.0f, 0.0f);
        cam.fovYDeg = 70.0f;
        cam.nearPlane = 0.1f;
        cam.farPlane = 100.0f;
        const auto mats = hybrid_core::buildCameraMatrices(cam, 1280u, 720u);
        const auto frustum = hybrid_core::HybridFrustum::extractVulkan(mats.viewProj);

        // Box directly in front of camera -> visible.
        CHECK(frustum.intersectsAabb(glm::vec3(-1.0f, -1.0f, -12.0f), glm::vec3(1.0f, 1.0f, -8.0f)));
        // Box strictly behind camera -> culled.
        CHECK(!frustum.intersectsAabb(glm::vec3(-1.0f, -1.0f, 5.0f), glm::vec3(1.0f, 1.0f, 10.0f)));
        // Box far to the right outside FOV -> culled.
        CHECK(!frustum.intersectsAabb(glm::vec3(50.0f, -1.0f, -12.0f), glm::vec3(55.0f, 1.0f, -8.0f)));
        // Box beyond far plane -> culled.
        CHECK(!frustum.intersectsAabb(glm::vec3(-1.0f, -1.0f, -150.0f), glm::vec3(1.0f, 1.0f, -120.0f)));

        // Infinite-far reverse-Z frustum keeps distant boxes visible while still culling behind/outside FOV.
        glm::mat4 infProj(0.0f);
        infProj[0][0] = 0.8033332f;
        infProj[1][1] = -1.428148f;
        infProj[2][2] = 0.0f;
        infProj[2][3] = -1.0f;
        infProj[3][2] = 0.05f;
        const auto infFrustum = hybrid_core::HybridFrustum::extractVulkan(infProj * mats.view);
        CHECK(infFrustum.intersectsAabb(glm::vec3(-1.0f, -1.0f, -150.0f), glm::vec3(1.0f, 1.0f, -120.0f)));
        CHECK(!infFrustum.intersectsAabb(glm::vec3(-1.0f, -1.0f, 5.0f), glm::vec3(1.0f, 1.0f, 10.0f)));
        CHECK(!infFrustum.intersectsAabb(glm::vec3(50.0f, -1.0f, -12.0f), glm::vec3(55.0f, 1.0f, -8.0f)));

        // HybridFrustum::intersectsSphere(): inside, straddling boundary, behind-camera touching, completely outside.
        CHECK(frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, -10.0f), 1.0f));
        CHECK(frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, -10.0f), 0.0f));
        // Straddling far plane (z = -100): center outside at -103, radius 5 reaches inside.
        CHECK(frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, -103.0f), 5.0f));
        CHECK(!frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, -103.0f), 2.0f));
        // Behind camera (z > 0) with large radius reaching into frustum MUST be retained (off-camera light!).
        CHECK(frustum.intersectsSphere(glm::vec3(-2.0f, 0.5f, 3.0f), 6.0f));
        CHECK(!frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, 10.0f), 2.0f));
        // Strictly outside left/right/top/bottom.
        CHECK(!frustum.intersectsSphere(glm::vec3(50.0f, 0.0f, -10.0f), 2.0f));
        CHECK(!frustum.intersectsSphere(glm::vec3(-50.0f, 0.0f, -10.0f), 2.0f));
        CHECK(!frustum.intersectsSphere(glm::vec3(0.0f, 50.0f, -10.0f), 2.0f));
        CHECK(!frustum.intersectsSphere(glm::vec3(0.0f, -50.0f, -10.0f), 2.0f));
        // Negative/NaN radius treated safely as 0 (point test).
        CHECK(frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, -10.0f), -5.0f));
        CHECK(!frustum.intersectsSphere(glm::vec3(0.0f, 0.0f, 5.0f), std::numeric_limits<float>::quiet_NaN()));
    }
}

void testLocalLightContract() {
    using namespace hybrid_core;

    // 1. Struct layout / alignment contract checks (M4b locked sizes).
    static_assert(sizeof(HybridLocalLight) == 64u);
    static_assert(alignof(HybridLocalLight) == 16u);
    static_assert(sizeof(HybridCluster) == 32u);
    static_assert(alignof(HybridCluster) == 16u);
    static_assert(sizeof(HybridVisCacheEntry) == 16u);
    static_assert(alignof(HybridVisCacheEntry) == 16u);
    static_assert(sizeof(HybridClusterUBO) == 192u);
    static_assert(alignof(HybridClusterUBO) == 16u);
    static_assert(sizeof(HybridLocalLightStats) == 48u);
    static_assert(alignof(HybridLocalLightStats) == 16u);

    // 2. Flag packing, epoch round-trip, & 64-bit stable ID round-trip.
    const uint32_t packed = packHybridLightFlags(
        HybridLocalLightKind::HeldMain,
        HybridLocalLightFalloff::Beam,
        kHybridLightFlagHeldPriority | kHybridLightFlagPrevSelected,
        0x1234u);
    CHECK((packed & kHybridLightKindMask) == static_cast<uint32_t>(HybridLocalLightKind::HeldMain));
    CHECK(((packed >> kHybridLightFalloffShift) & kHybridLightFalloffMask) ==
          static_cast<uint32_t>(HybridLocalLightFalloff::Beam));
    CHECK((packed & kHybridLightFlagHeldPriority) != 0u);
    CHECK((packed & kHybridLightFlagPrevSelected) != 0u);
    CHECK((packed >> kHybridLightEpochShift) == 0x1234u);

    HybridLocalLight light{};
    light.flagsAndKind = packed;
    CHECK(getHybridLightEpochLo(light) == 0x1234u);
    setHybridLightEpochLo(light, 0xBEEFu);
    CHECK(getHybridLightEpochLo(light) == 0xBEEFu);
    CHECK((light.flagsAndKind & 0xFFFFu) == (packed & 0xFFFFu));
    constexpr uint64_t kTestId = 0xFEDCBA9876543210ull;
    setHybridLightStableId(light, kTestId);
    CHECK(getHybridLightStableId(light) == kTestId);

    // 3. makeHybridClusterUBO sizing, M4b flags/cache fields, and Reverse-Z log depth scale/bias consistency.
    const glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(60.0f), 16.0f / 9.0f, 96.0f, 0.05f);
    const glm::mat4 view(1.0f);
    const HybridClusterUBO ubo = makeHybridClusterUBO(
        proj, view, 1280u, 720u, 17u, 99u, 7u,
        kHybridClusterZNear, kHybridClusterZFar, kHybridClusterGridZ,
        kHybridClusterFlagActiveMaskEnabled | kHybridClusterFlagDepthPartitioned,
        42u, kHybridVisCacheMask, 16u);
    CHECK(ubo.gridX == 80u && ubo.gridY == 45u && ubo.gridZ == kHybridClusterGridZ);
    CHECK(ubo.activeLightCount == 17u);
    CHECK(ubo.maxLocalRaysPerPx == kHybridClusterMaxLights);
    CHECK(ubo.sceneVersion == 7u);
    CHECK(ubo.flags == (kHybridClusterFlagActiveMaskEnabled | kHybridClusterFlagDepthPartitioned));
    CHECK(ubo.frameIndex == 42u);
    CHECK(ubo.visCacheMask == kHybridVisCacheMask);
    CHECK(ubo.visCacheMaxAge == 16u);

    // 3b. splitCameraHalfCell exactness at origin, negative fractional, and large ±1e6 world coordinates.
    {
        const glm::dvec3 testCoords[] = {
            glm::dvec3(0.0, 0.0, 0.0),
            glm::dvec3(-0.25, -0.75, -1.0),
            glm::dvec3(1234567.375, 64.125, 987654.875),
            glm::dvec3(-1234567.625, -64.875, -987654.125),
            glm::dvec3(1000000.0001, -1000000.0001, 29999999.75),
        };
        for (const glm::dvec3 &pos : testCoords) {
            glm::ivec3 origin(0);
            glm::vec3 frac(0.0f);
            splitCameraHalfCell(pos, origin, frac);
            CHECK(frac.x >= 0.0f && frac.x < 1.0f);
            CHECK(frac.y >= 0.0f && frac.y < 1.0f);
            CHECK(frac.z >= 0.0f && frac.z < 1.0f);
            const glm::dvec3 reconstructed = (glm::dvec3(origin) + glm::dvec3(frac)) * 0.5;
            CHECK(std::fabs(reconstructed.x - pos.x) < 1e-5);
            CHECK(std::fabs(reconstructed.y - pos.y) < 1e-5);
            CHECK(std::fabs(reconstructed.z - pos.z) < 1e-5);
        }
        // Verify exact half-cell integer quantization for a camera-relative point at ±1e6.
        const glm::dvec3 farCam(-1000000.3, 64.2, 1000000.7);
        glm::ivec3 origin(0);
        glm::vec3 frac(0.0f);
        splitCameraHalfCell(farCam, origin, frac);
        const glm::dvec3 relOffset(1.6, -0.4, 2.3);
        const glm::dvec3 worldPt = farCam + relOffset;
        const glm::ivec3 gpuHalfCell = origin + glm::ivec3(glm::floor(glm::vec3(relOffset) * 2.0f + frac));
        const glm::ivec3 exactHalfCell(
            static_cast<int32_t>(std::floor(worldPt.x * 2.0)),
            static_cast<int32_t>(std::floor(worldPt.y * 2.0)),
            static_cast<int32_t>(std::floor(worldPt.z * 2.0)));
        CHECK(gpuHalfCell == exactHalfCell);
    }

    const HybridClusterUBO oddUbo = makeHybridClusterUBO(proj, view, 1001u, 505u, 0u);
    CHECK(oddUbo.gridX == 63u && oddUbo.gridY == 32u);

    // 4. Reverse-Z logarithmic depth slice monotonicity, clamping, and round-trip consistency.
    CHECK(hybridClusterSliceFromDepth(0.0f) == 0u);
    CHECK(hybridClusterSliceFromDepth(kHybridClusterZNear * 0.5f) == 0u);
    CHECK(hybridClusterSliceFromDepth(kHybridClusterZFar * 2.0f) == kHybridClusterGridZ - 1u);

    float prevDepth = 0.0f;
    for (uint32_t s = 0; s < kHybridClusterGridZ; ++s) {
        const float z0 = hybridClusterDepthFromSlice(s);
        const float z1 = hybridClusterDepthFromSlice(s + 1u);
        CHECK(z0 > prevDepth && z1 > z0);
        prevDepth = z0;

        // Geometric midpoint of logarithmic slice [z0, z1] MUST map back to slice s.
        const float zMid = std::sqrt(z0 * z1);
        CHECK(hybridClusterSliceFromDepth(zMid) == s);

        // Verify GLSL formula (floor(log(z) * logDepthScale + logDepthBias)) matches C++ helper.
        const int glslSlice = static_cast<int>(
            std::floor(std::log(zMid) * ubo.logDepthScale + ubo.logDepthBias));
        CHECK(glslSlice == static_cast<int>(s));
    }
    CHECK(std::fabs(hybridClusterDepthFromSlice(0u) - kHybridClusterZNear) < 1e-5f);
    CHECK(std::fabs(hybridClusterDepthFromSlice(kHybridClusterGridZ) - kHybridClusterZFar) < 1e-3f);

    // 5. 64-bit stable ID determinism and collision sensitivity.
    const uint64_t b0 = hybridBlockLightStableId(10, 64, -20, 1u, 0u);
    const uint64_t b1 = hybridBlockLightStableId(10, 64, -20, 1u, 0u);
    const uint64_t b2 = hybridBlockLightStableId(11, 64, -20, 1u, 0u);
    const uint64_t b3 = hybridBlockLightStableId(10, 64, -20, 1u, 1u);
    CHECK(b0 != 0ull && b0 == b1);
    CHECK(b0 != b2 && b0 != b3);

    const uint64_t e0 = hybridEntityLightStableId(0x123456789ABCDEF0ull, 0u, 1u);
    const uint64_t e1 = hybridEntityLightStableId(0x123456789ABCDEF0ull, 0u, 1u);
    const uint64_t e2 = hybridEntityLightStableId(0x123456789ABCDEF0ull, 1u, 1u);
    const uint64_t e3 = hybridEntityLightStableId(0x123456789ABCDEF0ull, 0u, 2u);
    CHECK(e0 != 0ull && e0 == e1 && e0 != e2 && e0 != e3 && e0 != b0);
}

void testRlSceneLocalLightsAndLabelInvariance() {
    namespace fs = std::filesystem;

    // 1. JSON serialization/parsing round-trip.
    {
        hybrid_core::RlLocalLight src{};
        src.id = 0x102030405060ull;
        src.position = {2048.5, 66.25, -2047.75};
        src.color = {9.5f, 6.0f, 2.25f};
        src.range = 14.0f;
        src.radius = 0.18f;
        src.hasDirection = true;
        src.direction = {0.0f, -1.0f, 0.0f};
        src.shape = 4.0f;
        src.kind = hybrid_core::rlscene_v1::kLightKindHeldMain;
        src.falloff = hybrid_core::rlscene_v1::kLightFalloffBeam;
        src.flags = hybrid_core::rlscene_v1::kLightFlagHeldPriority | hybrid_core::rlscene_v1::kLightFlagOneSidedFace;
        src.priorityBias = 10000.0f;

        const nlohmann::json j = hybrid_core::toRlLocalLightJson(src);
        hybrid_core::RlLocalLight dst{};
        std::string err;
        CHECK_MSG(hybrid_core::parseRlLocalLightJson(j, dst, err), err);
        CHECK(dst.id == src.id);
        CHECK(dst.position == src.position);
        CHECK(dst.color == src.color);
        CHECK(dst.range == src.range);
        CHECK(dst.radius == src.radius);
        CHECK(dst.hasDirection == src.hasDirection && dst.direction == src.direction);
        CHECK(dst.shape == src.shape);
        CHECK(dst.kind == src.kind && dst.falloff == src.falloff && dst.flags == src.flags);
        CHECK(dst.priorityBias == src.priorityBias);

        // Minimal object uses safe numeric defaults.
        const nlohmann::json minimal{
            {"id", 7u},
            {"position", {0.0, 1.0, 2.0}},
            {"color", {1.0, 2.0, 3.0}},
            {"range", 8.0},
            {"radius", 0.1},
        };
        hybrid_core::RlLocalLight minDst{};
        CHECK_MSG(hybrid_core::parseRlLocalLightJson(minimal, minDst, err), err);
        CHECK(minDst.id == 7u && !minDst.hasDirection && minDst.priorityBias == 1.0f);

        // Reject invalid numeric values and disallowed semantic/label keys.
        auto expectReject = [](const nlohmann::json &bad, const char *label) {
            hybrid_core::RlLocalLight tmp{};
            std::string e;
            CHECK_MSG(!hybrid_core::parseRlLocalLightJson(bad, tmp, e), std::string("Expected reject: ") + label);
        };
        auto mut = [&](const char *key, const nlohmann::json &val) {
            auto copy = minimal;
            copy[key] = val;
            return copy;
        };
        expectReject(mut("id", 0u), "zero id");
        expectReject(mut("range", -1.0), "negative range");
        expectReject(mut("radius", -0.05), "negative radius");
        expectReject(mut("color", nlohmann::json::array({1.0, -0.1, 1.0})), "negative color");
        expectReject(mut("priority_bias", -2.0), "negative priority_bias");
        expectReject(mut("kind", 99u), "invalid kind");
        expectReject(mut("falloff", 99u), "invalid falloff");
        expectReject(mut("flags", 0x01u), "invalid flags low bits");
        expectReject(mut("block_name", "minecraft:torch"), "block_name label rejected");
        expectReject(mut("is_indoor", true), "is_indoor label rejected");
        expectReject(mut("structure_tag", "room_a"), "structure_tag label rejected");
    }

    // 2. Generate, validate, and load the M4a label-free acceptance fixture.
    const fs::path tmpDir = fs::temp_directory_path() / "radiante_m4a_local_light_fixture_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);

    std::string err;
    CHECK_MSG(hybrid_core::generateM4aLocalLightFixture(tmpDir.string(), 80u, err), err);

    hybrid_core::RlValidationReport report{};
    CHECK_MSG(hybrid_core::validateRlScene(tmpDir.string(), report, err), err);
    CHECK(report.valid);
    CHECK(report.initialSectionCount == 3u);
    CHECK(report.initialLightCount == 1u);
    CHECK(report.frameCount == 80u);
    CHECK(report.eventCount >= 20u);

    hybrid_core::RlScene sceneA{};
    CHECK_MSG(hybrid_core::loadRlScene(tmpDir.string(), sceneA, err), err);
    CHECK(sceneA.initialLights.size() == 1u && sceneA.initialLights[0].id == 101ull);

    // Verify behind-camera light 201 enters the camera frustum via sphere intersection.
    uint32_t upsertCount = 0u, removeCount = 0u, patchCount = 0u;
    uint32_t overflowNormalCount = 0u, overflowPriorityCount = 0u;
    bool foundOffCameraLightInFrustum = false;

    const auto &fr0 = sceneA.frames[0];
    glm::mat4 viewMat(1.0f), projMat(1.0f);
    std::memcpy(&viewMat[0][0], fr0.cameraViewMat, 16u * sizeof(float));
    std::memcpy(&projMat[0][0], fr0.cameraProjMat, 16u * sizeof(float));
    projMat = hybrid_core::normalizeVulkanReverseZProj(projMat);
    const auto frustum = hybrid_core::HybridFrustum::extractVulkan(projMat * viewMat);

    for (const auto &ev : sceneA.events) {
        if (ev.op == "light.upsert") {
            ++upsertCount;
            if (ev.light.id == 201ull) {
                const glm::vec3 relPos(
                    static_cast<float>(ev.light.position[0] - fr0.cameraPos[0]),
                    static_cast<float>(ev.light.position[1] - fr0.cameraPos[1]),
                    static_cast<float>(ev.light.position[2] - fr0.cameraPos[2]));
                if (relPos.z > 0.0f && frustum.intersectsSphere(relPos, ev.light.range)) {
                    foundOffCameraLightInFrustum = true;
                }
            } else if (ev.light.id >= 1001ull && ev.light.id <= 1016ull) {
                ++overflowNormalCount;
            } else if (ev.light.id == 2001ull && ev.light.priorityBias == 10000.0f &&
                       (ev.light.flags & hybrid_core::rlscene_v1::kLightFlagHeldPriority) != 0u) {
                ++overflowPriorityCount;
            }
        } else if (ev.op == "light.remove") {
            ++removeCount;
        } else if (ev.op == "section.patch") {
            ++patchCount;
        }
    }
    CHECK(upsertCount >= 20u);
    CHECK(removeCount >= 3u);
    CHECK(patchCount == 2u);
    CHECK(foundOffCameraLightInFrustum);
    CHECK(overflowNormalCount == 16u);
    CHECK(overflowPriorityCount == 1u);

    // 3. Label-invariance test: mutating scene id / generator metadata changes ZERO geometry/light/event values.
    {
        std::ifstream ifs(tmpDir / "manifest.json", std::ios::binary);
        nlohmann::json mj;
        ifs >> mj;
        ifs.close();
        mj["id"] = "qz9x_random_unrelated_name_42";
        mj["source"]["generator"] = "arbitrary_token_999";
        std::ofstream ofs(tmpDir / "manifest.json", std::ios::binary | std::ios::trunc);
        ofs << mj.dump(2) << "\n";
        ofs.close();

        hybrid_core::RlScene sceneB{};
        CHECK_MSG(hybrid_core::loadRlScene(tmpDir.string(), sceneB, err), err);
        CHECK(sceneB.manifest.id != sceneA.manifest.id);
        CHECK(sceneB.initialSections.size() == sceneA.initialSections.size());
        CHECK(sceneB.initialLights.size() == sceneA.initialLights.size());
        CHECK(sceneB.events.size() == sceneA.events.size());
        CHECK(sceneB.frames.size() == sceneA.frames.size());

        for (size_t i = 0; i < sceneA.initialSections.size(); ++i) {
            CHECK(sceneB.initialSections[i].vertices.size() == sceneA.initialSections[i].vertices.size());
            CHECK(sceneB.initialSections[i].indices == sceneA.initialSections[i].indices);
            CHECK(std::memcmp(sceneB.initialSections[i].vertices.data(),
                              sceneA.initialSections[i].vertices.data(),
                              sceneA.initialSections[i].vertices.size() * sizeof(hybrid_core::rlscene_v1::RlSceneVertex)) == 0);
        }
        for (size_t i = 0; i < sceneA.initialLights.size(); ++i) {
            const auto &a = sceneA.initialLights[i];
            const auto &b = sceneB.initialLights[i];
            CHECK(a.id == b.id && a.position == b.position && a.color == b.color &&
                  a.range == b.range && a.radius == b.radius && a.priorityBias == b.priorityBias &&
                  a.kind == b.kind && a.falloff == b.falloff && a.flags == b.flags);
        }
        for (size_t i = 0; i < sceneA.events.size(); ++i) {
            const auto &a = sceneA.events[i];
            const auto &b = sceneB.events[i];
            CHECK(a.frame == b.frame && a.seq == b.seq && a.op == b.op && a.lightId == b.lightId);
            if (a.hasLight) {
                CHECK(b.hasLight && a.light.id == b.light.id && a.light.position == b.light.position &&
                      a.light.color == b.light.color && a.light.range == b.light.range &&
                      a.light.radius == b.light.radius && a.light.priorityBias == b.light.priorityBias);
            }
        }
    }

    // 4. Reject invalid manifest.lights and invalid light events.
    {
        std::ifstream ifs(tmpDir / "manifest.json", std::ios::binary);
        nlohmann::json mj;
        ifs >> mj;
        ifs.close();
        mj["lights"].push_back(mj["lights"][0]); // Duplicate id
        std::ofstream ofs(tmpDir / "manifest.json", std::ios::binary | std::ios::trunc);
        ofs << mj.dump(2) << "\n";
        ofs.close();
        hybrid_core::RlValidationReport badRep{};
        CHECK(!hybrid_core::validateRlScene(tmpDir.string(), badRep, err));
        CHECK(badRep.exitCode == hybrid_core::ExitCode::InvalidArgsOrScene);
    }

    fs::remove_all(tmpDir, ec);

    // 5. Reject light.remove with id=0 and light.upsert with negative range in events.jsonl.
    {
        const fs::path badEvDir = fs::temp_directory_path() / "radiante_m4a_bad_light_ev_test";
        fs::remove_all(badEvDir, ec);
        CHECK_MSG(hybrid_core::generateM4aLocalLightFixture(badEvDir.string(), 8u, err), err);
        {
            std::ofstream ofs(badEvDir / "events.jsonl", std::ios::binary | std::ios::trunc);
            ofs << R"({"frame":1,"seq":0,"op":"light.remove","id":0})" << "\n";
        }
        hybrid_core::RlValidationReport badRep{};
        CHECK(!hybrid_core::validateRlScene(badEvDir.string(), badRep, err));

        {
            std::ofstream ofs(badEvDir / "events.jsonl", std::ios::binary | std::ios::trunc);
            ofs << R"({"frame":1,"seq":0,"op":"light.upsert","id":5,"position":[0,1,0],"color":[1,1,1],"range":-3.0,"radius":0.1})" << "\n";
        }
        CHECK(!hybrid_core::validateRlScene(badEvDir.string(), badRep, err));
        fs::remove_all(badEvDir, ec);
    }
}

void testM4bSoftShadowCacheFixture() {
    namespace fs = std::filesystem;
    const fs::path tmpDir = fs::temp_directory_path() / "radiante_m4b_soft_shadow_cache_test";
    std::error_code ec;
    fs::remove_all(tmpDir, ec);

    std::string err;
    CHECK_MSG(hybrid_core::generateM4bSoftShadowCacheFixture(tmpDir.string(), 60u, err), err);

    hybrid_core::RlValidationReport report{};
    CHECK_MSG(hybrid_core::validateRlScene(tmpDir.string(), report, err), err);
    CHECK(report.valid);
    CHECK(report.exitCode == hybrid_core::ExitCode::Ok);
    CHECK(report.frameCount == 60u);
    CHECK(report.initialSectionCount == 2u);
    CHECK(report.initialLightCount == 4u);
    CHECK(report.eventCount >= 18u);

    hybrid_core::RlScene scene{};
    CHECK_MSG(hybrid_core::loadRlScene(tmpDir.string(), scene, err), err);
    CHECK(scene.initialLights.size() == 4u);
    CHECK(scene.frames.size() == 60u);

    // Phase 0: frames 0..44 have sun disabled; Phase 4: frames 45..59 have sweeping sun enabled.
    for (uint32_t f = 0; f < 45u; ++f) {
        CHECK((scene.frames[f].flags & hybrid_core::rlscene_v1::kFrameFlagSunEnabled) == 0u);
    }
    for (uint32_t f = 45u; f < 60u; ++f) {
        CHECK((scene.frames[f].flags & hybrid_core::rlscene_v1::kFrameFlagSunEnabled) != 0u);
    }
    CHECK(std::fabs(scene.frames[45].sunDirection[0] - scene.frames[59].sunDirection[0]) > 0.25f);

    // Verify all 5 phase transitions in events.jsonl.
    uint32_t movingLight303Events = 0u;
    bool wallOpenedAt25 = false;
    bool wallClosedAt35 = false;
    bool pillarPatchedAt45 = false;
    bool sunEnabledAt45 = false;
    uint32_t lightsRemovedAt45 = 0u;
    for (const auto &ev : scene.events) {
        if (ev.frame >= 15u && ev.frame <= 24u && ev.op == "light.upsert" && ev.light.id == 303ull) {
            ++movingLight303Events;
        } else if (ev.frame == 25u && ev.op == "section.remove" && ev.sectionId == "sec_1") {
            wallOpenedAt25 = true;
        } else if (ev.frame == 35u && ev.op == "section.patch" && ev.sectionId == "sec_1") {
            wallClosedAt35 = true;
        } else if (ev.frame == 45u && ev.op == "section.patch" && ev.sectionId == "sec_2") {
            pillarPatchedAt45 = true;
        } else if (ev.frame == 45u && ev.op == "weather.set" && ev.hasSunEnabled && ev.sunEnabled) {
            sunEnabledAt45 = true;
        } else if (ev.frame == 45u && ev.op == "light.remove") {
            ++lightsRemovedAt45;
        }
    }
    CHECK(movingLight303Events == 10u);
    CHECK(wallOpenedAt25);
    CHECK(wallClosedAt35);
    CHECK(pillarPatchedAt45);
    CHECK(sunEnabledAt45);
    CHECK(lightsRemovedAt45 == 4u);

    // Strict zero-semantic-label check on manifest.json and events.jsonl.
    auto checkNoSemanticLabels = [&](const fs::path &filePath) {
        std::ifstream ifs(filePath, std::ios::binary);
        CHECK(ifs.is_open());
        const std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const char *forbidden[] = {
            "\"block_name\"", "\"is_indoor\"", "\"room_type\"", "\"scene_type\"",
            "\"structure_tag\"", "\"semantic\"", "\"label\"",
        };
        for (const char *tok : forbidden) {
            CHECK_MSG(text.find(tok) == std::string::npos,
                      std::string("Found disallowed semantic key ") + tok + " in " + filePath.string());
        }
    };
    checkNoSemanticLabels(tmpDir / "manifest.json");
    checkNoSemanticLabels(tmpDir / "events.jsonl");

    fs::remove_all(tmpDir, ec);
}

void testDdgiGrid() {
    using Grid = hybrid_core::DdgiGrid;
    Grid grid;
    auto upload = std::make_unique<Grid::Frame>();
    auto &frame = *upload;
    const glm::dvec3 camera(-0.25, -0.25, -0.25);
    auto checkCold = [&]() {
        std::vector<bool> queued(2 * Grid::count), occupied(2 * Grid::count);
        uint32_t nearCount = 0;
        for (const auto logical : frame.work) {
            CHECK(logical < queued.size());
            if (logical >= queued.size()) continue;
            CHECK(!queued[logical]);
            queued[logical] = true;
            if (logical < Grid::count) ++nearCount;
        }
        CHECK(nearCount == 1536u && Grid::budget - nearCount == 512u);
        for (uint32_t i = 0; i < queued.size(); ++i) {
            const auto entry = frame.lookup[i];
            CHECK(entry.y == (queued[i] ? 1u : 0u));
            CHECK(frame.localSamples[i] == entry.y);
            CHECK((entry.x & 1u) == entry.y);
            const uint32_t slot = entry.x / 2u;
            CHECK(slot / Grid::count == i / Grid::count);
            if (slot >= occupied.size()) continue;
            CHECK(!occupied[slot]);
            occupied[slot] = true;
        }
    };
    grid.schedule(camera, false, frame, false, true);
    CHECK(frame.options.x == 1u);
    for (auto prior : frame.previous) CHECK(prior == 0u);
    checkCold();
    CHECK(frame.origin[0] == glm::vec4(-12.25f, -6.25f, -12.25f, 1.0f));
    CHECK(frame.origin[1] == glm::vec4(-51.25f, -27.25f, -51.25f, 4.0f));
    // Floor(-0.25 / spacing) = -1 on both grids. Its physical address must
    // wrap to the final cell, and its first update must target bank one.
    const uint32_t center = Grid::width / 2 + Grid::width * (Grid::height / 2 + Grid::height * (Grid::depth / 2));
    for (uint32_t level = 0; level < 2; ++level) {
        const auto entry = frame.lookup[level * Grid::count + center];
        CHECK(entry.x == 2u * ((level + 1u) * Grid::count - 1u) + 1u && entry.y == 1u);
    }

    // Fourteen frames fill both levels. Every rewrite switches banks exactly
    // once, and a probe outside the work list retains its completed data.
    for (int f = 1; f <= 14; ++f) {
        const auto previous = frame;
        grid.schedule(camera, false, frame, false, true);
        std::vector<bool> queued(2 * Grid::count);
        for (const auto logical : frame.work) queued.at(logical) = true;
        for (uint32_t i = 0; i < queued.size(); ++i) {
            const auto old = previous.lookup[i];
            const auto current = frame.lookup[i];
            if (old.y == 0u) {
                CHECK(frame.previous[i] == 0u);
            } else {
                CHECK(frame.previous[i] == (old.x | Grid::previousEnvironment | Grid::previousLocal));
                CHECK((current.x == (frame.previous[i] & Grid::bankMask)) != queued[i]);
            }
            CHECK(current.x == (old.x ^ uint32_t(queued[i])));
            CHECK(current.y == old.y + uint32_t(queued[i]));
            if (f == 14) CHECK(current.y > 0u);
        }
    }

    // Repeated light edits must reject every old local sample even outside the
    // update budget. Static history and the ping-pong address remain valid.
    for (int f = 0; f < 3; ++f) {
        grid.schedule(camera, false, frame, true, true);
        std::vector<bool> queued(2 * Grid::count);
        for (const auto logical : frame.work) queued.at(logical) = true;
        for (uint32_t i = 0; i < queued.size(); ++i) {
            CHECK(frame.localSamples[i] == uint32_t(queued[i]));
            CHECK((frame.previous[i] & ~Grid::bankMask) == Grid::previousEnvironment);
            CHECK(frame.lookup[i].y > frame.localSamples[i]);
            CHECK((frame.lookup[i].x & 1u) == (frame.lookup[i].y & 1u));
        }
    }
    // A continuously changing local source must not freeze distant sky or
    // distance history. The smaller level budget guarantees 128 oldest cells
    // per frame, so every slot must advance in at most 54 stationary frames.
    std::vector<bool> refreshed(2 * Grid::count);
    for (uint32_t f = 0; f < (Grid::count + 127u) / 128u; ++f) {
        grid.schedule(camera, false, frame, true, true);
        std::vector<bool> scheduled(2 * Grid::count);
        for (const auto logical : frame.work) {
            CHECK(!scheduled.at(logical));
            scheduled.at(logical) = true;
            refreshed.at(logical) = true;
            CHECK(frame.localSamples[logical] == 1u);
            CHECK((frame.previous[logical] & ~Grid::bankMask) == Grid::previousEnvironment);
        }
        CHECK(scheduled[center] && scheduled[center + Grid::count]);
    }
    CHECK(std::all_of(refreshed.begin(), refreshed.end(), [](bool value) { return value; }));
    // Resume normal rotation before testing scroll priority.
    for (int f = 0; f < 14; ++f) grid.schedule(camera, false, frame);

    // Cross zero on X. Overlapping cells retain their identity at a new logical
    // index. The entering column shares storage with the outgoing column only.
    const auto previous = frame;
    const auto shifted = camera + glm::dvec3(0.5, 0.0, 0.0);
    grid.schedule(shifted, false, frame, false, true);
    for (uint32_t i = 0; i < 2 * Grid::count; ++i) {
        const auto entry = frame.lookup[i];
        if (i % Grid::width == Grid::width - 1) {
            CHECK(entry.x / 2u == previous.lookup[i + 1 - Grid::width].x / 2u);
            CHECK(entry.y == 1u);
            CHECK(frame.previous[i] == 0u);
        } else {
            const auto old = previous.lookup[i + 1];
            CHECK(entry.x / 2u == old.x / 2u);
            CHECK(entry.y == old.y || entry.y == old.y + 1u);
        }
    }
    grid.schedule(shifted, true, frame, true, true);
    for (auto prior : frame.previous) CHECK(prior == 0u);
    checkCold();
    grid.schedule(shifted, false, frame);
    // A full mid-grid width aliases every physical slot, but no world cell.
    grid.schedule(shifted + glm::dvec3(4 * Grid::width, 0, 0), false, frame);
    checkCold();
}

void testM5DdgiFixture() {
    namespace fs = std::filesystem;
    using namespace hybrid_core::rlscene_v1;
    const auto tmp = fs::temp_directory_path() / "radiante_m5_fixture_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    std::string err;
    CHECK(!hybrid_core::generateM5DdgiFixture(tmp.string(), 15u, err));
    CHECK(!hybrid_core::generateM5DdgiFixture(tmp.string(), 100001u, err));
    CHECK_MSG(hybrid_core::generateM5DdgiFixture(tmp.string(), 256u, err), err);
    hybrid_core::RlScene scene{};
    CHECK_MSG(hybrid_core::loadRlScene(tmp.string(), scene, err), err);
    CHECK(scene.initialLights.empty());
    CHECK(scene.initialSections.size() == 2u);
    CHECK(scene.frames.size() == 256u);
    CHECK(scene.events.size() == 27u);
    if (scene.initialSections.size() != 2u || scene.frames.size() != 256u || scene.events.size() != 27u) return;

    auto checkMesh = [](const auto &mesh) {
        auto vec = [](const float *p) { return glm::vec3(p[0], p[1], p[2]); };
        for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            const auto &a = mesh.vertices[mesh.indices[i]];
            const auto &b = mesh.vertices[mesh.indices[i + 1]];
            const auto &c = mesh.vertices[mesh.indices[i + 2]];
            const auto face = glm::cross(vec(b.pos) - vec(a.pos), vec(c.pos) - vec(a.pos));
            CHECK(glm::dot(face, vec(a.normal)) > 0.0f);
            CHECK(a.materialId == 1u && a.emission == 0.0f);
            CHECK((a.packedFlags & kVertexFlagUseColorLayer) != 0u);
        }
    };
    for (const auto &s : scene.initialSections) checkMesh(s);
    for (const auto &ev : scene.events) {
        if (ev.op == "section.patch") checkMesh(ev);
    }
    auto checkColorSwap = [](const auto &red, const auto &blue, bool glass) {
        CHECK(red.vertices.size() == blue.vertices.size() && red.indices == blue.indices);
        if (red.vertices.size() != blue.vertices.size()) return;
        for (size_t i = 0; i < red.vertices.size(); ++i) {
            auto a = red.vertices[i];
            const auto &b = blue.vertices[i];
            CHECK(((a.packedFlags & kVertexFlagAlphaTranslucent) != 0u) == glass);
            CHECK((a.colorRgba8 & 255u) > (b.colorRgba8 & 255u));
            CHECK(((a.colorRgba8 >> 16) & 255u) < ((b.colorRgba8 >> 16) & 255u));
            a.colorRgba8 = b.colorRgba8;
            CHECK(std::memcmp(&a, &b, sizeof(a)) == 0);
        }
    };
    const auto &events = scene.events;
    checkColorSwap(scene.initialSections[1], events[0], false);
    checkColorSwap(events[2], events[3], true);
    CHECK(events[4].op == "section.remove" && events[4].sectionId == events[3].sectionId);
    CHECK(events[5].frame == 96u && events[5].hasSunEnabled && !events[5].sunEnabled);
    CHECK(events[6].frame == 112u && events[6].op == "section.patch" && events[6].alphaMode == kAlphaModeOpaque);
    CHECK(events[7].frame == 128u && events[7].light.kind == kLightKindBlockPoint);
    CHECK(events[8].frame == 176u && events[8].lightId == events[7].light.id);
    CHECK(events[9].frame == 192u && events[9].light.kind == kLightKindHeldMain);
    for (size_t i = 10; i <= 25; ++i) {
        CHECK(events[i].frame == 208u + i - 10u && events[i].light.id == events[9].light.id);
        CHECK(events[i].light.position[0] > events[i - 1].light.position[0]);
    }
    CHECK(events.back().frame == 240u && events.back().op == "light.remove" && events.back().lightId == events[9].light.id);
    for (const auto &f : scene.frames) {
        CHECK(f.exposure == 1.0f && f.width == 1280u && f.height == 720u);
        CHECK(((f.flags & kFrameFlagSunEnabled) != 0u) == (f.frameIndex < 96u));
    }
    CHECK(scene.frames[144].cameraPos[0] == scene.frames[143].cameraPos[0] + 7.0);
    CHECK(scene.frames[160].cameraPos[0] == scene.frames[143].cameraPos[0]);
    CHECK(scene.frames[239].cameraPos[0] == scene.frames[223].cameraPos[0] - 2.25);

    // Shortest supported sequence still contains every change with no duplicate frame/seq.
    CHECK_MSG(hybrid_core::generateM5DdgiFixture(tmp.string(), 16u, err), err);
    hybrid_core::RlValidationReport report{};
    CHECK_MSG(hybrid_core::validateRlScene(tmp.string(), report, err), err);
    CHECK(report.frameCount == 16u && report.eventCount == 12u);
    hybrid_core::HybridSceneParams params{};
    bool ddgi = false;
    const auto config = tmp / "effective-config.json";
    auto values = hybrid_core::toJson(params);
    values["ddgi"] = true;
    std::ofstream(config) << values.dump();
    CHECK_MSG(hybrid_core::loadSceneParamsJsonFile(config.string(), params, err, &ddgi), err);
    CHECK(ddgi);
    CHECK(!hybrid_core::loadSceneParamsJsonFile(config.string(), params, err));
    bool feedback = false;
    values["ddgi_feedback"] = true;
    std::ofstream(config) << values.dump();
    CHECK_MSG(hybrid_core::loadSceneParamsJsonFile(config.string(), params, err, &ddgi, &feedback), err);
    CHECK(ddgi && feedback);
    values["ddgi_feedback"] = "true";
    std::ofstream(config) << values.dump();
    CHECK(!hybrid_core::loadSceneParamsJsonFile(config.string(), params, err, &ddgi, &feedback));
    values.erase("ddgi_feedback");
    values["ddgi"] = 3;
    std::ofstream(config) << values.dump();
    CHECK(!hybrid_core::loadSceneParamsJsonFile(config.string(), params, err, &ddgi));
    fs::remove_all(tmp, ec);
}

void testP01LocalLightReferenceContractAndFixtures() {
    namespace fs = std::filesystem;

    // 1. Config parameter parsing & rejection for local_light.mode / ref_spp / ref_seed.
    {
        hybrid_core::HybridSceneParams p{};
        std::string err;
        CHECK(p.localLightMode == "legacy");
        CHECK(!p.maxLocalRaysExplicit);
        CHECK(hybrid_core::applySceneParamOverride(p, "local_light.mode=game", err));
        CHECK(p.localLightMode == "game");
        CHECK(hybrid_core::applySceneParamOverride(p, "local_light.mode=reference", err));
        CHECK(p.localLightMode == "reference");
        CHECK(hybrid_core::applySceneParamOverride(p, "local_light.ref_spp=128", err));
        CHECK(p.refSpp == 128u);
        CHECK(hybrid_core::applySceneParamOverride(p, "local_light.ref_seed=42", err));
        CHECK(p.refSeed == 42u);
        CHECK(hybrid_core::applySceneParamOverride(p, "local_light.max_rays=4", err));
        CHECK(p.maxLocalRaysExplicit && p.maxLocalRaysPerPx == 4u);

        CHECK(!hybrid_core::applySceneParamOverride(p, "local_light.mode=invalid", err));
        CHECK(!hybrid_core::applySceneParamOverride(p, "local_light.ref_spp=0", err));
        CHECK(!hybrid_core::applySceneParamOverride(p, "local_light.ref_spp=5000", err));
    }

    // 2. Analytical equal-contribution circle symmetry & CPU evaluation contract.
    {
        const glm::vec3 surfPos(0.0f, 2.0f, -4.0f);
        const glm::vec3 N(0.0f, 0.0f, 1.0f);
        const glm::vec3 V(0.0f, 0.0f, 1.0f);
        const glm::vec3 albedo(0.8f, 0.8f, 0.8f);
        const float roughness = 0.875f;

        glm::vec3 firstContrib(0.0f);
        constexpr int kN = 9;
        for (int i = 0; i < kN; ++i) {
            const float angle = 6.28318530718f * static_cast<float>(i) / static_cast<float>(kN);
            hybrid_core::HybridLocalLight l{};
            l.posRange = glm::vec4(1.8f * std::cos(angle), 2.0f + 1.8f * std::sin(angle), -2.0f, 16.0f);
            l.colorRadius = glm::vec4(6.0f, 5.0f, 4.0f, 0.10f);
            l.flagsAndKind = hybrid_core::packHybridLightFlags(
                hybrid_core::HybridLocalLightKind::BlockPointLight,
                hybrid_core::HybridLocalLightFalloff::Flame, 0u, 1u);
            l.priorityBias = 1.0f;
            const glm::vec3 c = hybrid_core::evalHybridLocalLightUnshadowedCpu(l, surfPos, N, V, albedo, roughness, 0.0f);
            CHECK(c.r > 0.1f && c.g > 0.1f && c.b > 0.05f);
            if (i == 0) {
                firstContrib = c;
            } else {
                CHECK(glm::length(c - firstContrib) < 1e-5f);
            }
        }
    }

    // 3. FP32 linear local-light comparison metrics (MAE, RMSE, signed bias, leak, deficit).
    {
        const float refBuf[16] = {
            1.0f, 1.0f, 1.0f, 1.0f,  // pixel 0: exact match
            1.0f, 1.0f, 1.0f, 1.0f,  // pixel 1: deficit (50% missing)
            0.0f, 0.0f, 0.0f, 1.0f,  // pixel 2: leak (cand > 0 while ref == 0)
            0.0f, 0.0f, 0.0f, 0.0f,  // pixel 3: sky (ignored)
        };
        const float candBuf[16] = {
            1.0f, 1.0f, 1.0f, 1.0f,
            0.5f, 0.5f, 0.5f, 1.0f,
            0.25f, 0.25f, 0.25f, 1.0f,
            9.0f, 9.0f, 9.0f, 0.0f,
        };
        std::vector<uint8_t> heatmap;
        const auto m = hybrid_core::compareLinearLocalBuffers(2u, 2u, refBuf, candBuf, &heatmap);
        CHECK(m.compared);
        CHECK(m.surfacePixels == 3u);
        CHECK(m.deficitPixels == 1u);
        CHECK(m.leakPixels == 1u);
        CHECK(std::fabs(m.meanAbsError - 0.25) < 1e-6);
        CHECK(std::fabs(m.maxAbsError - 0.5) < 1e-6);
        CHECK(std::fabs(m.meanSignedError - (-0.25 / 3.0)) < 1e-6);
        CHECK(heatmap.size() == 16u);
    }

    // 4. Generate & strictly validate all 4 P0-1 local-light-diag fixture scenarios.
    const fs::path baseTmp = fs::temp_directory_path() / "radiante_p01_diag_fixture_tests";
    std::error_code ec;
    fs::remove_all(baseTmp, ec);

    struct CaseSpec {
        const char *scenario;
        uint32_t lights;
        uint32_t frames;
        uint32_t expectedLights;
    };
    const CaseSpec cases[] = {
        {"equal", 9u, 16u, 9u},
        {"front6-occluded", 7u, 16u, 7u},
        {"global-cap", 1025u, 4u, 1025u},
        {"soft-penumbra", 1u, 2u, 1u},
    };
    for (const auto &cs : cases) {
        const fs::path dir = baseTmp / cs.scenario;
        std::string err;
        CHECK_MSG(hybrid_core::generateLocalLightDiagFixture(dir.string(), cs.scenario, cs.lights, cs.frames, err), err);
        hybrid_core::RlValidationReport rep{};
        CHECK_MSG(hybrid_core::validateRlScene(dir.string(), rep, err), err);
        CHECK(rep.valid);
        CHECK(rep.frameCount == cs.frames);
        CHECK(rep.initialLightCount == cs.expectedLights);
    }
    fs::remove_all(baseTmp, ec);
}

void testP04Sample3Plus1ContractAndFixture() {
    namespace fs = std::filesystem;
    using namespace hybrid_core;

    // 1. Parameter validation & JSON round-trip for game-sample3plus1 and sample_alpha.
    {
        HybridSceneParams p{};
        std::string err;
        CHECK(std::fabs(p.sampleUniformAlpha - kHybridSample3Plus1DefaultAlpha) < 1e-6f);
        CHECK(applySceneParamOverride(p, "local_light.mode=game-sample3plus1", err));
        CHECK(p.localLightMode == "game-sample3plus1");
        CHECK(applySceneParamOverride(p, "local_light.sample_alpha=0.0", err));
        CHECK(std::fabs(p.sampleUniformAlpha - 0.0f) < 1e-6f);
        CHECK(applySceneParamOverride(p, "local_light.sample_alpha=1.0", err));
        CHECK(std::fabs(p.sampleUniformAlpha - 1.0f) < 1e-6f);
        CHECK(applySceneParamOverride(p, "local_light.sample_alpha=0.25", err));
        CHECK(std::fabs(p.sampleUniformAlpha - 0.25f) < 1e-6f);

        CHECK(!applySceneParamOverride(p, "local_light.sample_alpha=-0.01", err));
        CHECK(!applySceneParamOverride(p, "local_light.sample_alpha=1.01", err));
        CHECK(!applySceneParamOverride(p, "local_light.sample_alpha=nan", err));
        CHECK(!applySceneParamOverride(p, "local_light.sample_alpha=abc", err));

        const auto j = toJson(p);
        CHECK(j.contains("local_light.sample_alpha"));
        CHECK(std::fabs(j["local_light.sample_alpha"].get<float>() - 0.25f) < 1e-6f);
        CHECK(std::string(hybridProbeSkipReasonName(kHybridProbeSkipNotSampledTail)) == "not_sampled_tail");
    }

    // 2. Defensive mixture probability normalization, positive lower bound, inverse-weight cap, and exact unbiasedness.
    {
        const float alphas[] = {0.0f, 0.25f, 0.5f, 1.0f};
        const float extremeLumas[5] = {100.0f, 10.0f, 1.0f, 0.05f, 1e-5f};
        const float visPatterns[3][5] = {
            {1.0f, 1.0f, 1.0f, 1.0f, 1.0f}, // all visible
            {0.0f, 0.0f, 0.0f, 0.0f, 1.0f}, // only weakest tail light visible (worst-case occlusion)
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f}, // all occluded (must be exact 0)
        };
        for (uint32_t m = 2u; m <= 5u; ++m) {
            for (float alpha : alphas) {
                float probs[5] = {};
                computeHybridSample3Plus1TailProbsCpu(extremeLumas, m, alpha, probs);
                double sumP = 0.0;
                for (uint32_t t = 0u; t < m; ++t) {
                    sumP += probs[t];
                    CHECK(probs[t] > 0.0f);
                    if (alpha > 0.0f) {
                        const float minFloor = alpha / static_cast<float>(m);
                        CHECK(probs[t] >= minFloor - 1e-7f);
                        const float invWeight = 1.0f / probs[t];
                        const float maxWeight = static_cast<float>(m) / alpha;
                        CHECK(invWeight <= maxWeight + 1e-4f);
                    }
                }
                CHECK(std::fabs(sumP - 1.0) < 1e-6);

                // Unbiased expectation check across all visibility patterns (when alpha > 0, no floor clamping).
                for (const auto &vis : visPatterns) {
                    double exactSum = 0.0;
                    double expectedEst = 0.0;
                    double maxOccludedContrib = 0.0;
                    for (uint32_t t = 0u; t < m; ++t) {
                        const double trueC = static_cast<double>(extremeLumas[t]) * static_cast<double>(vis[t]);
                        exactSum += trueC;
                        const double sampleContrib = trueC / std::max(static_cast<double>(probs[t]), 1e-6);
                        expectedEst += static_cast<double>(probs[t]) * sampleContrib;
                        if (vis[t] == 0.0f) {
                            maxOccludedContrib = std::max(maxOccludedContrib, std::fabs(sampleContrib));
                        }
                    }
                    CHECK(maxOccludedContrib == 0.0);
                    if (alpha > 0.0f) {
                        CHECK(std::fabs(expectedEst - exactSum) <= 1e-4 * std::max(1.0, exactSum));
                    }
                }
            }
        }
    }

    // 3. Validate 'all-occluded' fixture: 8 bright lights behind 1-block solid wall, all in frustum and NdotL > 0.
    {
        const fs::path tmpDir = fs::temp_directory_path() / "radiante_p04_all_occluded_test";
        std::error_code ec;
        fs::remove_all(tmpDir, ec);

        std::string err;
        CHECK_MSG(generateLocalLightDiagFixture(tmpDir.string(), "all-occluded", 8u, 16u, err), err);
        RlValidationReport rep{};
        CHECK_MSG(validateRlScene(tmpDir.string(), rep, err), err);
        CHECK(rep.valid);
        CHECK(rep.frameCount == 16u);
        CHECK(rep.initialLightCount == 8u);

        RlScene scene{};
        CHECK_MSG(loadRlScene(tmpDir.string(), scene, err), err);
        CHECK(scene.initialLights.size() == 8u);
        const auto &fr0 = scene.frames[0];
        glm::mat4 viewMat(1.0f), projMat(1.0f);
        std::memcpy(&viewMat[0][0], fr0.cameraViewMat, 16u * sizeof(float));
        std::memcpy(&projMat[0][0], fr0.cameraProjMat, 16u * sizeof(float));
        projMat = normalizeVulkanReverseZProj(projMat);
        const auto frustum = HybridFrustum::extractVulkan(projMat * viewMat);

        const glm::vec3 surfPosCamRel(0.0f, 0.0f, -8.0f); // (0,2,-4) - eye(0,2,4)
        const glm::vec3 N(0.0f, 0.0f, 1.0f);
        const glm::vec3 V(0.0f, 0.0f, 1.0f);
        const glm::vec3 albedo(0.8f, 0.8f, 0.8f);
        for (const auto &l : scene.initialLights) {
            const glm::vec3 relPos(
                static_cast<float>(l.position[0] - fr0.cameraPos[0]),
                static_cast<float>(l.position[1] - fr0.cameraPos[1]),
                static_cast<float>(l.position[2] - fr0.cameraPos[2]));
            // Strictly behind camera & behind 1-block solid wall at z in [5, 6] (camRel z in [1, 2]).
            CHECK(relPos.z > 2.5f);
            CHECK(frustum.intersectsSphere(relPos, l.range));
            HybridLocalLight gpu{};
            gpu.posRange = glm::vec4(relPos, l.range);
            gpu.colorRadius = glm::vec4(l.color[0], l.color[1], l.color[2], l.radius);
            gpu.flagsAndKind = packHybridLightFlags(
                HybridLocalLightKind::BlockPointLight, HybridLocalLightFalloff::Flame, 0u, 1u);
            gpu.priorityBias = 1.0f;
            const glm::vec3 unshadowed = evalHybridLocalLightUnshadowedCpu(gpu, surfPosCamRel, N, V, albedo, 0.875f, 0.0f);
            CHECK(hybridLocalLumaCpu(unshadowed) > 1e-3f);
        }

        fs::remove_all(tmpDir, ec);
    }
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
    testRlSceneFormatRoundTrip();
    testRlSceneFixtureValidateAndLoad();
    testRlSceneValidationRejections();
    testFrameContractHelpers();
    testLocalLightContract();
    testRlSceneLocalLightsAndLabelInvariance();
    testM4bSoftShadowCacheFixture();
    testDdgiGrid();
    testM5DdgiFixture();
    testP01LocalLightReferenceContractAndFixtures();
    testP04Sample3Plus1ContractAndFixture();

    if (gFailures != 0) {
        std::cerr << "hybrid_core_tests: " << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "hybrid_core_tests: ALL PASSED\n";
    return 0;
}
