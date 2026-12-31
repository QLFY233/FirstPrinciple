#include "hybrid_core/rlscene.hpp"

#include "hybrid_core/procedural_scene.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace hybrid_core {

namespace {

namespace fs = std::filesystem;

std::string normalizeRelPathKey(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        out.push_back(c == '\\' ? '/' : c);
    }
    while (out.size() >= 2 && out[0] == '.' && out[1] == '/') {
        out.erase(0, 2);
    }
    return out;
}

bool normalizeSha256Hex(const std::string &raw, std::string &outLower) {
    if (raw.size() != 64) return false;
    outLower.resize(64);
    for (size_t i = 0; i < 64; ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c >= '0' && c <= '9') {
            outLower[i] = static_cast<char>(c);
        } else if (c >= 'a' && c <= 'f') {
            outLower[i] = static_cast<char>(c);
        } else if (c >= 'A' && c <= 'F') {
            outLower[i] = static_cast<char>(c - 'A' + 'a');
        } else {
            return false;
        }
    }
    return true;
}

bool splitAndValidateSafeRelPath(std::string_view relPath,
                                 std::vector<std::string> &segmentsOut,
                                 std::string &errorOut) {
    segmentsOut.clear();
    if (relPath.empty()) {
        errorOut = "Empty relative path in scene manifest/events.";
        return false;
    }
    if (relPath[0] == '/' || relPath[0] == '\\') {
        errorOut = "Absolute path rejected: '" + std::string(relPath) + "'";
        return false;
    }
    for (char c : relPath) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20u) {
            errorOut = "Control character rejected in path: '" + std::string(relPath) + "'";
            return false;
        }
        if (c == ':') {
            errorOut = "Drive letter or colon rejected in relative path: '" + std::string(relPath) + "'";
            return false;
        }
    }

    size_t pos = 0;
    while (pos <= relPath.size()) {
        size_t sep = relPath.find_first_of("/\\", pos);
        if (sep == std::string_view::npos) sep = relPath.size();
        const std::string_view seg = relPath.substr(pos, sep - pos);
        if (seg == "..") {
            errorOut = "Path traversal ('..') rejected: '" + std::string(relPath) + "'";
            return false;
        }
        if (!seg.empty() && seg != ".") {
            segmentsOut.emplace_back(seg);
        }
        if (sep == relPath.size()) break;
        pos = sep + 1;
    }

    if (segmentsOut.empty()) {
        errorOut = "Path resolves to scene root directory instead of a file: '" + std::string(relPath) + "'";
        return false;
    }
    return true;
}

bool resolveSafeSceneFile(const fs::path &canonicalSceneRoot,
                          const std::string &relPath,
                          fs::path &canonicalFileOut,
                          std::string &errorOut) {
    std::vector<std::string> segments;
    if (!splitAndValidateSafeRelPath(relPath, segments, errorOut)) {
        return false;
    }

    std::error_code ec;
    fs::path cur = canonicalSceneRoot;
    for (const auto &seg : segments) {
        cur /= seg;
        const fs::file_status st = fs::symlink_status(cur, ec);
        if (ec) {
            errorOut = "Failed to stat scene path '" + relPath + "': " + ec.message();
            return false;
        }
        if (st.type() == fs::file_type::not_found) {
            errorOut = "Missing scene file: '" + relPath + "'";
            return false;
        }
        if (st.type() == fs::file_type::symlink) {
            errorOut = "Symlink rejected inside scene directory: '" + relPath + "'";
            return false;
        }
    }

    const fs::path canon = fs::canonical(cur, ec);
    if (ec) {
        errorOut = "Failed to canonicalize scene file '" + relPath + "': " + ec.message();
        return false;
    }

    // Verify canonical file resides strictly inside canonicalSceneRoot.
    const fs::path relCheck = canon.lexically_relative(canonicalSceneRoot);
    if (relCheck.empty() || relCheck == ".") {
        errorOut = "Scene path escapes or aliases scene root: '" + relPath + "'";
        return false;
    }
    auto firstIt = relCheck.begin();
    if (firstIt == relCheck.end() || *firstIt == ".." || firstIt->string().find(':') != std::string::npos) {
        errorOut = "Scene path escapes scene directory: '" + relPath + "'";
        return false;
    }

    if (!fs::is_regular_file(canon, ec) || ec) {
        errorOut = "Scene path is not a regular file: '" + relPath + "'";
        return false;
    }

    canonicalFileOut = canon;
    return true;
}

bool readAndHashFileSlice(const fs::path &filePath,
                          uint64_t offset,
                          uint64_t byteLength,
                          const std::string &expectedShaLower,
                          std::vector<uint8_t> *outBytes,
                          std::string &errorOut) {
    std::error_code ec;
    const uint64_t fileSize = fs::file_size(filePath, ec);
    if (ec) {
        errorOut = "Failed to query file size for '" + filePath.string() + "': " + ec.message();
        return false;
    }
    if (byteLength > rlscene_v1::kMaxSingleBufferBytes) {
        errorOut = "Buffer byteLength (" + std::to_string(byteLength) + ") exceeds kMaxSingleBufferBytes (" +
                   std::to_string(rlscene_v1::kMaxSingleBufferBytes) + ").";
        return false;
    }
    if (offset > fileSize || byteLength > (fileSize - offset)) {
        errorOut = "Buffer slice [offset=" + std::to_string(offset) + ", byteLength=" + std::to_string(byteLength) +
                   "] exceeds file size (" + std::to_string(fileSize) + ") for '" + filePath.filename().string() + "'.";
        return false;
    }
    if (offset == 0 && fileSize != byteLength) {
        errorOut = "File byte size mismatch for '" + filePath.filename().string() + "': expected " +
                   std::to_string(byteLength) + " bytes, got " + std::to_string(fileSize) + " bytes.";
        return false;
    }

    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) {
        errorOut = "Failed to open scene file: '" + filePath.string() + "'";
        return false;
    }
    if (offset > 0) {
        ifs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!ifs.good()) {
            errorOut = "Failed to seek in scene file: '" + filePath.string() + "'";
            return false;
        }
    }

    rlscene_v1::InlineSha256 hasher;
    if (outBytes != nullptr) {
        outBytes->resize(static_cast<size_t>(byteLength));
        if (byteLength > 0) {
            ifs.read(reinterpret_cast<char *>(outBytes->data()), static_cast<std::streamsize>(byteLength));
            if (static_cast<uint64_t>(ifs.gcount()) != byteLength) {
                errorOut = "Short read while reading scene file: '" + filePath.filename().string() + "'";
                return false;
            }
            hasher.update(outBytes->data(), outBytes->size());
        }
    } else {
        std::vector<uint8_t> chunk(std::min<uint64_t>(byteLength, 1024ull * 1024ull));
        uint64_t remaining = byteLength;
        while (remaining > 0) {
            const size_t toRead = static_cast<size_t>(std::min<uint64_t>(remaining, chunk.size()));
            ifs.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(toRead));
            if (static_cast<size_t>(ifs.gcount()) != toRead) {
                errorOut = "Short read while hashing scene file: '" + filePath.filename().string() + "'";
                return false;
            }
            hasher.update(chunk.data(), toRead);
            remaining -= toRead;
        }
    }

    const std::string actualSha = hasher.finalHex();
    if (actualSha != expectedShaLower) {
        errorOut = "SHA-256 mismatch for '" + filePath.filename().string() + "': expected " +
                   expectedShaLower + ", got " + actualSha;
        return false;
    }
    return true;
}

bool parseJsonUint64(const nlohmann::json &j, uint64_t &out) {
    if (j.is_number_unsigned()) {
        out = j.get<uint64_t>();
        return true;
    }
    if (j.is_number_integer()) {
        const int64_t v = j.get<int64_t>();
        if (v < 0) return false;
        out = static_cast<uint64_t>(v);
        return true;
    }
    return false;
}

bool parseJsonUint32(const nlohmann::json &j, uint32_t &out) {
    uint64_t v = 0;
    if (!parseJsonUint64(j, v) || v > 0xFFFFFFFFull) return false;
    out = static_cast<uint32_t>(v);
    return true;
}

bool parseVec3Double(const nlohmann::json &j, std::array<double, 3> &out) {
    if (!j.is_array() || j.size() != 3) return false;
    for (size_t i = 0; i < 3; ++i) {
        if (!j[i].is_number()) return false;
        const double v = j[i].get<double>();
        if (!std::isfinite(v)) return false;
        out[i] = v;
    }
    return true;
}

bool parseVec3Float(const nlohmann::json &j, std::array<float, 3> &out) {
    if (!j.is_array() || j.size() != 3) return false;
    for (size_t i = 0; i < 3; ++i) {
        if (!j[i].is_number()) return false;
        const float v = j[i].get<float>();
        if (!std::isfinite(v)) return false;
        out[i] = v;
    }
    return true;
}

bool parseNonNegativeFloat(const nlohmann::json &j, float &out) {
    if (!j.is_number()) return false;
    const double d = j.get<double>();
    if (!std::isfinite(d) || d < 0.0) return false;
    const float f = static_cast<float>(d);
    if (!std::isfinite(f) || f < 0.0f) return false;
    out = f;
    return true;
}

bool isAllowedLocalLightKey(std::string_view key, bool allowEventEnvelopeKeys) {
    if (allowEventEnvelopeKeys && (key == "frame" || key == "seq" || key == "op")) {
        return true;
    }
    return key == "id" ||
           key == "position" ||
           key == "color" ||
           key == "range" ||
           key == "radius" ||
           key == "direction" ||
           key == "shape" ||
           key == "kind" ||
           key == "falloff" ||
           key == "flags" ||
           key == "priority_bias";
}

struct VerifiedBufferEntry {
    RlBufferDesc desc;
    fs::path canonicalPath;
};

bool addSceneBytesChecked(uint64_t &totalBytes, uint64_t addBytes, std::string &errorOut) {
    if (addBytes > rlscene_v1::kMaxTotalSceneBytes ||
        totalBytes > rlscene_v1::kMaxTotalSceneBytes - addBytes) {
        errorOut = "Total scene bytes exceed kMaxTotalSceneBytes (" +
                   std::to_string(rlscene_v1::kMaxTotalSceneBytes) + ").";
        return false;
    }
    totalBytes += addBytes;
    return true;
}

bool decodeAndValidateSectionGeometry(const VerifiedBufferEntry &vbuf,
                                      const VerifiedBufferEntry &ibuf,
                                      const std::string &sectionLabel,
                                      bool hasExpectedVertCount,
                                      uint64_t expectedVertCount,
                                      bool hasExpectedIdxCount,
                                      uint64_t expectedIdxCount,
                                      std::vector<rlscene_v1::RlSceneVertex> *vertsOut,
                                      std::vector<uint32_t> *indicesOut,
                                      uint64_t &vertCountOut,
                                      uint64_t &triCountOut,
                                      std::string &errorOut) {
    if (vbuf.desc.stride != 0 && vbuf.desc.stride != rlscene_v1::kVertexStrideBytes) {
        errorOut = "Section '" + sectionLabel + "' vertex buffer stride must be 64, got " +
                   std::to_string(vbuf.desc.stride);
        return false;
    }
    if ((vbuf.desc.byteLength % rlscene_v1::kVertexStrideBytes) != 0) {
        errorOut = "Section '" + sectionLabel + "' vertex buffer byteLength is not a multiple of 64.";
        return false;
    }
    if (ibuf.desc.stride != 0 && ibuf.desc.stride != 4ull) {
        errorOut = "Section '" + sectionLabel + "' index buffer stride must be 4, got " +
                   std::to_string(ibuf.desc.stride);
        return false;
    }
    if ((ibuf.desc.byteLength % 4ull) != 0) {
        errorOut = "Section '" + sectionLabel + "' index buffer byteLength is not a multiple of 4.";
        return false;
    }

    const uint64_t vertCount = vbuf.desc.byteLength / rlscene_v1::kVertexStrideBytes;
    const uint64_t idxCount = ibuf.desc.byteLength / 4ull;
    if (hasExpectedVertCount && expectedVertCount != vertCount) {
        errorOut = "Section '" + sectionLabel + "' vertexCount (" + std::to_string(expectedVertCount) +
                   ") does not match buffer vertex count (" + std::to_string(vertCount) + ").";
        return false;
    }
    if (hasExpectedIdxCount && expectedIdxCount != idxCount) {
        errorOut = "Section '" + sectionLabel + "' indexCount (" + std::to_string(expectedIdxCount) +
                   ") does not match buffer index count (" + std::to_string(idxCount) + ").";
        return false;
    }
    if ((idxCount % 3ull) != 0) {
        errorOut = "Section '" + sectionLabel + "' indexCount (" + std::to_string(idxCount) +
                   ") is not divisible by 3.";
        return false;
    }
    if (idxCount > 0 && vertCount == 0) {
        errorOut = "Section '" + sectionLabel + "' has non-zero indices but zero vertices.";
        return false;
    }

    std::vector<uint8_t> vBytes;
    std::vector<uint8_t> iBytes;
    if (!readAndHashFileSlice(vbuf.canonicalPath, vbuf.desc.offset, vbuf.desc.byteLength, vbuf.desc.sha256, &vBytes, errorOut) ||
        !readAndHashFileSlice(ibuf.canonicalPath, ibuf.desc.offset, ibuf.desc.byteLength, ibuf.desc.sha256, &iBytes, errorOut)) {
        return false;
    }

    std::vector<rlscene_v1::RlSceneVertex> verts;
    if (vertsOut != nullptr) verts.reserve(static_cast<size_t>(vertCount));
    for (uint64_t i = 0; i < vertCount; ++i) {
        const auto v = rlscene_v1::decodeRlSceneVertex(vBytes.data() + static_cast<size_t>(i) * rlscene_v1::kVertexStrideBytes);
        if (!std::isfinite(v.pos[0]) || !std::isfinite(v.pos[1]) || !std::isfinite(v.pos[2])) {
            errorOut = "Section '" + sectionLabel + "' has non-finite vertex position at index " + std::to_string(i);
            return false;
        }
        if (!std::isfinite(v.normal[0]) || !std::isfinite(v.normal[1]) || !std::isfinite(v.normal[2])) {
            errorOut = "Section '" + sectionLabel + "' has non-finite vertex normal at index " + std::to_string(i);
            return false;
        }
        if (!std::isfinite(v.uv[0]) || !std::isfinite(v.uv[1]) ||
            !std::isfinite(v.roughness) || !std::isfinite(v.emission)) {
            errorOut = "Section '" + sectionLabel + "' has non-finite vertex uv/roughness/emission at index " + std::to_string(i);
            return false;
        }
        if (vertsOut != nullptr) verts.push_back(v);
    }

    std::vector<uint32_t> indices;
    if (indicesOut != nullptr) indices.reserve(static_cast<size_t>(idxCount));
    for (uint64_t i = 0; i < idxCount; ++i) {
        const uint32_t idx = rlscene_v1::detail::readU32LE(iBytes.data() + static_cast<size_t>(i) * 4u);
        if (static_cast<uint64_t>(idx) >= vertCount) {
            errorOut = "Section '" + sectionLabel + "' index out of bounds at " + std::to_string(i) +
                       ": index=" + std::to_string(idx) + " >= vertexCount=" + std::to_string(vertCount);
            return false;
        }
        if (indicesOut != nullptr) indices.push_back(idx);
    }

    if (vertsOut != nullptr) *vertsOut = std::move(verts);
    if (indicesOut != nullptr) *indicesOut = std::move(indices);
    vertCountOut = vertCount;
    triCountOut = idxCount / 3ull;
    return true;
}

