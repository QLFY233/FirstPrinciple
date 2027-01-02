#include "hybrid_core/compare.hpp"

#include "hybrid_core/image_io.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

namespace hybrid_core {

namespace {

bool readBinaryFile(const std::filesystem::path &path, std::vector<uint8_t> &out, std::string &errOut) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        errOut = "Failed to open binary file: " + path.string();
        return false;
    }
    const std::streamsize sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0 && !ifs.read(reinterpret_cast<char *>(out.data()), sz)) {
        errOut = "Failed to read binary file: " + path.string();
        return false;
    }
    return true;
}

bool writeTextFileLocal(const std::filesystem::path &path, const std::string &content, std::string &errOut) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        errOut = "Failed to open file for writing: " + path.string();
        return false;
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    if (!ofs.good()) {
        errOut = "Failed writing file: " + path.string();
        return false;
    }
    return true;
}

std::filesystem::path resolveColorFile(const std::filesystem::path &dir) {
    if (std::filesystem::exists(dir / "final.png")) return dir / "final.png";
    return dir / "color.png";
}

} // namespace

ImageDiffMetrics compareRgba8Buffers(uint32_t width,
                                     uint32_t height,
                                     const uint8_t *refRgba,
                                     const uint8_t *candRgba,
                                     std::vector<uint8_t> *outHeatmapRgba,
                                     float amplify) {
    ImageDiffMetrics m{};
    m.compared = true;
    m.width = width;
    m.height = height;
    m.totalPixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);

    if (outHeatmapRgba != nullptr) {
        outHeatmapRgba->resize(static_cast<size_t>(m.totalPixels) * 4u, 0u);
    }
    if (m.totalPixels == 0 || refRgba == nullptr || candRgba == nullptr) {
        return m;
    }

    double sumAbs = 0.0;
    double sumSq = 0.0;
    double maxAbs = 0.0;

    for (uint64_t i = 0; i < m.totalPixels; ++i) {
        const size_t idx = static_cast<size_t>(i) * 4u;
        double pixMax = 0.0;
        bool pixChanged = false;
        for (int c = 0; c < 3; ++c) {
            const int dInt = std::abs(static_cast<int>(refRgba[idx + c]) - static_cast<int>(candRgba[idx + c]));
            if (dInt > 0) pixChanged = true;
            const double d = static_cast<double>(dInt) / 255.0;
            sumAbs += d;
            sumSq += d * d;
            if (d > maxAbs) maxAbs = d;
            if (d > pixMax) pixMax = d;
        }
        if (pixChanged) {
            ++m.changedPixels;
        }
        if (outHeatmapRgba != nullptr) {
            const float v = std::clamp(static_cast<float>(pixMax) * amplify, 0.0f, 1.0f);
            // Dark background -> magenta/orange/yellow heatmap for changed pixels.
            const uint8_t r = static_cast<uint8_t>(std::round(std::clamp(v * 2.0f, 0.0f, 1.0f) * 255.0f));
            const uint8_t g = static_cast<uint8_t>(std::round(std::clamp((v - 0.35f) * 1.6f, 0.0f, 1.0f) * 255.0f));
            const uint8_t b = static_cast<uint8_t>(std::round(std::clamp((0.5f - std::fabs(v - 0.25f)) * 1.5f, 0.0f, 1.0f) *
                                                              (pixChanged ? 255.0f : 0.0f)));
            (*outHeatmapRgba)[idx + 0] = r;
            (*outHeatmapRgba)[idx + 1] = g;
            (*outHeatmapRgba)[idx + 2] = b;
            (*outHeatmapRgba)[idx + 3] = 255u;
        }
    }

    const double totalChannels = static_cast<double>(m.totalPixels) * 3.0;
    m.changedPixelRatio = static_cast<double>(m.changedPixels) / static_cast<double>(m.totalPixels);
    m.meanAbsDiff = sumAbs / totalChannels;
    m.maxAbsDiff = maxAbs;
    m.rmse = std::sqrt(sumSq / totalChannels);
    return m;
}

