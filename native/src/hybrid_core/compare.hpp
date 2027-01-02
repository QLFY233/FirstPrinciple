#pragma once

#include "hybrid_core/types.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace hybrid_core {

struct ImageDiffMetrics {
    bool compared = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t totalPixels = 0;
    uint64_t changedPixels = 0;
    double changedPixelRatio = 0.0;
    double meanAbsDiff = 0.0;    // normalized [0, 1] across RGB channels
    double maxAbsDiff = 0.0;     // normalized [0, 1]
    double rmse = 0.0;           // normalized [0, 1]
};

struct DepthDiffMetrics {
    bool compared = false;
    uint64_t totalPixels = 0;
    uint64_t changedPixels = 0;  // abs diff > 1e-6
    double maxAbsDiff = 0.0;
    double meanAbsDiff = 0.0;
    double p95AbsDiff = 0.0;
};

struct MaterialIdDiffMetrics {
    bool compared = false;
    uint64_t totalPixels = 0;
    uint64_t mismatchedPixels = 0;
    double mismatchedRatio = 0.0;
};

struct LinearLocalDiffMetrics {
    bool compared = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t surfacePixels = 0;
    double meanAbsError = 0.0;
    double rmse = 0.0;
    double maxAbsError = 0.0;
    double meanSignedError = 0.0;
    double relativeLumaError = 0.0;
    double signedLumaBiasRatio = 0.0;
    double refMeanLuma = 0.0;
    double candMeanLuma = 0.0;
    double refMaxRgb = 0.0;
    double candMaxRgb = 0.0;
    uint64_t leakPixels = 0;
    uint64_t deficitPixels = 0;
};

struct CompareOptions {
    std::string referenceDir;
    std::string candidateDir;
    std::string outDir;
    std::string profile = "inspect"; // "inspect" | "regression"
    double maxFinalMae = 0.002;
    double maxFinalMaxDiff = 0.02;
    double maxDepthDiff = 1e-5;
    uint64_t maxMaterialMismatches = 0;
    bool expectSameGeometry = false;
    bool expectShadowDiff = false;
    double minShadowChangedRatio = 0.005;
};

struct CompareResult {
    std::string status = "OK";
    ExitCode exitCode = ExitCode::Ok;
    std::string profile;
    ImageDiffMetrics finalDiff;
    ImageDiffMetrics sunVisDiff;
    DepthDiffMetrics depthDiff;
    MaterialIdDiffMetrics materialDiff;
    LinearLocalDiffMetrics linearLocalDiff;
    std::vector<std::string> passedChecks;
    std::vector<std::string> failedChecks;
    std::string errorMessage;
};

// Pure buffer comparison helpers (directly unit-testable in L0).
ImageDiffMetrics compareRgba8Buffers(uint32_t width,
                                     uint32_t height,
                                     const uint8_t *refRgba,
                                     const uint8_t *candRgba,
                                     std::vector<uint8_t> *outHeatmapRgba = nullptr,
                                     float amplify = 4.0f);

DepthDiffMetrics compareDepthBuffers(const float *refDepth,
                                     const float *candDepth,
                                     size_t count);

MaterialIdDiffMetrics compareMaterialIdBuffers(const uint32_t *refIds,
                                               const uint32_t *candIds,
                                               size_t count);

LinearLocalDiffMetrics compareLinearLocalBuffers(uint32_t width,
                                                 uint32_t height,
                                                 const float *refRgba32f,
                                                 const float *candRgba32f,
                                                 std::vector<uint8_t> *outHeatmapRgba = nullptr,
                                                 float amplify = 2.0f);

// Directory-level comparison CLI backend for RenderLab outputs.
CompareResult compareRenderDirectories(const CompareOptions &options);

nlohmann::json toMetricsJson(const CompareResult &result);
nlohmann::json toSummaryJson(const CompareResult &result, const CompareOptions &options);

} // namespace hybrid_core
