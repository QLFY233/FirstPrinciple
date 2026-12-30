#include "hybrid_core/compare.hpp"
#include "hybrid_core/frame_contract.hpp"
#include "hybrid_core/image_io.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/procedural_scene.hpp"
#include "hybrid_core/rlscene.hpp"
#include "hybrid_core/rlscene_format.hpp"
#include "hybrid_core/types.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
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
        };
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

    if (gFailures != 0) {
        std::cerr << "hybrid_core_tests: " << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "hybrid_core_tests: ALL PASSED\n";
    return 0;
}