DepthDiffMetrics compareDepthBuffers(const float *refDepth,
                                     const float *candDepth,
                                     size_t count) {
    DepthDiffMetrics m{};
    m.compared = true;
    m.totalPixels = static_cast<uint64_t>(count);
    if (count == 0 || refDepth == nullptr || candDepth == nullptr) {
        return m;
    }

    std::vector<double> diffs;
    diffs.reserve(count);
    double sum = 0.0;
    double maxD = 0.0;
    for (size_t i = 0; i < count; ++i) {
        const double d = std::fabs(static_cast<double>(refDepth[i]) - static_cast<double>(candDepth[i]));
        diffs.push_back(d);
        sum += d;
        if (d > maxD) maxD = d;
        if (d > 1e-6) ++m.changedPixels;
    }
    std::sort(diffs.begin(), diffs.end());
    const size_t p95Idx = static_cast<size_t>(std::ceil(0.95 * static_cast<double>(count))) - 1u;
    m.meanAbsDiff = sum / static_cast<double>(count);
    m.maxAbsDiff = maxD;
    m.p95AbsDiff = diffs[std::min(p95Idx, count - 1u)];
    return m;
}

MaterialIdDiffMetrics compareMaterialIdBuffers(const uint32_t *refIds,
                                               const uint32_t *candIds,
                                               size_t count) {
    MaterialIdDiffMetrics m{};
    m.compared = true;
    m.totalPixels = static_cast<uint64_t>(count);
    if (count == 0 || refIds == nullptr || candIds == nullptr) {
        return m;
    }
    for (size_t i = 0; i < count; ++i) {
        if (refIds[i] != candIds[i]) {
            ++m.mismatchedPixels;
        }
    }
    m.mismatchedRatio = static_cast<double>(m.mismatchedPixels) / static_cast<double>(count);
    return m;
}