bool loadOrValidateRlSceneImpl(const std::string &sceneDir,
                               bool retainPayloads,
                               RlValidationReport &reportOut,
                               RlScene *sceneOut,
                               std::string &errorOut) {
    reportOut = RlValidationReport{};
    reportOut.sceneDir = sceneDir;
    reportOut.exitCode = ExitCode::InvalidArgsOrScene;

    auto fail = [&](const std::string &msg) -> bool {
        errorOut = msg;
        reportOut.valid = false;
        reportOut.exitCode = ExitCode::InvalidArgsOrScene;
        reportOut.errorMessage = msg;
        return false;
    };

    if (sceneDir.empty()) {
        return fail("Scene directory path is empty.");
    }

    std::error_code ec;
    const fs::path rawRoot(sceneDir);
    if (!fs::exists(rawRoot, ec) || !fs::is_directory(rawRoot, ec)) {
        return fail("Scene directory does not exist or is not a directory: '" + sceneDir + "'");
    }
    const fs::path canonicalRoot = fs::canonical(rawRoot, ec);
    if (ec) {
        return fail("Failed to canonicalize scene directory '" + sceneDir + "': " + ec.message());
    }

    // 1. Read and parse manifest.json.
    fs::path manifestPath;
    if (!resolveSafeSceneFile(canonicalRoot, "manifest.json", manifestPath, errorOut)) {
        return fail(errorOut);
    }

    nlohmann::json manifest;
    {
        std::ifstream ifs(manifestPath, std::ios::binary);
        if (!ifs.is_open()) {
            return fail("Failed to open manifest.json.");
        }
        try {
            ifs >> manifest;
        } catch (const std::exception &e) {
            return fail(std::string("Invalid JSON in manifest.json: ") + e.what());
        }
    }
    if (!manifest.is_object()) {
        return fail("manifest.json root must be a JSON object.");
    }

    // 2. Validate schema and major version == 1.
    if (!manifest.contains("schema") || !manifest["schema"].is_string()) {
        return fail("manifest.json missing string field 'schema'.");
    }
    const std::string schema = manifest["schema"].get<std::string>();
    const size_t slashPos = schema.rfind('/');
    if (slashPos == std::string::npos || slashPos + 1 >= schema.size()) {
        return fail("Malformed schema identifier in manifest.json: '" + schema + "'");
    }
    uint32_t schemaMajor = 0;
    try {
        size_t pos = 0;
        const std::string verPart = schema.substr(slashPos + 1);
        const unsigned long v = std::stoul(verPart, &pos, 10);
        if (pos != verPart.size() || v > 0xFFFFFFFFul) {
            return fail("Malformed schema major version in '" + schema + "'");
        }
        schemaMajor = static_cast<uint32_t>(v);
    } catch (...) {
        return fail("Malformed schema major version in '" + schema + "'");
    }
    if (schema != rlscene_v1::kSchema || schemaMajor != rlscene_v1::kMajorVersion) {
        return fail("Unsupported scene schema '" + schema + "' (expected '" +
                    std::string(rlscene_v1::kSchema) + "' with major version 1).");
    }
    if (manifest.contains("majorVersion")) {
        uint32_t explicitMajor = 0;
        if (!parseJsonUint32(manifest["majorVersion"], explicitMajor) ||
            explicitMajor != rlscene_v1::kMajorVersion) {
            return fail("Unsupported manifest majorVersion (expected 1).");
        }
    }

    reportOut.manifest.schema = schema;
    reportOut.manifest.majorVersion = schemaMajor;
    reportOut.manifest.id = manifest.contains("id") && manifest["id"].is_string()
                                ? manifest["id"].get<std::string>()
                                : "scene";
    if (manifest.contains("source") && manifest["source"].is_object() &&
        manifest["source"].contains("kind") && manifest["source"]["kind"].is_string()) {
        reportOut.manifest.sourceKind = manifest["source"]["kind"].get<std::string>();
    }

    if (manifest.contains("worldOriginBlocks")) {
        if (!parseVec3Double(manifest["worldOriginBlocks"], reportOut.manifest.worldOriginBlocks)) {
            return fail("manifest.worldOriginBlocks must be an array of 3 finite numbers.");
        }
    }

    // 3. Validate frame range & weather metadata.
    if (!manifest.contains("frame") || !manifest["frame"].is_object()) {
        return fail("manifest.json missing object field 'frame'.");
    }
    const auto &jFrame = manifest["frame"];
    if (!jFrame.contains("first") || !jFrame.contains("last") ||
        !parseJsonUint32(jFrame["first"], reportOut.manifest.frameFirst) ||
        !parseJsonUint32(jFrame["last"], reportOut.manifest.frameLast)) {
        return fail("manifest.frame must specify unsigned integer 'first' and 'last'.");
    }
    if (reportOut.manifest.frameFirst > reportOut.manifest.frameLast) {
        return fail("manifest.frame.first > manifest.frame.last.");
    }
    if (jFrame.contains("dt")) {
        if (!jFrame["dt"].is_number() || !std::isfinite(jFrame["dt"].get<double>()) || jFrame["dt"].get<double>() <= 0.0) {
            return fail("manifest.frame.dt must be a finite positive number.");
        }
        reportOut.manifest.frameDt = jFrame["dt"].get<double>();
    }
    if (jFrame.contains("seed")) {
        if (!parseJsonUint32(jFrame["seed"], reportOut.manifest.frameSeed)) {
            return fail("manifest.frame.seed must be an unsigned integer.");
        }
    }

    if (manifest.contains("weather")) {
        if (!manifest["weather"].is_object()) {
            return fail("manifest.weather must be a JSON object.");
        }
        const auto &jw = manifest["weather"];
        if (jw.contains("rain")) {
            if (!jw["rain"].is_number() || !std::isfinite(jw["rain"].get<float>())) {
                return fail("manifest.weather.rain must be a finite number.");
            }
            reportOut.manifest.weather.rain = std::clamp(jw["rain"].get<float>(), 0.0f, 1.0f);
        }
        if (jw.contains("sunEnabled")) {
            if (!jw["sunEnabled"].is_boolean()) {
                return fail("manifest.weather.sunEnabled must be a boolean.");
            }
            reportOut.manifest.weather.sunEnabled = jw["sunEnabled"].get<bool>();
        }
        if (jw.contains("skyType")) {
            if (!parseJsonUint32(jw["skyType"], reportOut.manifest.weather.skyType)) {
                return fail("manifest.weather.skyType must be an unsigned integer.");
            }
        }
    }

    // 4. Validate and index all declared buffers (checking path safety, overflow, caps, SHA-256).
    if (!manifest.contains("buffers") || !manifest["buffers"].is_array()) {
        return fail("manifest.json missing array field 'buffers'.");
    }

    std::vector<VerifiedBufferEntry> verifiedBuffers;
    std::unordered_map<std::string, size_t> bufById;
    std::unordered_map<std::string, size_t> bufByNormPath;
    std::set<std::string> verifiedFilesSet;
    uint64_t totalSceneBytes = 0;

    verifiedBuffers.reserve(manifest["buffers"].size());
    for (size_t i = 0; i < manifest["buffers"].size(); ++i) {
        const auto &jb = manifest["buffers"][i];
        if (!jb.is_object()) {
            return fail("manifest.buffers[" + std::to_string(i) + "] must be an object.");
        }
        if (!jb.contains("path") || !jb["path"].is_string()) {
            return fail("manifest.buffers[" + std::to_string(i) + "] missing string 'path'.");
        }
        if (!jb.contains("byteLength")) {
            return fail("manifest.buffers[" + std::to_string(i) + "] missing 'byteLength'.");
        }
        if (!jb.contains("sha256") || !jb["sha256"].is_string()) {
            return fail("manifest.buffers[" + std::to_string(i) + "] missing string 'sha256'.");
        }

        VerifiedBufferEntry entry{};
        entry.desc.path = jb["path"].get<std::string>();
        entry.desc.id = (jb.contains("id") && jb["id"].is_string() && !jb["id"].get<std::string>().empty())
                            ? jb["id"].get<std::string>()
                            : normalizeRelPathKey(entry.desc.path);
        if (jb.contains("kind") && jb["kind"].is_string()) entry.desc.kind = jb["kind"].get<std::string>();
        if (jb.contains("format") && jb["format"].is_string()) entry.desc.format = jb["format"].get<std::string>();

        if (!parseJsonUint64(jb["byteLength"], entry.desc.byteLength)) {
            return fail("Invalid byteLength in buffer '" + entry.desc.id + "'.");
        }
        if (jb.contains("offset") && !parseJsonUint64(jb["offset"], entry.desc.offset)) {
            return fail("Invalid offset in buffer '" + entry.desc.id + "'.");
        }
        if (jb.contains("stride") && !parseJsonUint64(jb["stride"], entry.desc.stride)) {
            return fail("Invalid stride in buffer '" + entry.desc.id + "'.");
        }
        if (jb.contains("count") && !parseJsonUint64(jb["count"], entry.desc.count)) {
            return fail("Invalid count in buffer '" + entry.desc.id + "'.");
        }

        if (!normalizeSha256Hex(jb["sha256"].get<std::string>(), entry.desc.sha256)) {
            return fail("Invalid sha256 hex string in buffer '" + entry.desc.id + "'.");
        }

        // Check count * stride uint64 overflow and byteLength consistency.
        if (entry.desc.stride > 0 && jb.contains("count")) {
            if (entry.desc.count > (std::numeric_limits<uint64_t>::max() / entry.desc.stride)) {
                return fail("Buffer '" + entry.desc.id + "' count * stride uint64 overflow.");
            }
            const uint64_t product = entry.desc.count * entry.desc.stride;
            if (product != entry.desc.byteLength) {
                return fail("Buffer '" + entry.desc.id + "' byteLength (" + std::to_string(entry.desc.byteLength) +
                            ") != count * stride (" + std::to_string(product) + ").");
            }
        }
        if (entry.desc.byteLength > rlscene_v1::kMaxSingleBufferBytes) {
            return fail("Buffer '" + entry.desc.id + "' exceeds kMaxSingleBufferBytes.");
        }
        if (entry.desc.offset > (std::numeric_limits<uint64_t>::max() - entry.desc.byteLength)) {
            return fail("Buffer '" + entry.desc.id + "' offset + byteLength uint64 overflow.");
        }
        if (!addSceneBytesChecked(totalSceneBytes, entry.desc.byteLength, errorOut)) {
            return fail(errorOut);
        }

        if (!resolveSafeSceneFile(canonicalRoot, entry.desc.path, entry.canonicalPath, errorOut)) {
            return fail(errorOut);
        }
        if (!readAndHashFileSlice(entry.canonicalPath,
                                  entry.desc.offset,
                                  entry.desc.byteLength,
                                  entry.desc.sha256,
                                  nullptr,
                                  errorOut)) {
            return fail(errorOut);
        }

        if (bufById.count(entry.desc.id) > 0) {
            return fail("Duplicate buffer id in manifest.json: '" + entry.desc.id + "'");
        }
        const size_t idx = verifiedBuffers.size();
        bufById[entry.desc.id] = idx;
        bufByNormPath[normalizeRelPathKey(entry.desc.path)] = idx;
        verifiedFilesSet.insert(entry.canonicalPath.string());
        verifiedBuffers.push_back(std::move(entry));
    }

    auto findBufferRef = [&](const std::string &ref, const VerifiedBufferEntry *&outEntry) -> bool {
        auto itId = bufById.find(ref);
        if (itId != bufById.end()) {
            outEntry = &verifiedBuffers[itId->second];
            return true;
        }
        const std::string norm = normalizeRelPathKey(ref);
        auto itPath = bufByNormPath.find(norm);
        if (itPath != bufByNormPath.end()) {
            outEntry = &verifiedBuffers[itPath->second];
            return true;
        }
        return false;
    };

    // 5. Validate camera.framesBuffer and decode/check all RlFrameRecord entries.
    if (!manifest.contains("camera") || !manifest["camera"].is_object() ||
        !manifest["camera"].contains("framesBuffer") || !manifest["camera"]["framesBuffer"].is_string()) {
        return fail("manifest.camera.framesBuffer string is required.");
    }
    const std::string framesBufRef = manifest["camera"]["framesBuffer"].get<std::string>();
    const VerifiedBufferEntry *framesBuf = nullptr;
    if (!findBufferRef(framesBufRef, framesBuf)) {
        // Reject unknown/undeclared buffer references (also checks unsafe paths first).
        std::vector<std::string> dummySegs;
        if (!splitAndValidateSafeRelPath(framesBufRef, dummySegs, errorOut)) {
            return fail(errorOut);
        }
        return fail("manifest.camera.framesBuffer '" + framesBufRef + "' not found in manifest.buffers.");
    }
    if (framesBuf->desc.byteLength == 0 ||
        (framesBuf->desc.byteLength % rlscene_v1::kFrameRecordBytes) != 0) {
        return fail("camera.framesBuffer byteLength must be a non-zero multiple of 256.");
    }
    if (framesBuf->desc.stride != 0 && framesBuf->desc.stride != rlscene_v1::kFrameRecordBytes) {
        return fail("camera.framesBuffer stride must be 256.");
    }

    std::vector<uint8_t> framesRaw;
    if (!readAndHashFileSlice(framesBuf->canonicalPath,
                              framesBuf->desc.offset,
                              framesBuf->desc.byteLength,
                              framesBuf->desc.sha256,
                              &framesRaw,
                              errorOut)) {
        return fail(errorOut);
    }

    const uint64_t numFrameRecords = framesBuf->desc.byteLength / rlscene_v1::kFrameRecordBytes;
    std::vector<rlscene_v1::RlFrameRecord> decodedFrames;
    decodedFrames.reserve(static_cast<size_t>(numFrameRecords));
    std::set<uint32_t> presentFrameIndices;
    for (uint64_t i = 0; i < numFrameRecords; ++i) {
        const auto rec = rlscene_v1::decodeRlFrameRecord(
            framesRaw.data() + static_cast<size_t>(i) * rlscene_v1::kFrameRecordBytes);

        if (rec.width == 0 || rec.height == 0 ||
            rec.width > rlscene_v1::kMaxTextureDim || rec.height > rlscene_v1::kMaxTextureDim) {
            return fail("Frame record " + std::to_string(i) + " has invalid width/height.");
        }
        for (int k = 0; k < 3; ++k) {
            if (!std::isfinite(rec.cameraPos[k])) {
                return fail("Frame record " + std::to_string(i) + " has non-finite cameraPos.");
            }
            if (!std::isfinite(rec.sunDirection[k])) {
                return fail("Frame record " + std::to_string(i) + " has non-finite sunDirection.");
            }
        }
        const double sunLenSq = static_cast<double>(rec.sunDirection[0]) * rec.sunDirection[0] +
                                static_cast<double>(rec.sunDirection[1]) * rec.sunDirection[1] +
                                static_cast<double>(rec.sunDirection[2]) * rec.sunDirection[2];
        if (!(sunLenSq > 1e-12)) {
            return fail("Frame record " + std::to_string(i) + " has zero-length sunDirection.");
        }
        for (int k = 0; k < 16; ++k) {
            if (!std::isfinite(rec.cameraViewMat[k])) {
                return fail("Frame record " + std::to_string(i) + " has non-finite cameraViewMat.");
            }
            if (!std::isfinite(rec.cameraProjMat[k])) {
                return fail("Frame record " + std::to_string(i) + " has non-finite cameraProjMat.");
            }
        }
        if (!std::isfinite(rec.exposure) || rec.exposure <= 0.0f || !std::isfinite(rec.rainGradient)) {
            return fail("Frame record " + std::to_string(i) + " has invalid exposure or rainGradient.");
        }
        if (i > 0 && rec.frameIndex <= decodedFrames.back().frameIndex) {
            return fail("Frame records in cameras/frames.bin must have strictly increasing frameIndex.");
        }
        presentFrameIndices.insert(rec.frameIndex);
        decodedFrames.push_back(rec);
    }

    for (uint32_t f = reportOut.manifest.frameFirst; f <= reportOut.manifest.frameLast; ++f) {
        if (presentFrameIndices.count(f) == 0) {
            return fail("Missing frame record for frameIndex " + std::to_string(f) + " in cameras/frames.bin.");
        }
    }

    // 6. Validate textures.
    std::vector<RlTextureData> loadedTextures;
    std::set<uint32_t> seenTexIds;
    if (manifest.contains("textures")) {
        if (!manifest["textures"].is_array()) {
            return fail("manifest.textures must be an array.");
        }
        for (size_t i = 0; i < manifest["textures"].size(); ++i) {
            const auto &jt = manifest["textures"][i];
            if (!jt.is_object()) {
                return fail("manifest.textures[" + std::to_string(i) + "] must be an object.");
            }
            uint32_t texId = 0;
            uint32_t texW = 0;
            uint32_t texH = 0;
            if (!jt.contains("id") || !parseJsonUint32(jt["id"], texId) ||
                !jt.contains("width") || !parseJsonUint32(jt["width"], texW) ||
                !jt.contains("height") || !parseJsonUint32(jt["height"], texH)) {
                return fail("manifest.textures[" + std::to_string(i) + "] missing integer id/width/height.");
            }
            if (texW == 0 || texH == 0 ||
                texW > rlscene_v1::kMaxTextureDim || texH > rlscene_v1::kMaxTextureDim) {
                return fail("Texture " + std::to_string(texId) + " has out-of-range dimensions.");
            }
            if (!seenTexIds.insert(texId).second) {
                return fail("Duplicate texture id: " + std::to_string(texId));
            }
            const uint64_t expectedTexBytes = static_cast<uint64_t>(texW) * static_cast<uint64_t>(texH) * 4ull;
            if (expectedTexBytes > rlscene_v1::kMaxSingleBufferBytes) {
                return fail("Texture " + std::to_string(texId) + " exceeds kMaxSingleBufferBytes.");
            }

            RlTextureData tex{};
            tex.id = texId;
            tex.width = texW;
            tex.height = texH;
            tex.name = (jt.contains("name") && jt["name"].is_string())
                           ? jt["name"].get<std::string>()
                           : ("tex_" + std::to_string(texId));
            tex.format = (jt.contains("format") && jt["format"].is_string())
                             ? jt["format"].get<std::string>()
                             : "rgba8_srgb";

            const VerifiedBufferEntry *texBuf = nullptr;
            if (jt.contains("buffer") && jt["buffer"].is_string()) {
                const std::string ref = jt["buffer"].get<std::string>();
                if (!findBufferRef(ref, texBuf)) {
                    return fail("Texture " + std::to_string(texId) + " references unknown buffer '" + ref + "'.");
                }
            } else if (jt.contains("path") && jt["path"].is_string()) {
                const std::string ref = jt["path"].get<std::string>();
                findBufferRef(ref, texBuf);
            }

            if (texBuf != nullptr) {
                if (texBuf->desc.byteLength != expectedTexBytes) {
                    return fail("Texture " + std::to_string(texId) + " byteLength mismatch: expected " +
                                std::to_string(expectedTexBytes) + ", got " + std::to_string(texBuf->desc.byteLength));
                }
                tex.path = texBuf->desc.path;
                tex.sha256 = texBuf->desc.sha256;
                if (retainPayloads) {
                    if (!readAndHashFileSlice(texBuf->canonicalPath,
                                              texBuf->desc.offset,
                                              texBuf->desc.byteLength,
                                              texBuf->desc.sha256,
                                              &tex.rgba8,
                                              errorOut)) {
                        return fail(errorOut);
                    }
                }
            } else if (jt.contains("path") && jt["path"].is_string()) {
                const std::string relTexPath = jt["path"].get<std::string>();
                if (!jt.contains("sha256") || !jt["sha256"].is_string()) {
                    return fail("Texture " + std::to_string(texId) + " missing sha256.");
                }
                if (!normalizeSha256Hex(jt["sha256"].get<std::string>(), tex.sha256)) {
                    return fail("Texture " + std::to_string(texId) + " has invalid sha256.");
                }
                if (jt.contains("byteLength")) {
                    uint64_t declaredBytes = 0;
                    if (!parseJsonUint64(jt["byteLength"], declaredBytes) || declaredBytes != expectedTexBytes) {
                        return fail("Texture " + std::to_string(texId) + " byteLength mismatch.");
                    }
                }
                fs::path texCanon;
                if (!resolveSafeSceneFile(canonicalRoot, relTexPath, texCanon, errorOut)) {
                    return fail(errorOut);
                }
                if (verifiedFilesSet.insert(texCanon.string()).second) {
                    if (!addSceneBytesChecked(totalSceneBytes, expectedTexBytes, errorOut)) {
                        return fail(errorOut);
                    }
                }
                if (!readAndHashFileSlice(texCanon,
                                          0,
                                          expectedTexBytes,
                                          tex.sha256,
                                          retainPayloads ? &tex.rgba8 : nullptr,
                                          errorOut)) {
                    return fail(errorOut);
                }
                tex.path = relTexPath;
            } else {
                return fail("Texture " + std::to_string(texId) + " must specify 'buffer' or 'path'.");
            }

            if (retainPayloads) {
                loadedTextures.push_back(std::move(tex));
            }
        }
    }

    // 7. Validate initial sections.
    std::vector<RlSectionData> loadedSections;
    std::set<std::string> seenSectionIds;
    uint64_t totalInitialVerts = 0;
    uint64_t totalInitialTris = 0;
    if (manifest.contains("sections")) {
        if (!manifest["sections"].is_array()) {
            return fail("manifest.sections must be an array.");
        }
        for (size_t i = 0; i < manifest["sections"].size(); ++i) {
            const auto &js = manifest["sections"][i];
            if (!js.is_object()) {
                return fail("manifest.sections[" + std::to_string(i) + "] must be an object.");
            }
            if (!js.contains("id") || !js["id"].is_string() || js["id"].get<std::string>().empty()) {
                return fail("manifest.sections[" + std::to_string(i) + "] missing non-empty string 'id'.");
            }
            const std::string secId = js["id"].get<std::string>();
            if (!seenSectionIds.insert(secId).second) {
                return fail("Duplicate section id in manifest.sections: '" + secId + "'");
            }
            if (!js.contains("vertexBuffer") || !js["vertexBuffer"].is_string() ||
                !js.contains("indexBuffer") || !js["indexBuffer"].is_string()) {
                return fail("Section '" + secId + "' missing string vertexBuffer/indexBuffer.");
            }

            RlSectionData sec{};
            sec.id = secId;
            sec.vertexBufferId = js["vertexBuffer"].get<std::string>();
            sec.indexBufferId = js["indexBuffer"].get<std::string>();
            if (js.contains("originBlocks") && !parseVec3Double(js["originBlocks"], sec.originBlocks)) {
                return fail("Section '" + secId + "' originBlocks must be 3 finite numbers.");
            }
            if (js.contains("revision") && !parseJsonUint32(js["revision"], sec.revision)) {
                return fail("Section '" + secId + "' invalid revision.");
            }
            if (js.contains("alphaMode") && !parseJsonUint32(js["alphaMode"], sec.alphaMode)) {
                return fail("Section '" + secId + "' invalid alphaMode.");
            }

            const VerifiedBufferEntry *vbuf = nullptr;
            const VerifiedBufferEntry *ibuf = nullptr;
            if (!findBufferRef(sec.vertexBufferId, vbuf)) {
                return fail("Section '" + secId + "' unknown vertexBuffer '" + sec.vertexBufferId + "'.");
            }
            if (!findBufferRef(sec.indexBufferId, ibuf)) {
                return fail("Section '" + secId + "' unknown indexBuffer '" + sec.indexBufferId + "'.");
            }

            bool hasVCount = false, hasICount = false;
            uint64_t expectedVCount = 0, expectedICount = 0;
            if (js.contains("vertexCount")) {
                hasVCount = true;
                if (!parseJsonUint64(js["vertexCount"], expectedVCount)) {
                    return fail("Section '" + secId + "' invalid vertexCount.");
                }
            }
            if (js.contains("indexCount")) {
                hasICount = true;
                if (!parseJsonUint64(js["indexCount"], expectedICount)) {
                    return fail("Section '" + secId + "' invalid indexCount.");
                }
            }

            uint64_t vCount = 0, triCount = 0;
            if (!decodeAndValidateSectionGeometry(*vbuf,
                                                  *ibuf,
                                                  secId,
                                                  hasVCount,
                                                  expectedVCount,
                                                  hasICount,
                                                  expectedICount,
                                                  retainPayloads ? &sec.vertices : nullptr,
                                                  retainPayloads ? &sec.indices : nullptr,
                                                  vCount,
                                                  triCount,
                                                  errorOut)) {
                return fail(errorOut);
            }
            totalInitialVerts += vCount;
            totalInitialTris += triCount;
            if (retainPayloads) {
                loadedSections.push_back(std::move(sec));
            }
        }
    }

    // 7b. Validate optional initial pure-numeric local lights (backward compatible when omitted).
    std::vector<RlLocalLight> loadedLights;
    std::set<uint64_t> seenLightIds;
    if (manifest.contains("lights")) {
        if (!manifest["lights"].is_array()) {
            return fail("manifest.lights must be an array.");
        }
        for (size_t i = 0; i < manifest["lights"].size(); ++i) {
            RlLocalLight light{};
            if (!parseRlLocalLightJson(manifest["lights"][i], light, errorOut, false)) {
                return fail("manifest.lights[" + std::to_string(i) + "]: " + errorOut);
            }
            if (!seenLightIds.insert(light.id).second) {
                return fail("Duplicate light id in manifest.lights: " + std::to_string(light.id));
            }
            if (retainPayloads) {
                loadedLights.push_back(light);
            }
        }
    }

    // 8. Validate events.jsonl (if declared or present by default).
    std::string eventsRelPath;
    bool eventsRequired = false;
    if (manifest.contains("events")) {
        if (!manifest["events"].is_string()) {
            return fail("manifest.events must be a relative path string.");
        }
        eventsRelPath = manifest["events"].get<std::string>();
        eventsRequired = !eventsRelPath.empty();
    } else if (fs::exists(canonicalRoot / "events.jsonl", ec)) {
        eventsRelPath = "events.jsonl";
        eventsRequired = true;
    }

    std::vector<RlEvent> loadedEvents;
    uint32_t eventCount = 0;
    if (eventsRequired) {
        fs::path eventsCanon;
        if (!resolveSafeSceneFile(canonicalRoot, eventsRelPath, eventsCanon, errorOut)) {
            return fail(errorOut);
        }
        std::ifstream efs(eventsCanon, std::ios::binary);
        if (!efs.is_open()) {
            return fail("Failed to open events file: '" + eventsRelPath + "'");
        }

        bool hasPrev = false;
        uint32_t prevFrame = 0;
        uint32_t prevSeq = 0;
        std::string line;
        size_t lineNum = 0;
        while (std::getline(efs, line)) {
            ++lineNum;
            const auto firstNonWs = line.find_first_not_of(" \t\r\n");
            if (firstNonWs == std::string::npos) continue;

            nlohmann::json je;
            try {
                je = nlohmann::json::parse(line);
            } catch (const std::exception &e) {
                return fail("Invalid JSON at " + eventsRelPath + ":" + std::to_string(lineNum) + ": " + e.what());
            }
            if (!je.is_object()) {
                return fail("Event at " + eventsRelPath + ":" + std::to_string(lineNum) + " must be a JSON object.");
            }

            RlEvent ev{};
            if (!je.contains("frame") || !parseJsonUint32(je["frame"], ev.frame) ||
                !je.contains("seq") || !parseJsonUint32(je["seq"], ev.seq) ||
                !je.contains("op") || !je["op"].is_string()) {
                return fail("Event at " + eventsRelPath + ":" + std::to_string(lineNum) +
                            " missing required frame/seq/op.");
            }

            if (hasPrev && (ev.frame < prevFrame || (ev.frame == prevFrame && ev.seq <= prevSeq))) {
                return fail("Non-monotonic or duplicate (frame, seq) at " + eventsRelPath + ":" +
                            std::to_string(lineNum) + " (prev=(" + std::to_string(prevFrame) + "," +
                            std::to_string(prevSeq) + "), curr=(" + std::to_string(ev.frame) + "," +
                            std::to_string(ev.seq) + ")).");
            }
            hasPrev = true;
            prevFrame = ev.frame;
            prevSeq = ev.seq;

            ev.op = je["op"].get<std::string>();
            if (ev.op == "section.patch") {
                if (je.contains("id") && je["id"].is_string()) {
                    ev.sectionId = je["id"].get<std::string>();
                } else if (je.contains("sectionId") && je["sectionId"].is_string()) {
                    ev.sectionId = je["sectionId"].get<std::string>();
                }
                if (ev.sectionId.empty()) {
                    return fail("section.patch missing non-empty 'id' at line " + std::to_string(lineNum));
                }
                if (je.contains("originBlocks")) {
                    if (!parseVec3Double(je["originBlocks"], ev.originBlocks)) {
                        return fail("section.patch invalid originBlocks at line " + std::to_string(lineNum));
                    }
                    ev.hasOriginBlocks = true;
                }
                if (je.contains("revision") && !parseJsonUint32(je["revision"], ev.revision)) {
                    return fail("section.patch invalid revision at line " + std::to_string(lineNum));
                }
                if (je.contains("alphaMode") && !parseJsonUint32(je["alphaMode"], ev.alphaMode)) {
                    return fail("section.patch invalid alphaMode at line " + std::to_string(lineNum));
                }
                if (!je.contains("vertexBuffer") || !je["vertexBuffer"].is_string() ||
                    !je.contains("indexBuffer") || !je["indexBuffer"].is_string()) {
                    return fail("section.patch missing vertexBuffer/indexBuffer at line " + std::to_string(lineNum));
                }
                ev.vertexBufferId = je["vertexBuffer"].get<std::string>();
                ev.indexBufferId = je["indexBuffer"].get<std::string>();

                const VerifiedBufferEntry *vbuf = nullptr;
                const VerifiedBufferEntry *ibuf = nullptr;
                if (!findBufferRef(ev.vertexBufferId, vbuf)) {
                    return fail("section.patch unknown vertexBuffer '" + ev.vertexBufferId + "' at line " +
                                std::to_string(lineNum));
                }
                if (!findBufferRef(ev.indexBufferId, ibuf)) {
                    return fail("section.patch unknown indexBuffer '" + ev.indexBufferId + "' at line " +
                                std::to_string(lineNum));
                }

                bool hasPatchVCount = false, hasPatchICount = false;
                uint64_t expectedPatchVCount = 0, expectedPatchICount = 0;
                if (je.contains("vertexCount")) {
                    hasPatchVCount = true;
                    if (!parseJsonUint64(je["vertexCount"], expectedPatchVCount)) {
                        return fail("section.patch invalid vertexCount at line " + std::to_string(lineNum));
                    }
                }
                if (je.contains("indexCount")) {
                    hasPatchICount = true;
                    if (!parseJsonUint64(je["indexCount"], expectedPatchICount)) {
                        return fail("section.patch invalid indexCount at line " + std::to_string(lineNum));
                    }
                }

                uint64_t vCount = 0, triCount = 0;
                if (!decodeAndValidateSectionGeometry(*vbuf,
                                                      *ibuf,
                                                      ev.sectionId + "@f" + std::to_string(ev.frame),
                                                      hasPatchVCount,
                                                      expectedPatchVCount,
                                                      hasPatchICount,
                                                      expectedPatchICount,
                                                      retainPayloads ? &ev.vertices : nullptr,
                                                      retainPayloads ? &ev.indices : nullptr,
                                                      vCount,
                                                      triCount,
                                                      errorOut)) {
                    return fail(errorOut);
                }
            } else if (ev.op == "section.remove") {
                if (je.contains("id") && je["id"].is_string()) {
                    ev.sectionId = je["id"].get<std::string>();
                } else if (je.contains("sectionId") && je["sectionId"].is_string()) {
                    ev.sectionId = je["sectionId"].get<std::string>();
                }
                if (ev.sectionId.empty()) {
                    return fail("section.remove missing non-empty 'id' at line " + std::to_string(lineNum));
                }
            } else if (ev.op == "weather.set") {
                if (je.contains("rain")) {
                    if (!je["rain"].is_number() || !std::isfinite(je["rain"].get<float>())) {
                        return fail("weather.set invalid rain at line " + std::to_string(lineNum));
                    }
                    ev.hasRain = true;
                    ev.rain = std::clamp(je["rain"].get<float>(), 0.0f, 1.0f);
                } else if (je.contains("rainGradient")) {
                    if (!je["rainGradient"].is_number() || !std::isfinite(je["rainGradient"].get<float>())) {
                        return fail("weather.set invalid rainGradient at line " + std::to_string(lineNum));
                    }
                    ev.hasRain = true;
                    ev.rain = std::clamp(je["rainGradient"].get<float>(), 0.0f, 1.0f);
                }
                if (je.contains("sunEnabled")) {
                    if (!je["sunEnabled"].is_boolean()) {
                        return fail("weather.set invalid sunEnabled at line " + std::to_string(lineNum));
                    }
                    ev.hasSunEnabled = true;
                    ev.sunEnabled = je["sunEnabled"].get<bool>();
                }
                if (je.contains("sunDirection")) {
                    if (!parseVec3Float(je["sunDirection"], ev.sunDirection)) {
                        return fail("weather.set invalid sunDirection at line " + std::to_string(lineNum));
                    }
                    const double lenSq = static_cast<double>(ev.sunDirection[0]) * ev.sunDirection[0] +
                                         static_cast<double>(ev.sunDirection[1]) * ev.sunDirection[1] +
                                         static_cast<double>(ev.sunDirection[2]) * ev.sunDirection[2];
                    if (!(lenSq > 1e-12)) {
                        return fail("weather.set zero-length sunDirection at line " + std::to_string(lineNum));
                    }
                    ev.hasSunDirection = true;
                }
                if (je.contains("skyType")) {
                    if (!parseJsonUint32(je["skyType"], ev.skyType)) {
                        return fail("weather.set invalid skyType at line " + std::to_string(lineNum));
                    }
                    ev.hasSkyType = true;
                }
            } else if (ev.op == "light.upsert") {
                if (!parseRlLocalLightJson(je, ev.light, errorOut, true)) {
                    return fail("light.upsert invalid at " + eventsRelPath + ":" + std::to_string(lineNum) + ": " + errorOut);
                }
                ev.hasLight = true;
                ev.lightId = ev.light.id;
            } else if (ev.op == "light.remove") {
                for (auto it = je.begin(); it != je.end(); ++it) {
                    const std::string &k = it.key();
                    if (k != "frame" && k != "seq" && k != "op" && k != "id") {
                        return fail("light.remove unexpected key '" + k + "' at " + eventsRelPath + ":" + std::to_string(lineNum));
                    }
                }
                if (!je.contains("id") || !parseJsonUint64(je["id"], ev.lightId) || ev.lightId == 0ull) {
                    return fail("light.remove requires non-zero uint64 'id' at " + eventsRelPath + ":" + std::to_string(lineNum));
                }
            } else {
                return fail("Unsupported event op '" + ev.op + "' at " + eventsRelPath + ":" + std::to_string(lineNum));
            }

            ++eventCount;
            if (retainPayloads) {
                loadedEvents.push_back(std::move(ev));
            }
        }
    }

    reportOut.valid = true;
    reportOut.exitCode = ExitCode::Ok;
    reportOut.bufferCount = static_cast<uint32_t>(verifiedBuffers.size());
    reportOut.textureCount = static_cast<uint32_t>(seenTexIds.size());
    reportOut.initialSectionCount = static_cast<uint32_t>(seenSectionIds.size());
    reportOut.initialLightCount = static_cast<uint32_t>(seenLightIds.size());
    reportOut.frameCount = static_cast<uint32_t>(decodedFrames.size());
    reportOut.eventCount = eventCount;
    reportOut.totalVerifiedBytes = totalSceneBytes;
    reportOut.totalInitialVertices = totalInitialVerts;
    reportOut.totalInitialTriangles = totalInitialTris;
    reportOut.errorMessage.clear();

    if (retainPayloads && sceneOut != nullptr) {
        sceneOut->sceneDir = canonicalRoot.string();
        sceneOut->manifest = reportOut.manifest;
        sceneOut->buffers.clear();
        sceneOut->buffers.reserve(verifiedBuffers.size());
        for (const auto &vb : verifiedBuffers) {
            sceneOut->buffers.push_back(vb.desc);
        }
        sceneOut->textures = std::move(loadedTextures);
        sceneOut->initialSections = std::move(loadedSections);
        sceneOut->initialLights = std::move(loadedLights);
        sceneOut->frames = std::move(decodedFrames);
        sceneOut->events = std::move(loadedEvents);
        sceneOut->totalBytes = totalSceneBytes;
    }

    errorOut.clear();
    return true;
}

