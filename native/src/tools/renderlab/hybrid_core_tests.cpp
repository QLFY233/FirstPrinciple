#include "hybrid_core/image_io.hpp"
#include "hybrid_core/metrics.hpp"
#include "hybrid_core/types.hpp"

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

} // namespace

int main() {
    testSha256KnownVectors();
    testFormatting();
    testTimestampConversion();
    testCapabilityEvaluationAndBlockedPolicy();
    testImageStatsAndPngWrite();

    if (gFailures != 0) {
        std::cerr << "hybrid_core_tests: " << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "hybrid_core_tests: ALL PASSED\n";
    return 0;
}