LinearLocalDiffMetrics compareLinearLocalBuffers(uint32_t width,
                                                 uint32_t height,
                                                 const float *refRgba32f,
                                                 const float *candRgba32f,
                                                 std::vector<uint8_t> *outHeatmapRgba,
                                                 float amplify) {
    LinearLocalDiffMetrics m{};
    m.compared = true;
    m.width = width;
    m.height = height;
    const uint64_t totalPixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (outHeatmapRgba != nullptr) {
        outHeatmapRgba->assign(static_cast<size_t>(totalPixels) * 4u, 0u);
    }
    if (totalPixels == 0 || refRgba32f == nullptr || candRgba32f == nullptr) {
        return m;
    }

    auto luma = [](double r, double g, double b) {
        return std::max(r, 0.0) * 0.2126 + std::max(g, 0.0) * 0.7152 + std::max(b, 0.0) * 0.0722;
    };

    double sumAbs = 0.0;
    double sumSq = 0.0;
    double sumSigned = 0.0;
    double maxAbs = 0.0;
    double sumRefLuma = 0.0;
    double sumCandLuma = 0.0;
    double sumAbsLumaDiff = 0.0;
    double refMaxRgb = 0.0;
    double candMaxRgb = 0.0;

    for (uint64_t i = 0; i < totalPixels; ++i) {
        const size_t idx = static_cast<size_t>(i) * 4u;
        const float ra = refRgba32f[idx + 3u];
        const float ca = candRgba32f[idx + 3u];
        const bool isSurface = (ra > 0.5f) || (ca > 0.5f);
        if (!isSurface) {
            if (outHeatmapRgba != nullptr) {
                (*outHeatmapRgba)[idx + 3u] = 255u;
            }
            continue;
        }
        ++m.surfacePixels;

        double pixMax = 0.0;
        double pixSigned = 0.0;
        for (int c = 0; c < 3; ++c) {
            const double rv = std::isfinite(refRgba32f[idx + c]) ? static_cast<double>(refRgba32f[idx + c]) : 0.0;
            const double cv = std::isfinite(candRgba32f[idx + c]) ? static_cast<double>(candRgba32f[idx + c]) : 0.0;
            const double diff = cv - rv;
            const double ad = std::fabs(diff);
            sumAbs += ad;
            sumSq += diff * diff;
            sumSigned += diff;
            if (ad > maxAbs) maxAbs = ad;
            if (ad > pixMax) pixMax = ad;
            pixSigned += diff;
            if (rv > refMaxRgb) refMaxRgb = rv;
            if (cv > candMaxRgb) candMaxRgb = cv;
        }

        const double rl = luma(refRgba32f[idx + 0u], refRgba32f[idx + 1u], refRgba32f[idx + 2u]);
        const double cl = luma(candRgba32f[idx + 0u], candRgba32f[idx + 1u], candRgba32f[idx + 2u]);
        sumRefLuma += rl;
        sumCandLuma += cl;
        sumAbsLumaDiff += std::fabs(cl - rl);

        if (rl <= 1e-6 && cl > 1e-5) {
            ++m.leakPixels;
        } else if (rl > 1e-5 && cl < rl * 0.99) {
            ++m.deficitPixels;
        }

        if (outHeatmapRgba != nullptr) {
            // Cyan/blue = deficit (cand < ref), red/yellow = excess/leak (cand > ref).
            const float mag = std::clamp(static_cast<float>(pixMax) * amplify, 0.0f, 1.0f);
            const uint8_t u = static_cast<uint8_t>(std::round(mag * 255.0f));
            if (pixSigned < 0.0) {
                (*outHeatmapRgba)[idx + 0u] = 0u;
                (*outHeatmapRgba)[idx + 1u] = static_cast<uint8_t>(u / 2u);
                (*outHeatmapRgba)[idx + 2u] = u;
            } else {
                (*outHeatmapRgba)[idx + 0u] = u;
                (*outHeatmapRgba)[idx + 1u] = static_cast<uint8_t>(u / 2u);
                (*outHeatmapRgba)[idx + 2u] = 0u;
            }
            (*outHeatmapRgba)[idx + 3u] = 255u;
        }
    }

    if (m.surfacePixels > 0) {
        const double denomCh = static_cast<double>(m.surfacePixels) * 3.0;
        m.meanAbsError = sumAbs / denomCh;
        m.rmse = std::sqrt(sumSq / denomCh);
        m.maxAbsError = maxAbs;
        m.meanSignedError = sumSigned / denomCh;
        m.refMeanLuma = sumRefLuma / static_cast<double>(m.surfacePixels);
        m.candMeanLuma = sumCandLuma / static_cast<double>(m.surfacePixels);
        m.refMaxRgb = refMaxRgb;
        m.candMaxRgb = candMaxRgb;
        if (sumRefLuma > 1e-12) {
            m.relativeLumaError = sumAbsLumaDiff / sumRefLuma;
            m.signedLumaBiasRatio = (sumCandLuma - sumRefLuma) / sumRefLuma;
        } else if (sumAbsLumaDiff > 1e-12) {
            m.relativeLumaError = 1.0;
            m.signedLumaBiasRatio = 1.0;
        }
    }
    return m;
}