uint32_t packColorRgba8(float r, float g, float b, float a = 1.0f) {
    auto toByte = [](float v) -> uint32_t {
        const float c = std::clamp(v, 0.0f, 1.0f);
        return static_cast<uint32_t>(std::lround(c * 255.0f)) & 0xFFu;
    };
    return toByte(r) | (toByte(g) << 8u) | (toByte(b) << 16u) | (toByte(a) << 24u);
}

void appendRlBox(std::vector<rlscene_v1::RlSceneVertex> &verts,
                 std::vector<uint32_t> &indices,
                 glm::vec3 pMin,
                 glm::vec3 pMax,
                 uint32_t colorRgba8,
                 uint32_t textureId,
                 uint32_t materialId,
                 uint32_t packedFlags,
                 float roughness,
                 float emission = 0.0f,
                 float uvScale = 1.0f) {
    auto addFace = [&](glm::vec3 p0, glm::vec3 p1, glm::vec3 p2, glm::vec3 p3,
                       glm::vec3 n, float uSpan, float vSpan) {
        const uint32_t base = static_cast<uint32_t>(verts.size());
        const glm::vec3 pts[4] = {p0, p1, p2, p3};
        const glm::vec2 uvs[4] = {
            {0.0f, vSpan},
            {uSpan, vSpan},
            {uSpan, 0.0f},
            {0.0f, 0.0f},
        };
        for (int i = 0; i < 4; ++i) {
            rlscene_v1::RlSceneVertex v{};
            v.pos[0] = pts[i].x;
            v.pos[1] = pts[i].y;
            v.pos[2] = pts[i].z;
            v.normal[0] = n.x;
            v.normal[1] = n.y;
            v.normal[2] = n.z;
            v.uv[0] = uvs[i].x * uvScale;
            v.uv[1] = uvs[i].y * uvScale;
            v.colorRgba8 = colorRgba8;
            v.textureId = textureId;
            v.materialId = materialId;
            v.packedFlags = packedFlags;
            v.roughness = roughness;
            v.emission = emission;
            v.lightUvPacked = (emission > 0.0f) ? 0x000F000Fu : 0x000F0000u;
            verts.push_back(v);
        }
        indices.push_back(base + 0u);
        indices.push_back(base + 1u);
        indices.push_back(base + 2u);
        indices.push_back(base + 0u);
        indices.push_back(base + 2u);
        indices.push_back(base + 3u);
    };

    const float x0 = pMin.x, y0 = pMin.y, z0 = pMin.z;
    const float x1 = pMax.x, y1 = pMax.y, z1 = pMax.z;
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float dz = z1 - z0;

    // Outward CCW winding in right-handed +Y-up world space.
    addFace({x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, {0.0f, 0.0f, 1.0f}, dx, dy);
    addFace({x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {0.0f, 0.0f, -1.0f}, dx, dy);
    addFace({x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {1.0f, 0.0f, 0.0f}, dz, dy);
    addFace({x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1.0f, 0.0f, 0.0f}, dz, dy);
    addFace({x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, {0.0f, 1.0f, 0.0f}, dx, dz);
    addFace({x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0.0f, -1.0f, 0.0f}, dx, dz);
}

bool writeBytesAndHash(const fs::path &path,
                       const std::vector<uint8_t> &bytes,
                       std::string &shaOut,
                       std::string &errorOut) {
    std::error_code ec;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            errorOut = "Failed to create directory for '" + path.string() + "': " + ec.message();
            return false;
        }
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        errorOut = "Failed to open file for writing: '" + path.string() + "'";
        return false;
    }
    if (!bytes.empty()) {
        ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    if (!ofs.good()) {
        errorOut = "Write error for file: '" + path.string() + "'";
        return false;
    }
    shaOut = rlscene_v1::InlineSha256::hashBytesHex(bytes.data(), bytes.size());
    return true;
}

std::vector<uint8_t> encodeVertices(const std::vector<rlscene_v1::RlSceneVertex> &verts) {
    std::vector<uint8_t> out(verts.size() * rlscene_v1::kVertexStrideBytes);
    for (size_t i = 0; i < verts.size(); ++i) {
        rlscene_v1::encodeRlSceneVertex(verts[i], out.data() + i * rlscene_v1::kVertexStrideBytes);
    }
    return out;
}

std::vector<uint8_t> encodeIndices(const std::vector<uint32_t> &indices) {
    std::vector<uint8_t> out(indices.size() * 4u);
    for (size_t i = 0; i < indices.size(); ++i) {
        rlscene_v1::detail::writeU32LE(out.data() + i * 4u, indices[i]);
    }
    return out;
}

std::vector<uint8_t> makeStoneCheckerTexture(uint32_t dim) {
    std::vector<uint8_t> rgba(static_cast<size_t>(dim) * dim * 4u, 255u);
    for (uint32_t y = 0; y < dim; ++y) {
        for (uint32_t x = 0; x < dim; ++x) {
            const bool checker = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            const bool mortar = (x % 16u == 0u) || (y % 16u == 0u);
            const uint32_t hash = ((x * 73856093u) ^ (y * 19349663u)) & 15u;
            int base = checker ? 168 : 144;
            if (mortar) base = 98;
            base += static_cast<int>(hash) - 8;
            const uint8_t r = static_cast<uint8_t>(std::clamp(base - 2, 0, 255));
            const uint8_t g = static_cast<uint8_t>(std::clamp(base, 0, 255));
            const uint8_t b = static_cast<uint8_t>(std::clamp(base + 5, 0, 255));
            const size_t idx = (static_cast<size_t>(y) * dim + x) * 4u;
            rgba[idx + 0] = r;
            rgba[idx + 1] = g;
            rgba[idx + 2] = b;
            rgba[idx + 3] = 255u;
        }
    }
    return rgba;
}

std::vector<uint8_t> makeOakPlankTexture(uint32_t dim) {
    std::vector<uint8_t> rgba(static_cast<size_t>(dim) * dim * 4u, 255u);
    for (uint32_t y = 0; y < dim; ++y) {
        const uint32_t plankRow = y / 16u;
        const bool horizSeam = (y % 16u == 0u);
        const uint32_t vertSeamX = (plankRow % 2u == 0u) ? 0u : 32u;
        for (uint32_t x = 0; x < dim; ++x) {
            const bool vertSeam = (x == vertSeamX);
            const int grain = static_cast<int>((((x * 3u + plankRow * 17u) ^ (y * 5u)) & 15u)) - 8;
            int r = 186 + grain;
            int g = 142 + (grain * 3) / 4;
            int b = 88 + grain / 2;
            if (horizSeam || vertSeam) {
                r -= 46;
                g -= 38;
                b -= 26;
            }
            const size_t idx = (static_cast<size_t>(y) * dim + x) * 4u;
            rgba[idx + 0] = static_cast<uint8_t>(std::clamp(r, 0, 255));
            rgba[idx + 1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
            rgba[idx + 2] = static_cast<uint8_t>(std::clamp(b, 0, 255));
            rgba[idx + 3] = 255u;
        }
    }
    return rgba;
}

} // namespace

nlohmann::json toRlLocalLightJson(const RlLocalLight &light) {
    nlohmann::json j{
        {"id", light.id},
        {"position", {light.position[0], light.position[1], light.position[2]}},
        {"color", {light.color[0], light.color[1], light.color[2]}},
        {"range", light.range},
        {"radius", light.radius},
        {"kind", light.kind},
        {"falloff", light.falloff},
        {"flags", light.flags},
        {"priority_bias", light.priorityBias},
    };
    if (light.hasDirection) {
        j["direction"] = {light.direction[0], light.direction[1], light.direction[2]};
    }
    if (light.shape != 0.0f) {
        j["shape"] = light.shape;
    }
    return j;
}

bool parseRlLocalLightJson(const nlohmann::json &j,
                           RlLocalLight &out,
                           std::string &errorOut,
                           bool allowEventEnvelopeKeys) {
    out = RlLocalLight{};
    if (!j.is_object()) {
        errorOut = "light entry must be a JSON object.";
        return false;
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!isAllowedLocalLightKey(it.key(), allowEventEnvelopeKeys)) {
            errorOut = "unexpected/disallowed key '" + it.key() + "' in pure-numeric light record.";
            return false;
        }
    }

    if (!j.contains("id") || !parseJsonUint64(j["id"], out.id) || out.id == 0ull) {
        errorOut = "light requires non-zero uint64 'id'.";
        return false;
    }
    if (!j.contains("position") || !parseVec3Double(j["position"], out.position)) {
        errorOut = "light requires 'position' as 3 finite numbers.";
        return false;
    }
    if (!j.contains("color") || !j["color"].is_array() || j["color"].size() != 3) {
        errorOut = "light requires 'color' as 3 finite non-negative numbers.";
        return false;
    }
    for (size_t c = 0; c < 3; ++c) {
        if (!parseNonNegativeFloat(j["color"][c], out.color[c])) {
            errorOut = "light.color[" + std::to_string(c) + "] must be a finite non-negative number.";
            return false;
        }
    }
    if (!j.contains("range") || !parseNonNegativeFloat(j["range"], out.range)) {
        errorOut = "light requires finite non-negative 'range'.";
        return false;
    }
    if (!j.contains("radius") || !parseNonNegativeFloat(j["radius"], out.radius)) {
        errorOut = "light requires finite non-negative 'radius'.";
        return false;
    }
    if (j.contains("direction")) {
        if (!parseVec3Float(j["direction"], out.direction)) {
            errorOut = "light.direction must be 3 finite numbers.";
            return false;
        }
        out.hasDirection = true;
    }
    if (j.contains("shape")) {
        if (!j["shape"].is_number()) {
            errorOut = "light.shape must be a finite number.";
            return false;
        }
        const double sd = j["shape"].get<double>();
        if (!std::isfinite(sd) || !std::isfinite(static_cast<float>(sd))) {
            errorOut = "light.shape must be a finite number.";
            return false;
        }
        out.shape = static_cast<float>(sd);
    }
    if (j.contains("kind")) {
        if (!parseJsonUint32(j["kind"], out.kind) || out.kind > rlscene_v1::kLightKindMax) {
            errorOut = "light.kind must be an integer in [0, 6].";
            return false;
        }
    }
    if (j.contains("falloff")) {
        if (!parseJsonUint32(j["falloff"], out.falloff) || out.falloff > rlscene_v1::kLightFalloffMax) {
            errorOut = "light.falloff must be an integer in [0, 3].";
            return false;
        }
    }
    if (j.contains("flags")) {
        if (!parseJsonUint32(j["flags"], out.flags) || (out.flags & ~rlscene_v1::kLightFlagsAllowedMask) != 0u) {
            errorOut = "light.flags must only use bits 4..7 (0xF0 mask).";
            return false;
        }
    }
    if (j.contains("priority_bias")) {
        if (!parseNonNegativeFloat(j["priority_bias"], out.priorityBias)) {
            errorOut = "light.priority_bias must be a finite non-negative number.";
            return false;
        }
    }
    errorOut.clear();
    return true;
}

bool validateRlScene(const std::string &sceneDir,
                     RlValidationReport &reportOut,
                     std::string &errorOut) {
    return loadOrValidateRlSceneImpl(sceneDir, false, reportOut, nullptr, errorOut);
}

bool loadRlScene(const std::string &sceneDir,
                 RlScene &sceneOut,
                 std::string &errorOut) {
    sceneOut = RlScene{};
    RlValidationReport report{};
    return loadOrValidateRlSceneImpl(sceneDir, true, report, &sceneOut, errorOut);
}

bool generateProceduralRlSceneFixture(const std::string &outDir,
                                      uint32_t numFrames,
                                      std::string &errorOut) {
    if (outDir.empty() || numFrames == 0 || numFrames > 100000u) {
        errorOut = "Invalid fixture parameters (outDir empty or numFrames out of [1, 100000]).";
        return false;
    }

    const fs::path root(outDir);
    std::error_code ec;
    fs::create_directories(root / "cameras", ec);
    fs::create_directories(root / "meshes", ec);
    fs::create_directories(root / "textures", ec);
    if (ec) {
        errorOut = "Failed to create fixture directories: " + ec.message();
        return false;
    }

    constexpr uint32_t kWidth = 1280u;
    constexpr uint32_t kHeight = 720u;
    constexpr uint32_t kTexDim = 64u;
    constexpr double kWorldOriginX = 10000.0;
    constexpr double kWorldOriginY = 64.0;
    constexpr double kWorldOriginZ = -10000.0;

    // 1. Write 2 deterministic RGBA8 textures.
    const std::vector<uint8_t> stoneTex = makeStoneCheckerTexture(kTexDim);
    const std::vector<uint8_t> oakTex = makeOakPlankTexture(kTexDim);
    std::string stoneSha, oakSha;
    if (!writeBytesAndHash(root / "textures" / "stone_checker.rgba8", stoneTex, stoneSha, errorOut) ||
        !writeBytesAndHash(root / "textures" / "oak_plank.rgba8", oakTex, oakSha, errorOut)) {
        return false;
    }

    // 2. Build section 0: textured room + reference blocks + emissive lantern.
    std::vector<rlscene_v1::RlSceneVertex> roomVerts;
    std::vector<uint32_t> roomIndices;
    const uint32_t kTexTintFlags = rlscene_v1::kVertexFlagUseTexture | rlscene_v1::kVertexFlagUseColorLayer;
    const uint32_t kColorOnlyFlags = rlscene_v1::kVertexFlagUseColorLayer;

    // Floor (stone checker texture)
    appendRlBox(roomVerts, roomIndices,
                {-6.0f, -0.5f, -5.0f}, {6.0f, 0.0f, 6.0f},
                packColorRgba8(0.88f, 0.90f, 0.94f), 0u, 1u, kTexTintFlags, 0.86f, 0.0f, 0.5f);
    // Back wall (oak plank texture)
    appendRlBox(roomVerts, roomIndices,
                {-6.0f, 0.0f, -4.0f}, {6.0f, 4.0f, -3.5f},
                packColorRgba8(1.0f, 0.98f, 0.95f), 1u, 2u, kTexTintFlags, 0.74f, 0.0f, 0.5f);
    // Left wall (light limestone tint on stone texture)
    appendRlBox(roomVerts, roomIndices,
                {-6.0f, 0.0f, -3.5f}, {-5.5f, 4.0f, 4.0f},
                packColorRgba8(0.95f, 0.92f, 0.86f), 0u, 3u, kTexTintFlags, 0.82f, 0.0f, 0.5f);
    // Terracotta reference block
    appendRlBox(roomVerts, roomIndices,
                {-2.4f, 0.0f, -1.6f}, {-1.4f, 1.0f, -0.6f},
                packColorRgba8(0.64f, 0.27f, 0.20f), rlscene_v1::kInvalidTextureId, 4u, kColorOnlyFlags, 0.78f);
    // Emissive lantern block on top of terracotta cube
    appendRlBox(roomVerts, roomIndices,
                {-2.15f, 1.0f, -1.35f}, {-1.65f, 1.5f, -0.85f},
                packColorRgba8(1.0f, 0.78f, 0.36f), rlscene_v1::kInvalidTextureId, 7u,
                kColorOnlyFlags | rlscene_v1::kVertexFlagEmissive, 0.35f, 2.5f);
    // In-view sandstone divider wall
    appendRlBox(roomVerts, roomIndices,
                {0.9f, 0.0f, -1.8f}, {1.4f, 2.8f, 1.2f},
                packColorRgba8(0.95f, 0.86f, 0.65f), 0u, 5u, kTexTintFlags, 0.80f, 0.0f, 0.5f);

    // 3. Build section 1: off-camera sun-occluding basalt pillar at originBlocks = [10000, 64, -9992].
    // Local z in [-0.1, 1.5] -> world z in [-9992.1, -9990.5], strictly behind camera z in [-9992.85, -9992.5].
    std::vector<rlscene_v1::RlSceneVertex> pillarVerts;
    std::vector<uint32_t> pillarIndices;
    appendRlBox(pillarVerts, pillarIndices,
                {3.6f, 0.0f, -0.1f}, {5.8f, 9.5f, 1.5f},
                packColorRgba8(0.22f, 0.24f, 0.28f), rlscene_v1::kInvalidTextureId, 6u, kColorOnlyFlags, 0.88f);

    const std::vector<uint8_t> roomVBytes = encodeVertices(roomVerts);
    const std::vector<uint8_t> roomIBytes = encodeIndices(roomIndices);
    const std::vector<uint8_t> pillarVBytes = encodeVertices(pillarVerts);
    const std::vector<uint8_t> pillarIBytes = encodeIndices(pillarIndices);

    std::string roomVSha, roomISha, pillarR0VSha, pillarR0ISha, pillarR1VSha, pillarR1ISha;
    if (!writeBytesAndHash(root / "meshes" / "sec_room_r0.vbuf", roomVBytes, roomVSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_room_r0.ibuf", roomIBytes, roomISha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_pillar_r0.vbuf", pillarVBytes, pillarR0VSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_pillar_r0.ibuf", pillarIBytes, pillarR0ISha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_pillar_r1.vbuf", pillarVBytes, pillarR1VSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_pillar_r1.ibuf", pillarIBytes, pillarR1ISha, errorOut)) {
        return false;
    }

    // 4. Build smooth camera trajectory across frames 0..(numFrames - 1).
    std::vector<uint8_t> framesBytes(static_cast<size_t>(numFrames) * rlscene_v1::kFrameRecordBytes);
    const glm::vec3 sunDir = sunDirectionFromAngles(38.0f, 34.0f);
    const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    glm::mat4 projMat = glm::perspectiveRH_ZO(glm::radians(58.0f), aspect, 0.1f, 200.0f);
    projMat[1][1] *= -1.0f; // Vulkan top-left Y-down

    constexpr double kPi = 3.14159265358979323846;
    for (uint32_t f = 0; f < numFrames; ++f) {
        const double t = (numFrames > 1u) ? (static_cast<double>(f) / static_cast<double>(numFrames - 1u)) : 0.0;
        const double eyeLocalX = 0.85 * std::sin(2.0 * kPi * t);
        const double eyeLocalY = 2.2 + 0.12 * std::cos(2.0 * kPi * t);
        const double eyeLocalZ = 7.5 - 0.30 * std::sin(kPi * t);

        const glm::vec3 eyeLocal(static_cast<float>(eyeLocalX),
                                 static_cast<float>(eyeLocalY),
                                 static_cast<float>(eyeLocalZ));
        const glm::vec3 targetLocal(0.0f, 1.3f, 0.0f);
        // Camera-relative rotation matrix (camera at local origin looking toward target - eye).
        const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), targetLocal - eyeLocal, glm::vec3(0.0f, 1.0f, 0.0f));

        rlscene_v1::RlFrameRecord rec{};
        rec.frameIndex = f;
        rec.seed = 7341u + f;
        rec.width = kWidth;
        rec.height = kHeight;
        rec.cameraPos[0] = kWorldOriginX + eyeLocalX;
        rec.cameraPos[1] = kWorldOriginY + eyeLocalY;
        rec.cameraPos[2] = kWorldOriginZ + eyeLocalZ;
        std::memcpy(rec.cameraViewMat, &viewMat[0][0], 16u * sizeof(float));
        std::memcpy(rec.cameraProjMat, &projMat[0][0], 16u * sizeof(float));
        rec.gameTime = static_cast<float>(f) / 60.0f;
        rec.rainGradient = 0.0f;
        rec.sunDirection[0] = sunDir.x;
        rec.sunDirection[1] = sunDir.y;
        rec.sunDirection[2] = sunDir.z;
        rec.skyType = 0u;
        rec.exposure = 1.0f;
        rec.fogColor[0] = 0.58f;
        rec.fogColor[1] = 0.72f;
        rec.fogColor[2] = 0.90f;
        rec.fogColor[3] = 1.0f;
        rec.fogStart = 64.0f;
        rec.fogEnd = 256.0f;
        rec.flags = rlscene_v1::kFrameFlagSunEnabled;

        rlscene_v1::encodeRlFrameRecord(rec, framesBytes.data() + static_cast<size_t>(f) * rlscene_v1::kFrameRecordBytes);
    }

    std::string framesSha;
    if (!writeBytesAndHash(root / "cameras" / "frames.bin", framesBytes, framesSha, errorOut)) {
        return false;
    }

    // 5. Write events.jsonl: remove pillar at frame 60, patch it back at frame 120 (scaled for short fixtures).
    std::ostringstream evStream;
    if (numFrames >= 121u) {
        evStream << nlohmann::json{
                        {"frame", 60u},
                        {"seq", 0u},
                        {"op", "section.remove"},
                        {"id", "sec_pillar"},
                    }
                        .dump()
                 << "\n";
        evStream << nlohmann::json{
                        {"frame", 120u},
                        {"seq", 0u},
                        {"op", "section.patch"},
                        {"id", "sec_pillar"},
                        {"originBlocks", {10000, 64, -9992}},
                        {"vertexBuffer", "sec_pillar_r1_vbuf"},
                        {"indexBuffer", "sec_pillar_r1_ibuf"},
                        {"revision", 1u},
                        {"alphaMode", rlscene_v1::kAlphaModeOpaque},
                    }
                        .dump()
                 << "\n";
    } else if (numFrames >= 3u) {
        const uint32_t fRemove = numFrames / 3u;
        const uint32_t fPatch = std::max(fRemove + 1u, (2u * numFrames) / 3u);
        evStream << nlohmann::json{
                        {"frame", fRemove},
                        {"seq", 0u},
                        {"op", "section.remove"},
                        {"id", "sec_pillar"},
                    }
                        .dump()
                 << "\n";
        if (fPatch < numFrames) {
            evStream << nlohmann::json{
                            {"frame", fPatch},
                            {"seq", 0u},
                            {"op", "section.patch"},
                            {"id", "sec_pillar"},
                            {"originBlocks", {10000, 64, -9992}},
                            {"vertexBuffer", "sec_pillar_r1_vbuf"},
                            {"indexBuffer", "sec_pillar_r1_ibuf"},
                            {"revision", 1u},
                            {"alphaMode", rlscene_v1::kAlphaModeOpaque},
                        }
                            .dump()
                     << "\n";
        }
    }

    {
        std::ofstream efs(root / "events.jsonl", std::ios::binary | std::ios::trunc);
        if (!efs.is_open()) {
            errorOut = "Failed to open events.jsonl for writing.";
            return false;
        }
        const std::string evText = evStream.str();
        efs.write(evText.data(), static_cast<std::streamsize>(evText.size()));
        if (!efs.good()) {
            errorOut = "Failed while writing events.jsonl.";
            return false;
        }
    }

    // 6. Write manifest.json.
    auto makeBufJson = [](const std::string &id,
                          const std::string &path,
                          const std::string &kind,
                          const std::string &format,
                          uint64_t stride,
                          uint64_t count,
                          uint64_t byteLength,
                          const std::string &sha) {
        return nlohmann::json{
            {"id", id},
            {"path", path},
            {"kind", kind},
            {"format", format},
            {"endian", "little"},
            {"offset", 0u},
            {"stride", stride},
            {"count", count},
            {"byteLength", byteLength},
            {"sha256", sha},
        };
    };

    nlohmann::json manifest{
        {"schema", rlscene_v1::kSchema},
        {"majorVersion", rlscene_v1::kMajorVersion},
        {"id", rlscene_v1::sanitizeSceneId("procedural-room-" + std::to_string(numFrames) + "f")},
        {"source", {
            {"kind", "procedural"},
            {"generator", "renderlab_m1c_fixture"},
            {"revision", 1u},
        }},
        {"units", {
            {"blockMeters", 1.0},
            {"up", "+Y"},
            {"uvOrigin", "top-left"},
        }},
        {"worldOriginBlocks", {10000, 64, -10000}},
        {"frame", {
            {"dt", 1.0 / 60.0},
            {"seed", 7341u},
            {"first", 0u},
            {"last", numFrames - 1u},
        }},
        {"camera", {
            {"framesBuffer", "cameras_frames"},
        }},
        {"weather", {
            {"rain", 0.0},
            {"sunEnabled", true},
            {"skyType", 0u},
        }},
        {"events", "events.jsonl"},
        {"buffers", nlohmann::json::array({
            makeBufJson("cameras_frames", "cameras/frames.bin", "frame_records", "rl_frame_record_v1",
                        rlscene_v1::kFrameRecordBytes, numFrames, framesBytes.size(), framesSha),
            makeBufJson("tex_0", "textures/stone_checker.rgba8", "texture", "rgba8_srgb",
                        4u, static_cast<uint64_t>(kTexDim) * kTexDim, stoneTex.size(), stoneSha),
            makeBufJson("tex_1", "textures/oak_plank.rgba8", "texture", "rgba8_srgb",
                        4u, static_cast<uint64_t>(kTexDim) * kTexDim, oakTex.size(), oakSha),
            makeBufJson("sec_room_r0_vbuf", "meshes/sec_room_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, roomVerts.size(), roomVBytes.size(), roomVSha),
            makeBufJson("sec_room_r0_ibuf", "meshes/sec_room_r0.ibuf", "index", "uint32",
                        4u, roomIndices.size(), roomIBytes.size(), roomISha),
            makeBufJson("sec_pillar_r0_vbuf", "meshes/sec_pillar_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, pillarVerts.size(), pillarVBytes.size(), pillarR0VSha),
            makeBufJson("sec_pillar_r0_ibuf", "meshes/sec_pillar_r0.ibuf", "index", "uint32",
                        4u, pillarIndices.size(), pillarIBytes.size(), pillarR0ISha),
            makeBufJson("sec_pillar_r1_vbuf", "meshes/sec_pillar_r1.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, pillarVerts.size(), pillarVBytes.size(), pillarR1VSha),
            makeBufJson("sec_pillar_r1_ibuf", "meshes/sec_pillar_r1.ibuf", "index", "uint32",
                        4u, pillarIndices.size(), pillarIBytes.size(), pillarR1ISha),
        })},
        {"textures", nlohmann::json::array({
            {
                {"id", 0u},
                {"name", "stone_checker"},
                {"width", kTexDim},
                {"height", kTexDim},
                {"format", "rgba8_srgb"},
                {"buffer", "tex_0"},
                {"path", "textures/stone_checker.rgba8"},
            },
            {
                {"id", 1u},
                {"name", "oak_plank"},
                {"width", kTexDim},
                {"height", kTexDim},
                {"format", "rgba8_srgb"},
                {"buffer", "tex_1"},
                {"path", "textures/oak_plank.rgba8"},
            },
        })},
        {"sections", nlohmann::json::array({
            {
                {"id", "sec_room"},
                {"originBlocks", {10000, 64, -10000}},
                {"vertexBuffer", "sec_room_r0_vbuf"},
                {"indexBuffer", "sec_room_r0_ibuf"},
                {"vertexCount", roomVerts.size()},
                {"indexCount", roomIndices.size()},
                {"revision", 0u},
                {"alphaMode", rlscene_v1::kAlphaModeOpaque},
            },
            {
                {"id", "sec_pillar"},
                {"originBlocks", {10000, 64, -9992}},
                {"vertexBuffer", "sec_pillar_r0_vbuf"},
                {"indexBuffer", "sec_pillar_r0_ibuf"},
                {"vertexCount", pillarVerts.size()},
                {"indexCount", pillarIndices.size()},
                {"revision", 0u},
                {"alphaMode", rlscene_v1::kAlphaModeOpaque},
            },
        })},
    };

    {
        std::ofstream mfs(root / "manifest.json", std::ios::binary | std::ios::trunc);
        if (!mfs.is_open()) {
            errorOut = "Failed to open manifest.json for writing.";
            return false;
        }
        const std::string mText = manifest.dump(2) + "\n";
        mfs.write(mText.data(), static_cast<std::streamsize>(mText.size()));
        if (!mfs.good()) {
            errorOut = "Failed while writing manifest.json.";
            return false;
        }
    }

    errorOut.clear();
    return true;
}

bool generateM4aLocalLightFixture(const std::string &outDir,
                                  uint32_t numFrames,
                                  std::string &errorOut) {
    if (outDir.empty() || numFrames == 0u || numFrames > 100000u) {
        errorOut = "Invalid M4a fixture parameters (outDir empty or numFrames out of [1, 100000]).";
        return false;
    }

    const fs::path root(outDir);
    std::error_code ec;
    fs::create_directories(root / "cameras", ec);
    fs::create_directories(root / "meshes", ec);
    fs::create_directories(root / "textures", ec);
    if (ec) {
        errorOut = "Failed to create M4a fixture directories: " + ec.message();
        return false;
    }

    constexpr uint32_t kWidth = 1280u;
    constexpr uint32_t kHeight = 720u;
    constexpr uint32_t kTexDim = 64u;
    constexpr double kOriginX = 2048.0;
    constexpr double kOriginY = 64.0;
    constexpr double kOriginZ = -2048.0;

    // 1. Write 2 deterministic textures.
    const std::vector<uint8_t> stoneTex = makeStoneCheckerTexture(kTexDim);
    const std::vector<uint8_t> oakTex = makeOakPlankTexture(kTexDim);
    std::string stoneSha, oakSha;
    if (!writeBytesAndHash(root / "textures" / "tex_0.rgba8", stoneTex, stoneSha, errorOut) ||
        !writeBytesAndHash(root / "textures" / "tex_1.rgba8", oakTex, oakSha, errorOut)) {
        return false;
    }

    const uint32_t kTexTintFlags = rlscene_v1::kVertexFlagUseTexture | rlscene_v1::kVertexFlagUseColorLayer;
    const uint32_t kColorOnlyFlags = rlscene_v1::kVertexFlagUseColorLayer;

    // 2. Section 0: two neutral compartments (x in [-5.5, -0.5] and [0.5, 5.5]), floor, ceiling, back wall, side walls.
    std::vector<rlscene_v1::RlSceneVertex> sec0Verts;
    std::vector<uint32_t> sec0Idx;
    // Floor
    appendRlBox(sec0Verts, sec0Idx, {-6.0f, -0.5f, -4.5f}, {6.0f, 0.0f, 5.5f},
                packColorRgba8(0.86f, 0.86f, 0.88f), 0u, 1u, kTexTintFlags, 0.88f, 0.0f, 0.5f);
    // Back wall
    appendRlBox(sec0Verts, sec0Idx, {-6.0f, 0.0f, -4.5f}, {6.0f, 4.0f, -4.0f},
                packColorRgba8(0.92f, 0.90f, 0.86f), 1u, 2u, kTexTintFlags, 0.80f, 0.0f, 0.5f);
    // Outer -X wall
    appendRlBox(sec0Verts, sec0Idx, {-6.0f, 0.0f, -4.0f}, {-5.5f, 4.0f, 4.0f},
                packColorRgba8(0.88f, 0.88f, 0.90f), 0u, 3u, kTexTintFlags, 0.85f, 0.0f, 0.5f);
    // Outer +X wall
    appendRlBox(sec0Verts, sec0Idx, {5.5f, 0.0f, -4.0f}, {6.0f, 4.0f, 4.0f},
                packColorRgba8(0.88f, 0.88f, 0.90f), 0u, 3u, kTexTintFlags, 0.85f, 0.0f, 0.5f);
    // Ceiling
    appendRlBox(sec0Verts, sec0Idx, {-6.0f, 4.0f, -4.5f}, {6.0f, 4.5f, 4.0f},
                packColorRgba8(0.75f, 0.76f, 0.78f), 0u, 4u, kTexTintFlags, 0.90f, 0.0f, 0.5f);

    // 3. Section 1 (revision 0 & 2): solid 1-block divider wall x in [-0.5, 0.5], y in [0, 4], z in [-4.0, 4.0].
    std::vector<rlscene_v1::RlSceneVertex> wallSolidVerts;
    std::vector<uint32_t> wallSolidIdx;
    appendRlBox(wallSolidVerts, wallSolidIdx, {-0.5f, 0.0f, -4.0f}, {0.5f, 4.0f, 4.0f},
                packColorRgba8(0.78f, 0.76f, 0.72f), 0u, 5u, kTexTintFlags, 0.84f, 0.0f, 0.5f);

    // 4. Section 1 (revision 1): identical 1-block wall with central 1.8m x 2.0m opening (y in [1.0, 2.8], z in [-2.2, -0.2]).
    std::vector<rlscene_v1::RlSceneVertex> wallOpenVerts;
    std::vector<uint32_t> wallOpenIdx;
    appendRlBox(wallOpenVerts, wallOpenIdx, {-0.5f, 0.0f, -4.0f}, {0.5f, 1.0f, 4.0f},
                packColorRgba8(0.78f, 0.76f, 0.72f), 0u, 5u, kTexTintFlags, 0.84f, 0.0f, 0.5f);
    appendRlBox(wallOpenVerts, wallOpenIdx, {-0.5f, 2.8f, -4.0f}, {0.5f, 4.0f, 4.0f},
                packColorRgba8(0.78f, 0.76f, 0.72f), 0u, 5u, kTexTintFlags, 0.84f, 0.0f, 0.5f);
    appendRlBox(wallOpenVerts, wallOpenIdx, {-0.5f, 1.0f, -4.0f}, {0.5f, 2.8f, -2.2f},
                packColorRgba8(0.78f, 0.76f, 0.72f), 0u, 5u, kTexTintFlags, 0.84f, 0.0f, 0.5f);
    appendRlBox(wallOpenVerts, wallOpenIdx, {-0.5f, 1.0f, -0.2f}, {0.5f, 2.8f, 4.0f},
                packColorRgba8(0.78f, 0.76f, 0.72f), 0u, 5u, kTexTintFlags, 0.84f, 0.0f, 0.5f);

    // 5. Section 2: shadow caster column between behind-camera light (-3.6, 2.2, 10.0) and left back wall.
    std::vector<rlscene_v1::RlSceneVertex> sec2Verts;
    std::vector<uint32_t> sec2Idx;
    appendRlBox(sec2Verts, sec2Idx, {-3.2f, 0.0f, 4.5f}, {-2.4f, 3.2f, 5.2f},
                packColorRgba8(0.30f, 0.31f, 0.35f), rlscene_v1::kInvalidTextureId, 6u, kColorOnlyFlags, 0.86f);

    const std::vector<uint8_t> sec0V = encodeVertices(sec0Verts);
    const std::vector<uint8_t> sec0I = encodeIndices(sec0Idx);
    const std::vector<uint8_t> wallSolidV = encodeVertices(wallSolidVerts);
    const std::vector<uint8_t> wallSolidI = encodeIndices(wallSolidIdx);
    const std::vector<uint8_t> wallOpenV = encodeVertices(wallOpenVerts);
    const std::vector<uint8_t> wallOpenI = encodeIndices(wallOpenIdx);
    const std::vector<uint8_t> sec2V = encodeVertices(sec2Verts);
    const std::vector<uint8_t> sec2I = encodeIndices(sec2Idx);

    std::string sec0VSha, sec0ISha, wallSolidVSha, wallSolidISha, wallOpenVSha, wallOpenISha, sec2VSha, sec2ISha;
    if (!writeBytesAndHash(root / "meshes" / "sec_0_r0.vbuf", sec0V, sec0VSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_0_r0.ibuf", sec0I, sec0ISha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_1_solid.vbuf", wallSolidV, wallSolidVSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_1_solid.ibuf", wallSolidI, wallSolidISha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_1_open.vbuf", wallOpenV, wallOpenVSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_1_open.ibuf", wallOpenI, wallOpenISha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_2_r0.vbuf", sec2V, sec2VSha, errorOut) ||
        !writeBytesAndHash(root / "meshes" / "sec_2_r0.ibuf", sec2I, sec2ISha, errorOut)) {
        return false;
    }

    // 6. Camera records: stationary clear view covering both compartments (sun disabled so local light dominates).
    std::vector<uint8_t> framesBytes(static_cast<size_t>(numFrames) * rlscene_v1::kFrameRecordBytes);
    const glm::vec3 eyeLocal(0.0f, 2.6f, 8.2f);
    const glm::vec3 targetLocal(0.0f, 1.5f, -1.0f);
    const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), targetLocal - eyeLocal, glm::vec3(0.0f, 1.0f, 0.0f));
    const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    glm::mat4 projMat = glm::perspectiveRH_ZO(glm::radians(60.0f), aspect, 0.1f, 160.0f);
    projMat[1][1] *= -1.0f; // Vulkan top-left Y-down

    for (uint32_t f = 0; f < numFrames; ++f) {
        rlscene_v1::RlFrameRecord rec{};
        rec.frameIndex = f;
        rec.seed = 40401u + f;
        rec.width = kWidth;
        rec.height = kHeight;
        rec.cameraPos[0] = kOriginX + static_cast<double>(eyeLocal.x);
        rec.cameraPos[1] = kOriginY + static_cast<double>(eyeLocal.y);
        rec.cameraPos[2] = kOriginZ + static_cast<double>(eyeLocal.z);
        std::memcpy(rec.cameraViewMat, &viewMat[0][0], 16u * sizeof(float));
        std::memcpy(rec.cameraProjMat, &projMat[0][0], 16u * sizeof(float));
        rec.gameTime = static_cast<float>(f) / 60.0f;
        rec.rainGradient = 0.0f;
        rec.sunDirection[0] = 0.0f;
        rec.sunDirection[1] = 1.0f;
        rec.sunDirection[2] = 0.0f;
        rec.skyType = 0u;
        rec.exposure = 1.0f;
        rec.fogColor[0] = 0.0f;
        rec.fogColor[1] = 0.0f;
        rec.fogColor[2] = 0.0f;
        rec.fogColor[3] = 1.0f;
        rec.fogStart = 64.0f;
        rec.fogEnd = 160.0f;
        rec.flags = 0u; // sun disabled for pure local-light isolation verification

        rlscene_v1::encodeRlFrameRecord(rec, framesBytes.data() + static_cast<size_t>(f) * rlscene_v1::kFrameRecordBytes);
    }

    std::string framesSha;
    if (!writeBytesAndHash(root / "cameras" / "frames.bin", framesBytes, framesSha, errorOut)) {
        return false;
    }

    // 7. Pure-numeric initial light (only light 101 in -X compartment so +X compartment is strictly isolated).
    auto makeWorldLight = [&](uint64_t id,
                              double lx, double ly, double lz,
                              float r, float g, float b,
                              float range, float radius,
                              uint32_t kind, uint32_t falloff,
                              uint32_t flags, float priorityBias) -> RlLocalLight {
        RlLocalLight l{};
        l.id = id;
        l.position = {kOriginX + lx, kOriginY + ly, kOriginZ + lz};
        l.color = {r, g, b};
        l.range = range;
        l.radius = radius;
        l.kind = kind;
        l.falloff = falloff;
        l.flags = flags;
        l.priorityBias = priorityBias;
        return l;
    };

    const RlLocalLight initialLight101 = makeWorldLight(
        101ull, -2.8, 2.0, -2.0, 10.0f, 6.2f, 2.5f, 12.0f, 0.15f,
        rlscene_v1::kLightKindBlockPoint, rlscene_v1::kLightFalloffFlame, 0u, 1.0f);

    // 8. Build events.jsonl timeline across 8 phases (for default 80 frames: 0, 10, 20, 30, 40, 50, 60, 70).
    std::ostringstream evStream;
    auto emitEv = [&](uint32_t frame, uint32_t seq, const std::string &op, nlohmann::json body) {
        body["frame"] = frame;
        body["seq"] = seq;
        body["op"] = op;
        evStream << body.dump() << "\n";
    };

    auto phaseFrame = [&](uint32_t idx) -> uint32_t {
        if (numFrames >= 80u) return idx * 10u;
        return (idx * numFrames) / 8u;
    };

    if (numFrames >= 8u) {
        // Phase 1: light.upsert 102 in +X compartment
        const uint32_t f1 = phaseFrame(1u);
        emitEv(f1, 0u, "light.upsert", toRlLocalLightJson(makeWorldLight(
            102ull, 2.8, 2.0, -2.0, 2.5f, 6.5f, 10.0f, 12.0f, 0.15f,
            rlscene_v1::kLightKindBlockPoint, rlscene_v1::kLightFalloffFlame, 0u, 1.0f)));

        // Phase 2: move light 101 via light.upsert
        const uint32_t f2 = phaseFrame(2u);
        emitEv(f2, 0u, "light.upsert", toRlLocalLightJson(makeWorldLight(
            101ull, -3.8, 1.2, -1.0, 12.0f, 5.0f, 1.8f, 12.0f, 0.15f,
            rlscene_v1::kLightKindBlockPoint, rlscene_v1::kLightFalloffFlame, 0u, 1.0f)));

        // Phase 3: remove 102, move 101 to opening center, open hole in sec_1
        const uint32_t f3 = phaseFrame(3u);
        emitEv(f3, 0u, "light.remove", nlohmann::json{{"id", 102ull}});
        emitEv(f3, 1u, "light.upsert", toRlLocalLightJson(makeWorldLight(
            101ull, -2.2, 2.0, -1.2, 12.0f, 7.2f, 3.0f, 14.0f, 0.15f,
            rlscene_v1::kLightKindBlockPoint, rlscene_v1::kLightFalloffFlame, 0u, 1.0f)));
        emitEv(f3, 2u, "section.patch", nlohmann::json{
            {"id", "sec_1"},
            {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
            {"vertexBuffer", "sec_1_open_vbuf"},
            {"indexBuffer", "sec_1_open_ibuf"},
            {"revision", 1u},
            {"alphaMode", rlscene_v1::kAlphaModeOpaque},
        });

        // Phase 4: restore solid divider wall sec_1 (immediately blocks leakage again)
        const uint32_t f4 = phaseFrame(4u);
        emitEv(f4, 0u, "section.patch", nlohmann::json{
            {"id", "sec_1"},
            {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
            {"vertexBuffer", "sec_1_solid_vbuf"},
            {"indexBuffer", "sec_1_solid_ibuf"},
            {"revision", 2u},
            {"alphaMode", rlscene_v1::kAlphaModeOpaque},
        });

        // Phase 5: remove light 101 (first effective frame goes dark)
        const uint32_t f5 = phaseFrame(5u);
        emitEv(f5, 0u, "light.remove", nlohmann::json{{"id", 101ull}});

        // Phase 6: off-camera light 201 behind camera casting shadow from sec_2 onto back wall
        const uint32_t f6 = phaseFrame(6u);
        emitEv(f6, 0u, "light.upsert", toRlLocalLightJson(makeWorldLight(
            201ull, -3.6, 2.2, 10.0, 18.0f, 14.0f, 9.0f, 24.0f, 0.18f,
            rlscene_v1::kLightKindBlockPoint, rlscene_v1::kLightFalloffInvSq, 0u, 1.0f)));

        // Phase 7: same-cluster overflow stress test (16 normal lights + 1 priority_bias=10000 light)
        const uint32_t f7 = phaseFrame(7u);
        uint32_t seq = 0u;
        emitEv(f7, seq++, "light.remove", nlohmann::json{{"id", 201ull}});
        for (uint32_t k = 0; k < 16u; ++k) {
            const double angle = (static_cast<double>(k) / 16.0) * 6.283185307179586;
            const double dx = 0.08 * std::cos(angle);
            const double dy = 0.08 * std::sin(angle);
            emitEv(f7, seq++, "light.upsert", toRlLocalLightJson(makeWorldLight(
                1001ull + k, -2.5 + dx, 2.0 + dy, -2.0, 2.0f, 1.8f, 1.5f, 10.0f, 0.12f,
                rlscene_v1::kLightKindBlockPoint, rlscene_v1::kLightFalloffFlame, 0u, 1.0f)));
        }
        emitEv(f7, seq++, "light.upsert", toRlLocalLightJson(makeWorldLight(
            2001ull, -2.5, 2.0, -2.0, 1.5f, 10.0f, 2.0f, 10.0f, 0.12f,
            rlscene_v1::kLightKindHeldMain, rlscene_v1::kLightFalloffFlame,
            rlscene_v1::kLightFlagHeldPriority, 10000.0f)));
    }

    {
        std::ofstream efs(root / "events.jsonl", std::ios::binary | std::ios::trunc);
        if (!efs.is_open()) {
            errorOut = "Failed to open events.jsonl for writing.";
            return false;
        }
        const std::string evText = evStream.str();
        efs.write(evText.data(), static_cast<std::streamsize>(evText.size()));
        if (!efs.good()) {
            errorOut = "Failed while writing events.jsonl.";
            return false;
        }
    }

    auto makeBufJson = [](const std::string &id,
                          const std::string &path,
                          const std::string &kind,
                          const std::string &format,
                          uint64_t stride,
                          uint64_t count,
                          uint64_t byteLength,
                          const std::string &sha) {
        return nlohmann::json{
            {"id", id},
            {"path", path},
            {"kind", kind},
            {"format", format},
            {"endian", "little"},
            {"offset", 0u},
            {"stride", stride},
            {"count", count},
            {"byteLength", byteLength},
            {"sha256", sha},
        };
    };

    nlohmann::json manifest{
        {"schema", rlscene_v1::kSchema},
        {"majorVersion", rlscene_v1::kMajorVersion},
        {"id", rlscene_v1::sanitizeSceneId("synth-local-" + std::to_string(numFrames) + "f")},
        {"source", {
            {"kind", "procedural"},
            {"generator", "renderlab_m4a_fixture"},
            {"revision", 1u},
        }},
        {"units", {
            {"blockMeters", 1.0},
            {"up", "+Y"},
            {"uvOrigin", "top-left"},
        }},
        {"worldOriginBlocks", {kOriginX, kOriginY, kOriginZ}},
        {"frame", {
            {"dt", 1.0 / 60.0},
            {"seed", 40401u},
            {"first", 0u},
            {"last", numFrames - 1u},
        }},
        {"camera", {
            {"framesBuffer", "cameras_frames"},
        }},
        {"weather", {
            {"rain", 0.0},
            {"sunEnabled", false},
            {"skyType", 0u},
        }},
        {"events", "events.jsonl"},
        {"lights", nlohmann::json::array({toRlLocalLightJson(initialLight101)})},
        {"buffers", nlohmann::json::array({
            makeBufJson("cameras_frames", "cameras/frames.bin", "frame_records", "rl_frame_record_v1",
                        rlscene_v1::kFrameRecordBytes, numFrames, framesBytes.size(), framesSha),
            makeBufJson("tex_0", "textures/tex_0.rgba8", "texture", "rgba8_srgb",
                        4u, static_cast<uint64_t>(kTexDim) * kTexDim, stoneTex.size(), stoneSha),
            makeBufJson("tex_1", "textures/tex_1.rgba8", "texture", "rgba8_srgb",
                        4u, static_cast<uint64_t>(kTexDim) * kTexDim, oakTex.size(), oakSha),
            makeBufJson("sec_0_r0_vbuf", "meshes/sec_0_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, sec0Verts.size(), sec0V.size(), sec0VSha),
            makeBufJson("sec_0_r0_ibuf", "meshes/sec_0_r0.ibuf", "index", "uint32",
                        4u, sec0Idx.size(), sec0I.size(), sec0ISha),
            makeBufJson("sec_1_solid_vbuf", "meshes/sec_1_solid.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, wallSolidVerts.size(), wallSolidV.size(), wallSolidVSha),
            makeBufJson("sec_1_solid_ibuf", "meshes/sec_1_solid.ibuf", "index", "uint32",
                        4u, wallSolidIdx.size(), wallSolidI.size(), wallSolidISha),
            makeBufJson("sec_1_open_vbuf", "meshes/sec_1_open.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, wallOpenVerts.size(), wallOpenV.size(), wallOpenVSha),
            makeBufJson("sec_1_open_ibuf", "meshes/sec_1_open.ibuf", "index", "uint32",
                        4u, wallOpenIdx.size(), wallOpenI.size(), wallOpenISha),
            makeBufJson("sec_2_r0_vbuf", "meshes/sec_2_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, sec2Verts.size(), sec2V.size(), sec2VSha),
            makeBufJson("sec_2_r0_ibuf", "meshes/sec_2_r0.ibuf", "index", "uint32",
                        4u, sec2Idx.size(), sec2I.size(), sec2ISha),
        })},
        {"textures", nlohmann::json::array({
            {
                {"id", 0u},
                {"name", "tex_0"},
                {"width", kTexDim},
                {"height", kTexDim},
                {"format", "rgba8_srgb"},
                {"buffer", "tex_0"},
                {"path", "textures/tex_0.rgba8"},
            },
            {
                {"id", 1u},
                {"name", "tex_1"},
                {"width", kTexDim},
                {"height", kTexDim},
                {"format", "rgba8_srgb"},
                {"buffer", "tex_1"},
                {"path", "textures/tex_1.rgba8"},
            },
        })},
        {"sections", nlohmann::json::array({
            {
                {"id", "sec_0"},
                {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
                {"vertexBuffer", "sec_0_r0_vbuf"},
                {"indexBuffer", "sec_0_r0_ibuf"},
                {"vertexCount", sec0Verts.size()},
                {"indexCount", sec0Idx.size()},
                {"revision", 0u},
                {"alphaMode", rlscene_v1::kAlphaModeOpaque},
            },
            {
                {"id", "sec_1"},
                {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
                {"vertexBuffer", "sec_1_solid_vbuf"},
                {"indexBuffer", "sec_1_solid_ibuf"},
                {"vertexCount", wallSolidVerts.size()},
                {"indexCount", wallSolidIdx.size()},
                {"revision", 0u},
                {"alphaMode", rlscene_v1::kAlphaModeOpaque},
            },
            {
                {"id", "sec_2"},
                {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
                {"vertexBuffer", "sec_2_r0_vbuf"},
                {"indexBuffer", "sec_2_r0_ibuf"},
                {"vertexCount", sec2Verts.size()},
                {"indexCount", sec2Idx.size()},
                {"revision", 0u},
                {"alphaMode", rlscene_v1::kAlphaModeOpaque},
            },
        })},
    };

    {
        std::ofstream mfs(root / "manifest.json", std::ios::binary | std::ios::trunc);
        if (!mfs.is_open()) {
            errorOut = "Failed to open manifest.json for writing.";
            return false;
        }
        const std::string mText = manifest.dump(2) + "\n";
        mfs.write(mText.data(), static_cast<std::streamsize>(mText.size()));
        if (!mfs.good()) {
            errorOut = "Failed while writing manifest.json.";
            return false;
        }
    }

    errorOut.clear();
    return true;
}

bool generateM5DdgiFixture(const std::string &outDir, uint32_t numFrames, std::string &errorOut) {
    using namespace rlscene_v1;
    using Json = nlohmann::json;
    if (outDir.empty() || numFrames < 16u || numFrames > 100000u) {
        errorOut = "M5 fixture requires an output directory and 16..100000 frames.";
        return false;
    }

    const fs::path root(outDir);
    const std::array<double, 3> origin{2048.0, 64.0, -2048.0};
    auto phase = [numFrames](uint32_t i) { return i * numFrames / 16u; };
    Json buffers = Json::array();
    auto writeBuffer = [&](const std::string &id, const std::string &path, const char *kind,
                           const char *format, uint32_t stride, const std::vector<uint8_t> &bytes) {
        std::string hash;
        if (!writeBytesAndHash(root / path, bytes, hash, errorOut)) return false;
        buffers.push_back({{"id", id}, {"path", path}, {"kind", kind}, {"format", format},
                           {"endian", "little"}, {"offset", 0u}, {"stride", stride},
                           {"count", bytes.size() / stride}, {"byteLength", bytes.size()}, {"sha256", hash}});
        return true;
    };

    // All surfaces use the same material ID. Only tint, actual geometry and optical
    // flags distinguish them. The white floor stays fixed through every patch.
    const uint32_t white = packColorRgba8(0.8f, 0.8f, 0.8f);
    RlSectionData shell, red, blue, neutral, redPane, bluePane, shutter;
    auto box = [&](RlSectionData &s, glm::vec3 lo, glm::vec3 hi, uint32_t color, bool glass = false) {
        s.alphaMode = glass ? kAlphaModeTranslucent : kAlphaModeOpaque;
        const uint32_t flags = kVertexFlagUseColorLayer | (glass ? kVertexFlagAlphaTranslucent : 0u);
        appendRlBox(s.vertices, s.indices, lo, hi, color, kInvalidTextureId, 1u, flags, 0.85f);
    };
    box(shell, {-4, -1, -5}, {11, 0, 5}, white);
    box(shell, {-4, 4, -5}, {11, 5, 5}, white);
    box(shell, {-4, 0, -5}, {11, 4, -4}, white);
    box(shell, {-4, 0, 4}, {11, 4, 5}, white);
    box(shell, {10, 0, -4}, {11, 4, 4}, white);
    box(shell, {-4, 0, -4}, {-3, 1, 4}, white);
    box(shell, {-4, 3.75f, -4}, {-3, 4, 4}, white);
    box(shell, {-4, 1, -4}, {-3, 3.75f, -3}, white);
    box(shell, {-4, 1, 3}, {-3, 3.75f, 4}, white);
    box(red, {3, 0, -4}, {4, 4, 4}, packColorRgba8(0.95f, 0.03f, 0.03f));
    box(blue, {3, 0, -4}, {4, 4, 4}, packColorRgba8(0.03f, 0.03f, 0.95f));
    box(neutral, {3, 0, -4}, {4, 4, 4}, white);
    box(redPane, {-3.55f, 1, -3}, {-3.45f, 3.75f, 3}, packColorRgba8(0.98f, 0.04f, 0.04f, 0.65f), true);
    box(bluePane, {-3.55f, 1, -3}, {-3.45f, 3.75f, 3}, packColorRgba8(0.04f, 0.04f, 0.98f, 0.65f), true);
    box(shutter, {-4, 1, -3}, {-3, 3.75f, 3}, white);

    auto storeMesh = [&](RlSectionData &s, uint32_t id, uint32_t revision) {
        s.id = "sec_" + std::to_string(id);
        s.revision = revision;
        const auto stem = s.id + "_r" + std::to_string(revision);
        s.vertexBufferId = stem + "_v";
        s.indexBufferId = stem + "_i";
        return writeBuffer(s.vertexBufferId, "meshes/" + stem + ".vbuf", "vertex", "rl_scene_vertex_v1",
                           kVertexStrideBytes, encodeVertices(s.vertices)) &&
               writeBuffer(s.indexBufferId, "meshes/" + stem + ".ibuf", "index", "uint32",
                           4u, encodeIndices(s.indices));
    };
    if (!storeMesh(shell, 0, 0) || !storeMesh(red, 1, 0) || !storeMesh(blue, 1, 1) ||
        !storeMesh(neutral, 1, 2) || !storeMesh(redPane, 2, 0) || !storeMesh(bluePane, 2, 1) ||
        !storeMesh(shutter, 3, 0)) return false;

    auto section = [&](const RlSectionData &s) {
        return Json{{"id", s.id}, {"revision", s.revision}, {"originBlocks", origin},
                    {"vertexBuffer", s.vertexBufferId}, {"indexBuffer", s.indexBufferId},
                    {"vertexCount", s.vertices.size()}, {"indexCount", s.indices.size()}, {"alphaMode", s.alphaMode}};
    };
    std::ostringstream events;
    auto emit = [&](uint32_t frame, const char *op, Json body) {
        body["frame"] = frame;
        body["seq"] = 0u;
        body["op"] = op;
        events << body.dump() << "\n";
    };

    // Window lighting. Restore the unfiltered reference before switching off
    // direct sunlight, then seal the aperture with diffuse sky still enabled.
    emit(phase(1), "section.patch", section(blue));
    emit(phase(2), "section.patch", section(neutral));
    emit(phase(3), "section.patch", section(redPane));
    emit(phase(4), "section.patch", section(bluePane));
    emit(phase(5), "section.remove", {{"id", bluePane.id}});
    emit(phase(6), "weather.set", {{"sunEnabled", false}});
    emit(phase(7), "section.patch", section(shutter));

    // A stationary light close to the divider remains on while the camera visits
    // the other side. Keep the geometry and light unchanged across both cuts.
    RlLocalLight lamp{};
    lamp.id = 1u;
    lamp.position = {origin[0] + 2.25, origin[1] + 2.0, origin[2] - 0.5};
    lamp.color = {12.0f, 7.0f, 3.0f};
    lamp.range = 12.0f;
    lamp.radius = 0.15f;
    emit(phase(8), "light.upsert", toRlLocalLightJson(lamp));
    emit(phase(11), "light.remove", {{"id", lamp.id}});

    // Move a held light across the view, then let only the camera move so that
    // invalidation from a moving light cannot mask errors in probe scrolling.
    lamp.id = 2u;
    lamp.kind = kLightKindHeldMain;
    lamp.flags = kLightFlagHeldPriority;
    lamp.position = {origin[0] - 2.1, origin[1] + 1.5, origin[2] - 0.5};
    emit(phase(12), "light.upsert", toRlLocalLightJson(lamp));
    for (uint32_t f = phase(13); f < phase(14); ++f) {
        const double t = double(f - phase(13) + 1u) / double(phase(14) - phase(13));
        lamp.position[0] = origin[0] - 2.1 + 4.2 * t;
        emit(f, "light.upsert", toRlLocalLightJson(lamp));
    }
    emit(phase(15), "light.remove", {{"id", lamp.id}});

    const glm::mat4 view(1.0f); // -Z, with +Y up
    glm::mat4 proj = glm::perspectiveRH_ZO(glm::radians(65.0f), 16.0f / 9.0f, 0.1f, 160.0f);
    proj[1][1] *= -1.0f;
    const auto sun = glm::normalize(glm::vec3(-1.0f, 0.22f, 0.0f));
    std::vector<uint8_t> frames(static_cast<size_t>(numFrames) * kFrameRecordBytes);
    for (uint32_t f = 0; f < numFrames; ++f) {
        RlFrameRecord rec{};
        rec.frameIndex = f;
        rec.seed = 50501u + f;
        rec.gameTime = float(f) / 60.0f;
        rec.cameraPos[0] = origin[0] + (f >= phase(9) && f < phase(10) ? 7.0 : 0.0);
        if (f >= phase(14)) {
            const double t = double(std::min(f + 1u, phase(15)) - phase(14)) / double(phase(15) - phase(14));
            rec.cameraPos[0] -= 2.25 * t;
        }
        rec.cameraPos[1] = origin[1] + 2.0;
        rec.cameraPos[2] = origin[2] + 3.0;
        std::memcpy(rec.cameraViewMat, &view[0][0], sizeof(rec.cameraViewMat));
        std::memcpy(rec.cameraProjMat, &proj[0][0], sizeof(rec.cameraProjMat));
        std::memcpy(rec.sunDirection, &sun[0], sizeof(rec.sunDirection));
        rec.flags = f < phase(6) ? kFrameFlagSunEnabled : 0u;
        encodeRlFrameRecord(rec, frames.data() + static_cast<size_t>(f) * kFrameRecordBytes);
    }
    if (!writeBuffer("cameras_frames", "cameras/frames.bin", "frame_records", "rl_frame_record_v1",
                     kFrameRecordBytes, frames)) return false;

    Json manifest{
        {"schema", kSchema}, {"majorVersion", kMajorVersion}, {"id", "synth-" + std::to_string(numFrames) + "f"},
        {"source", {{"kind", "procedural"}, {"generator", "renderlab"}, {"revision", 1u}}},
        {"units", {{"blockMeters", 1.0}, {"up", "+Y"}, {"uvOrigin", "top-left"}}},
        {"worldOriginBlocks", origin},
        {"frame", {{"dt", 1.0 / 60.0}, {"seed", 50501u}, {"first", 0u}, {"last", numFrames - 1u}}},
        {"camera", {{"framesBuffer", "cameras_frames"}}},
        {"weather", {{"rain", 0.0}, {"sunEnabled", true}, {"skyType", 0u}}},
        {"buffers", buffers}, {"textures", Json::array()}, {"events", "events.jsonl"},
        {"sections", Json::array({section(shell), section(red)})},
    };
    auto writeText = [&](const char *name, const std::string &contents) {
        std::ofstream file(root / name, std::ios::binary | std::ios::trunc);
        file << contents;
        file.close();
        if (!file) errorOut = std::string("Failed to write ") + name;
        return file.good();
    };
    errorOut.clear();
    return writeText("events.jsonl", events.str()) && writeText("manifest.json", manifest.dump(2) + "\n");
}

nlohmann::json toJson(const RlValidationReport &report) {
    return nlohmann::json{
        {"schema", "renderlab.validate/1"},
        {"valid", report.valid},
        {"status", report.valid ? "OK" : "ERROR"},
        {"exitCode", static_cast<int>(report.exitCode)},
        {"sceneDir", report.sceneDir},
        {"sceneSchema", report.manifest.schema},
        {"majorVersion", report.manifest.majorVersion},
        {"sceneId", report.manifest.id},
        {"sourceKind", report.manifest.sourceKind},
        {"frameRange", {{"first", report.manifest.frameFirst}, {"last", report.manifest.frameLast}}},
        {"bufferCount", report.bufferCount},
        {"textureCount", report.textureCount},
        {"initialSectionCount", report.initialSectionCount},
        {"initialLightCount", report.initialLightCount},
        {"frameCount", report.frameCount},
        {"eventCount", report.eventCount},
        {"totalVerifiedBytes", report.totalVerifiedBytes},
        {"totalInitialVertices", report.totalInitialVertices},
        {"totalInitialTriangles", report.totalInitialTriangles},
        {"errorMessage", report.errorMessage},
    };
}

} // namespace hybrid_core