CompareResult compareRenderDirectories(const CompareOptions &options) {
    CompareResult res{};
    res.profile = options.profile;

    if (options.profile != "inspect" && options.profile != "regression") {
        res.status = "ERROR";
        res.exitCode = ExitCode::InvalidArgsOrScene;
        res.errorMessage = "Unsupported compare profile '" + options.profile + "'. Expected 'inspect' or 'regression'.";
        return res;
    }

    const std::filesystem::path refDir(options.referenceDir);
    const std::filesystem::path candDir(options.candidateDir);
    const std::filesystem::path outDir(options.outDir);

    const std::filesystem::path refFinalPath = resolveColorFile(refDir);
    const std::filesystem::path candFinalPath = resolveColorFile(candDir);

    uint32_t rw = 0, rh = 0, cw = 0, ch = 0;
    std::vector<uint8_t> refFinal, candFinal;
    std::string ioErr;
    if (!readPngRgba8(refFinalPath.string(), rw, rh, refFinal, ioErr) ||
        !readPngRgba8(candFinalPath.string(), cw, ch, candFinal, ioErr)) {
        res.status = "ERROR";
        res.exitCode = ExitCode::InvalidArgsOrScene;
        res.errorMessage = ioErr;
        return res;
    }
    if (rw != cw || rh != ch) {
        res.status = "ERROR";
        res.exitCode = ExitCode::InvalidArgsOrScene;
        res.errorMessage = "Resolution mismatch between reference (" + std::to_string(rw) + "x" + std::to_string(rh) +
                           ") and candidate (" + std::to_string(cw) + "x" + std::to_string(ch) + ").";
        return res;
    }

    std::vector<uint8_t> finalHeatmap;
    res.finalDiff = compareRgba8Buffers(rw, rh, refFinal.data(), candFinal.data(), &finalHeatmap, 4.0f);

    // Optional sun-visibility.png comparison.
    std::vector<uint8_t> sunVisHeatmap;
    const std::filesystem::path refSunPath = refDir / "sun-visibility.png";
    const std::filesystem::path candSunPath = candDir / "sun-visibility.png";
    if (std::filesystem::exists(refSunPath) && std::filesystem::exists(candSunPath)) {
        uint32_t srw = 0, srh = 0, scw = 0, sch = 0;
        std::vector<uint8_t> refSun, candSun;
        if (!readPngRgba8(refSunPath.string(), srw, srh, refSun, ioErr) ||
            !readPngRgba8(candSunPath.string(), scw, sch, candSun, ioErr) ||
            srw != rw || srh != rh || scw != rw || sch != rh) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = ioErr.empty() ? "sun-visibility.png dimension mismatch." : ioErr;
            return res;
        }
        res.sunVisDiff = compareRgba8Buffers(rw, rh, refSun.data(), candSun.data(), &sunVisHeatmap, 1.0f);
    }

    // Optional depth.bin comparison.
    const std::filesystem::path refDepthPath = refDir / "depth.bin";
    const std::filesystem::path candDepthPath = candDir / "depth.bin";
    const size_t expectedCount = static_cast<size_t>(rw) * static_cast<size_t>(rh);
    if (std::filesystem::exists(refDepthPath) && std::filesystem::exists(candDepthPath)) {
        std::vector<uint8_t> refBytes, candBytes;
        if (!readBinaryFile(refDepthPath, refBytes, ioErr) || !readBinaryFile(candDepthPath, candBytes, ioErr)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = ioErr;
            return res;
        }
        if (refBytes.size() != expectedCount * sizeof(float) || candBytes.size() != expectedCount * sizeof(float)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = "depth.bin byte size does not match image resolution.";
            return res;
        }
        res.depthDiff = compareDepthBuffers(reinterpret_cast<const float *>(refBytes.data()),
                                            reinterpret_cast<const float *>(candBytes.data()),
                                            expectedCount);
    }

    // Optional material-id.bin comparison.
    const std::filesystem::path refMatPath = refDir / "material-id.bin";
    const std::filesystem::path candMatPath = candDir / "material-id.bin";
    if (std::filesystem::exists(refMatPath) && std::filesystem::exists(candMatPath)) {
        std::vector<uint8_t> refBytes, candBytes;
        if (!readBinaryFile(refMatPath, refBytes, ioErr) || !readBinaryFile(candMatPath, candBytes, ioErr)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = ioErr;
            return res;
        }
        if (refBytes.size() != expectedCount * sizeof(uint32_t) || candBytes.size() != expectedCount * sizeof(uint32_t)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = "material-id.bin byte size does not match image resolution.";
            return res;
        }
        res.materialDiff = compareMaterialIdBuffers(reinterpret_cast<const uint32_t *>(refBytes.data()),
                                                    reinterpret_cast<const uint32_t *>(candBytes.data()),
                                                    expectedCount);
    }

    // Optional pre-tonemap FP32 linear direct local-light comparison (local-direct-linear.bin).
    std::vector<uint8_t> linearLocalHeatmap;
    const std::filesystem::path refLinPath = refDir / "local-direct-linear.bin";
    const std::filesystem::path candLinPath = candDir / "local-direct-linear.bin";
    if (std::filesystem::exists(refLinPath) && std::filesystem::exists(candLinPath)) {
        std::vector<uint8_t> refBytes, candBytes;
        if (!readBinaryFile(refLinPath, refBytes, ioErr) || !readBinaryFile(candLinPath, candBytes, ioErr)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = ioErr;
            return res;
        }
        const size_t expectedLinBytes = expectedCount * 4u * sizeof(float);
        if (refBytes.size() != expectedLinBytes || candBytes.size() != expectedLinBytes) {
            res.status = "ERROR";
            res.exitCode = ExitCode::InvalidArgsOrScene;
            res.errorMessage = "local-direct-linear.bin byte size does not match image resolution.";
            return res;
        }
        res.linearLocalDiff = compareLinearLocalBuffers(rw, rh,
                                                        reinterpret_cast<const float *>(refBytes.data()),
                                                        reinterpret_cast<const float *>(candBytes.data()),
                                                        &linearLocalHeatmap,
                                                        2.0f);
    }

    // Evaluate regression / contract assertions.
    if (options.profile == "regression") {
        if (options.expectSameGeometry) {
            if (!res.depthDiff.compared || !res.materialDiff.compared) {
                res.failedChecks.push_back("missing_geometry_buffers");
            } else {
                if (res.depthDiff.maxAbsDiff <= options.maxDepthDiff) {
                    res.passedChecks.push_back("geometry_depth_identical");
                } else {
                    res.failedChecks.push_back("geometry_depth_diff_exceeded");
                }
                if (res.materialDiff.mismatchedPixels <= options.maxMaterialMismatches) {
                    res.passedChecks.push_back("geometry_material_id_identical");
                } else {
                    res.failedChecks.push_back("geometry_material_id_mismatch");
                }
            }
        }

        if (options.expectShadowDiff) {
            if (!res.sunVisDiff.compared) {
                res.failedChecks.push_back("missing_sun_visibility");
            } else if (res.sunVisDiff.changedPixelRatio >= options.minShadowChangedRatio) {
                res.passedChecks.push_back("sun_visibility_changed_as_expected");
            } else {
                res.failedChecks.push_back("sun_visibility_diff_too_small");
            }
        } else {
            // Standard equality regression check on final image + optional depth/materialId.
            if (res.finalDiff.meanAbsDiff <= options.maxFinalMae) {
                res.passedChecks.push_back("final_mae_within_threshold");
            } else {
                res.failedChecks.push_back("final_mae_exceeded");
            }
            if (res.finalDiff.maxAbsDiff <= options.maxFinalMaxDiff) {
                res.passedChecks.push_back("final_max_diff_within_threshold");
            } else {
                res.failedChecks.push_back("final_max_diff_exceeded");
            }
            if (res.depthDiff.compared) {
                if (res.depthDiff.maxAbsDiff <= options.maxDepthDiff) {
                    res.passedChecks.push_back("depth_within_threshold");
                } else {
                    res.failedChecks.push_back("depth_diff_exceeded");
                }
            }
            if (res.materialDiff.compared) {
                if (res.materialDiff.mismatchedPixels <= options.maxMaterialMismatches) {
                    res.passedChecks.push_back("material_id_identical");
                } else {
                    res.failedChecks.push_back("material_id_mismatch");
                }
            }
        }

        if (!res.failedChecks.empty()) {
            res.status = "FAIL";
            res.exitCode = ExitCode::VisualRegression;
            res.errorMessage = "Regression comparison failed (" + std::to_string(res.failedChecks.size()) + " check(s)).";
        } else {
            res.status = "PASS";
            res.exitCode = ExitCode::Ok;
        }
    } else {
        res.status = "OK";
        res.exitCode = ExitCode::Ok;
    }

    // Write output artifacts when --out is specified.
    if (!options.outDir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(outDir, ec);
        if (ec) {
            res.status = "ERROR";
            res.exitCode = ExitCode::DeviceOrInternalError;
            res.errorMessage = "Failed to create compare output directory: " + ec.message();
            return res;
        }

        if (!writePngRgba8((outDir / "diff.png").string(), rw, rh, finalHeatmap.data(), ioErr)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::DeviceOrInternalError;
            res.errorMessage = ioErr;
            return res;
        }
        if (res.sunVisDiff.compared && !sunVisHeatmap.empty()) {
            if (!writePngRgba8((outDir / "sun-visibility-diff.png").string(), rw, rh, sunVisHeatmap.data(), ioErr)) {
                res.status = "ERROR";
                res.exitCode = ExitCode::DeviceOrInternalError;
                res.errorMessage = ioErr;
                return res;
            }
        }
        if (res.linearLocalDiff.compared && !linearLocalHeatmap.empty()) {
            if (!writePngRgba8((outDir / "local-direct-linear-diff.png").string(), rw, rh, linearLocalHeatmap.data(), ioErr)) {
                res.status = "ERROR";
                res.exitCode = ExitCode::DeviceOrInternalError;
                res.errorMessage = ioErr;
                return res;
            }
        }
        if (!writeTextFileLocal(outDir / "metrics.json", toMetricsJson(res).dump(2) + "\n", ioErr) ||
            !writeTextFileLocal(outDir / "summary.json", toSummaryJson(res, options).dump(2) + "\n", ioErr)) {
            res.status = "ERROR";
            res.exitCode = ExitCode::DeviceOrInternalError;
            res.errorMessage = ioErr;
            return res;
        }
    }

    return res;
}

nlohmann::json toMetricsJson(const CompareResult &result) {
    auto imgToJson = [](const ImageDiffMetrics &m) {
        return nlohmann::json{
            {"compared", m.compared},
            {"width", m.width},
            {"height", m.height},
            {"totalPixels", m.totalPixels},
            {"changedPixels", m.changedPixels},
            {"changedPixelRatio", m.changedPixelRatio},
            {"meanAbsDiff", m.meanAbsDiff},
            {"maxAbsDiff", m.maxAbsDiff},
            {"rmse", m.rmse},
        };
    };

    return nlohmann::json{
        {"schema", "renderlab.compare-metrics/1"},
        {"final", imgToJson(result.finalDiff)},
        {"sunVisibility", imgToJson(result.sunVisDiff)},
        {"depth", {
            {"compared", result.depthDiff.compared},
            {"totalPixels", result.depthDiff.totalPixels},
            {"changedPixels", result.depthDiff.changedPixels},
            {"meanAbsDiff", result.depthDiff.meanAbsDiff},
            {"p95AbsDiff", result.depthDiff.p95AbsDiff},
            {"maxAbsDiff", result.depthDiff.maxAbsDiff},
        }},
        {"materialId", {
            {"compared", result.materialDiff.compared},
            {"totalPixels", result.materialDiff.totalPixels},
            {"mismatchedPixels", result.materialDiff.mismatchedPixels},
            {"mismatchedRatio", result.materialDiff.mismatchedRatio},
        }},
        {"localDirectLinear", {
            {"compared", result.linearLocalDiff.compared},
            {"width", result.linearLocalDiff.width},
            {"height", result.linearLocalDiff.height},
            {"surfacePixels", result.linearLocalDiff.surfacePixels},
            {"meanAbsError", result.linearLocalDiff.meanAbsError},
            {"rmse", result.linearLocalDiff.rmse},
            {"maxAbsError", result.linearLocalDiff.maxAbsError},
            {"meanSignedError", result.linearLocalDiff.meanSignedError},
            {"relativeLumaError", result.linearLocalDiff.relativeLumaError},
            {"signedLumaBiasRatio", result.linearLocalDiff.signedLumaBiasRatio},
            {"refMeanLuma", result.linearLocalDiff.refMeanLuma},
            {"candMeanLuma", result.linearLocalDiff.candMeanLuma},
            {"refMaxRgb", result.linearLocalDiff.refMaxRgb},
            {"candMaxRgb", result.linearLocalDiff.candMaxRgb},
            {"leakPixels", result.linearLocalDiff.leakPixels},
            {"deficitPixels", result.linearLocalDiff.deficitPixels},
        }},
    };
}

nlohmann::json toSummaryJson(const CompareResult &result, const CompareOptions &options) {
    return nlohmann::json{
        {"schema", "renderlab.compare-summary/1"},
        {"status", result.status},
        {"exitCode", static_cast<int>(result.exitCode)},
        {"profile", result.profile},
        {"referenceDir", options.referenceDir},
        {"candidateDir", options.candidateDir},
        {"expectSameGeometry", options.expectSameGeometry},
        {"expectShadowDiff", options.expectShadowDiff},
        {"passedChecks", result.passedChecks},
        {"failedChecks", result.failedChecks},
        {"errorMessage", result.errorMessage},
    };
}

} // namespace hybrid_core
