#include "hybrid_core/procedural_scene.hpp"

#include "hybrid_core/frame_contract.hpp"
#include "hybrid_core/local_light_contract.hpp"
#include "hybrid_core/rlscene.hpp"
#include "hybrid_core/rlscene_format.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace hybrid_core {

namespace {

void appendBox(std::vector<HybridVertex> &verts,
               std::vector<uint32_t> &indices,
               glm::vec3 pMin,
               glm::vec3 pMax,
               glm::vec3 baseColor,
               float roughness,
               uint32_t materialId,
               uint32_t flags = 0u) {
    auto addFace = [&](glm::vec3 p0, glm::vec3 p1, glm::vec3 p2, glm::vec3 p3, glm::vec3 n) {
        const uint32_t base = static_cast<uint32_t>(verts.size());
        const glm::vec3 pts[4] = {p0, p1, p2, p3};
        for (int i = 0; i < 4; ++i) {
            HybridVertex v{};
            v.position[0] = pts[i].x;
            v.position[1] = pts[i].y;
            v.position[2] = pts[i].z;
            v.normal[0] = n.x;
            v.normal[1] = n.y;
            v.normal[2] = n.z;
            v.baseColor[0] = baseColor.r;
            v.baseColor[1] = baseColor.g;
            v.baseColor[2] = baseColor.b;
            v.roughness = roughness;
            v.materialId = materialId;
            v.flags = flags;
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

    // Outward CCW winding in right-handed +Y-up world space.
    addFace({x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, {0.0f, 0.0f, 1.0f});  // +Z
    addFace({x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {0.0f, 0.0f, -1.0f}); // -Z
    addFace({x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {1.0f, 0.0f, 0.0f});  // +X
    addFace({x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1.0f, 0.0f, 0.0f}); // -X
    addFace({x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, {0.0f, 1.0f, 0.0f});  // +Y
    addFace({x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0.0f, -1.0f, 0.0f}); // -Y
}

bool parseBool(const std::string &v, bool &out) {
    if (v == "true" || v == "1" || v == "on") {
        out = true;
        return true;
    }
    if (v == "false" || v == "0" || v == "off") {
        out = false;
        return true;
    }
    return false;
}

bool parseFloat(const std::string &v, float &out) {
    try {
        size_t pos = 0;
        const float f = std::stof(v, &pos);
        if (pos != v.size() || !std::isfinite(f)) return false;
        out = f;
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

HybridCameraMatrices buildCameraMatrices(const HybridCamera &cam, uint32_t width, uint32_t height) {
    HybridCameraMatrices m{};
    const float aspect = (height > 0) ? (static_cast<float>(width) / static_cast<float>(height)) : 1.0f;
    m.view = glm::lookAtRH(cam.eye, cam.target, cam.up);
    // Reverse-Z [1, 0] (near -> 1.0, far -> 0.0) directly avoids forward-Z cancellation when far >> near.
    m.proj = glm::perspectiveRH_ZO(glm::radians(cam.fovYDeg), aspect, cam.farPlane, cam.nearPlane);
    // Flip Y for Vulkan top-left clip/framebuffer coordinates.
    m.proj[1][1] *= -1.0f;
    m.viewProj = m.proj * m.view;
    m.invViewProj = glm::inverse(m.viewProj);
    return m;
}

float analyticalDepthNdc(float zView, float nearPlane, float farPlane) {
    return (nearPlane * (farPlane - zView)) / (zView * (farPlane - nearPlane));
}

glm::vec3 sunDirectionFromAngles(float azimuthDeg, float elevationDeg) {
    const float az = glm::radians(azimuthDeg);
    const float el = glm::radians(elevationDeg);
    const float cosEl = std::cos(el);
    return glm::normalize(glm::vec3(cosEl * std::sin(az), std::sin(el), cosEl * std::cos(az)));
}

bool buildProceduralScene(const std::string &sceneName,
                          const HybridSceneParams &params,
                          ProceduralSceneData &outScene,
                          std::string &errorOut) {
    outScene = ProceduralSceneData{};
    outScene.name = sceneName;

    if (sceneName == "single-block") {
        outScene.camera.eye = {0.0f, 0.0f, 3.0f};
        outScene.camera.target = {0.0f, 0.0f, 0.0f};
        outScene.camera.up = {0.0f, 1.0f, 0.0f};
        outScene.camera.fovYDeg = 50.0f;
        outScene.camera.nearPlane = 0.1f;
        outScene.camera.farPlane = 50.0f;

        // Ground slab (materialId = 1, dry stone)
        appendBox(outScene.vertices, outScene.indices,
                  {-4.0f, -1.0f, -4.0f}, {4.0f, -0.5f, 4.0f},
                  {0.34f, 0.35f, 0.37f}, 0.85f, 1u);

        // Single 1x1x1 unit cube centered at origin (materialId = 2, oak plank)
        // Front face sits at z = +0.5 -> exact analytical distance from eye (0,0,3) is zView = 2.5.
        appendBox(outScene.vertices, outScene.indices,
                  {-0.5f, -0.5f, -0.5f}, {0.5f, 0.5f, 0.5f},
                  {0.62f, 0.44f, 0.25f}, 0.72f, 2u);

        outScene.hasAnalyticalCenterRef = true;
        outScene.analyticalCenterViewZ = 2.5f;
        outScene.analyticalCenterDepthNdc =
            analyticalDepthNdc(outScene.analyticalCenterViewZ, outScene.camera.nearPlane, outScene.camera.farPlane);
        outScene.analyticalCenterMaterialId = 2u;
        return true;
    }

    if (sceneName == "room") {
        outScene.camera.eye = {0.0f, 2.2f, 7.5f};
        outScene.camera.target = {0.0f, 1.3f, 0.0f};
        outScene.camera.up = {0.0f, 1.0f, 0.0f};
        outScene.camera.fovYDeg = 58.0f;
        outScene.camera.nearPlane = 0.1f;
        outScene.camera.farPlane = 100.0f;

        // 1. Floor (materialId = 1, stone floor)
        appendBox(outScene.vertices, outScene.indices,
                  {-6.0f, -0.5f, -5.0f}, {6.0f, 0.0f, 6.0f},
                  {0.38f, 0.39f, 0.41f}, 0.86f, 1u);

        // 2. Back wall (materialId = 2, warm oak wood)
        appendBox(outScene.vertices, outScene.indices,
                  {-6.0f, 0.0f, -4.0f}, {6.0f, 4.0f, -3.5f},
                  {0.58f, 0.42f, 0.26f}, 0.75f, 2u);

        // 3. Left wall (materialId = 3, light plaster / limestone)
        appendBox(outScene.vertices, outScene.indices,
                  {-6.0f, 0.0f, -3.5f}, {-5.5f, 4.0f, 4.0f},
                  {0.52f, 0.50f, 0.46f}, 0.82f, 3u);

        // 4. In-room reference block (materialId = 4, terracotta)
        appendBox(outScene.vertices, outScene.indices,
                  {-2.4f, 0.0f, -1.6f}, {-1.4f, 1.0f, -0.6f},
                  {0.64f, 0.27f, 0.20f}, 0.78f, 4u);

        // 5. In-view removable divider wall (materialId = 5, sandstone)
        // Changing wall.present modifies BOTH primary G-buffer depth/materialId AND cast shadow.
        if (params.wallPresent) {
            appendBox(outScene.vertices, outScene.indices,
                      {0.9f, 0.0f, -1.8f}, {1.4f, 2.8f, 1.2f},
                      {0.72f, 0.65f, 0.46f}, 0.80f, 5u, 1u);
        }

        // 6. Off-camera sun-occluding pillar (materialId = 6, basalt)
        // Placed at z in [7.9, 9.5] (strictly behind camera eye z=7.5 looking toward -Z),
        // so primary visibility depth/materialId is 100% unchanged while Ray Query sun shadow
        // casts a large diagonal shadow onto the visible floor and back wall.
        if (params.pillarPresent) {
            appendBox(outScene.vertices, outScene.indices,
                      {3.6f, 0.0f, 7.9f}, {5.8f, 9.5f, 9.5f},
                      {0.20f, 0.21f, 0.24f}, 0.88f, 6u, 2u);
        }

        return true;
    }

    errorOut = "Unknown procedural scene '" + sceneName + "'. Supported M1b scenes: 'single-block', 'room'.";
    return false;
}

bool applySceneParamOverride(HybridSceneParams &params,
                             const std::string &keyValue,
                             std::string &errorOut) {
    const size_t eq = keyValue.find('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 >= keyValue.size()) {
        errorOut = "Invalid --set argument '" + keyValue + "'. Expected key=value.";
        return false;
    }
    const std::string key = keyValue.substr(0, eq);
    const std::string val = keyValue.substr(eq + 1);

    if (key == "sun.mode") {
        if (val != "ray_query" && val != "off") {
            errorOut = "Invalid value for sun.mode: '" + val + "'. Expected 'ray_query' or 'off'.";
            return false;
        }
        params.sunMode = val;
        return true;
    }
    if (key == "sun.azimuth_deg") {
        if (!parseFloat(val, params.sunAzimuthDeg)) {
            errorOut = "Invalid float for sun.azimuth_deg: '" + val + "'.";
            return false;
        }
        return true;
    }
    if (key == "sun.elevation_deg") {
        float f = 0.0f;
        if (!parseFloat(val, f) || f < -89.0f || f > 89.0f) {
            errorOut = "Invalid sun.elevation_deg (must be in [-89, 89]): '" + val + "'.";
            return false;
        }
        params.sunElevationDeg = f;
        return true;
    }
    if (key == "sun.irradiance") {
        float f = 0.0f;
        if (!parseFloat(val, f) || f < 0.0f) {
            errorOut = "Invalid sun.irradiance (must be >= 0): '" + val + "'.";
            return false;
        }
        params.sunIrradiance = f;
        return true;
    }
    if (key == "sun.bias") {
        float f = 0.0f;
        if (!parseFloat(val, f) || f < 0.0f || f > 1.0f) {
            errorOut = "Invalid sun.bias (must be in [0, 1]): '" + val + "'.";
            return false;
        }
        params.sunBias = f;
        return true;
    }
    if (key == "ambient.scale") {
        float f = 0.0f;
        if (!parseFloat(val, f) || f < 0.0f) {
            errorOut = "Invalid ambient.scale (must be >= 0): '" + val + "'.";
            return false;
        }
        params.ambientScale = f;
        return true;
    }
    if (key == "exposure") {
        float f = 0.0f;
        if (!parseFloat(val, f) || f <= 0.0f) {
            errorOut = "Invalid exposure (must be > 0): '" + val + "'.";
            return false;
        }
        params.exposure = f;
        return true;
    }
    if (key == "wall.present") {
        if (!parseBool(val, params.wallPresent)) {
            errorOut = "Invalid bool for wall.present: '" + val + "'.";
            return false;
        }
        return true;
    }
    if (key == "pillar.present") {
        if (!parseBool(val, params.pillarPresent)) {
            errorOut = "Invalid bool for pillar.present: '" + val + "'.";
            return false;
        }
        return true;
    }
    if (key == "debug.view") {
        HybridDebugView parsed = HybridDebugView::Off;
        if (!parseHybridDebugView(val, parsed)) {
            errorOut = "Invalid value for debug.view: '" + val + "'.";
            return false;
        }
        if (parsed == HybridDebugView::SkyAssist) {
            errorOut = "Game-only debug.view 'sky_assist' requires Minecraft sky light.";
            return false;
        }
        if (parsed == HybridDebugView::Indirect || parsed == HybridDebugView::Probes) {
            errorOut = "Game-only debug.view '" + val + "'. Use replay --ddgi --dump-frames for indirect.bin.";
            return false;
        }
        params.debugView = val;
        return true;
    }
    if (key == "local_light.mode") {
        if (val != "legacy" && val != "game" && val != "reference" && val != "game-sample3plus1") {
            errorOut = "Invalid local_light.mode (expected 'legacy', 'game', 'reference', or 'game-sample3plus1'): '" + val + "'.";
            return false;
        }
        params.localLightMode = val;
        return true;
    }
    if (key == "local_light.sample_alpha") {
        float f = 0.0f;
        if (!parseFloat(val, f) || f < 0.0f || f > 1.0f) {
            errorOut = "Invalid local_light.sample_alpha (must be in [0, 1]): '" + val + "'.";
            return false;
        }
        params.sampleUniformAlpha = f;
        return true;
    }
    if (key == "local_light.max_rays") {
        try {
            size_t pos = 0;
            const unsigned long v = std::stoul(val, &pos, 10);
            if (pos != val.size() || v > kHybridClusterMaxLights) {
                errorOut = "Invalid local_light.max_rays (must be integer in [0, 8]): '" + val + "'.";
                return false;
            }
            params.maxLocalRaysPerPx = static_cast<uint32_t>(v);
            params.maxLocalRaysExplicit = true;
            return true;
        } catch (...) {
            errorOut = "Invalid integer for local_light.max_rays: '" + val + "'.";
            return false;
        }
    }
    if (key == "local_light.ref_spp") {
        try {
            size_t pos = 0;
            const unsigned long v = std::stoul(val, &pos, 10);
            if (pos != val.size() || v < 1ul || v > 4096ul) {
                errorOut = "Invalid local_light.ref_spp (must be integer in [1, 4096]): '" + val + "'.";
                return false;
            }
            params.refSpp = static_cast<uint32_t>(v);
            return true;
        } catch (...) {
            errorOut = "Invalid integer for local_light.ref_spp: '" + val + "'.";
            return false;
        }
    }
    if (key == "local_light.ref_seed") {
        try {
            size_t pos = 0;
            const unsigned long v = std::stoul(val, &pos, 10);
            if (pos != val.size() || v > 0xFFFFFFFFul) {
                errorOut = "Invalid local_light.ref_seed (must be uint32): '" + val + "'.";
                return false;
            }
            params.refSeed = static_cast<uint32_t>(v);
            return true;
        } catch (...) {
            errorOut = "Invalid integer for local_light.ref_seed: '" + val + "'.";
            return false;
        }
    }
    if (key == "local_light.game_quad_rot") {
        if (!parseBool(val, params.gameQuadRot)) {
            errorOut = "Invalid bool for local_light.game_quad_rot: '" + val + "'.";
            return false;
        }
        return true;
    }
    if (key == "shadow.soft") {
        if (!parseBool(val, params.softShadows)) {
            errorOut = "Invalid bool for shadow.soft: '" + val + "'.";
            return false;
        }
        return true;
    }
    if (key == "cluster.active_mask") {
        if (!parseBool(val, params.activeClusterMask)) {
            errorOut = "Invalid bool for cluster.active_mask: '" + val + "'.";
            return false;
        }
        return true;
    }
    if (key == "local_light.vis_cache") {
        if (!parseBool(val, params.visCacheEnabled)) {
            errorOut = "Invalid bool for local_light.vis_cache: '" + val + "'.";
            return false;
        }
        return true;
    }

    errorOut = "Unknown config parameter key: '" + key + "'.";
    return false;
}

bool loadSceneParamsJsonFile(const std::string &jsonPath,
                             HybridSceneParams &params,
                             std::string &errorOut,
                             bool *replayDdgi,
                             bool *replayDdgiFeedback) {
    std::ifstream ifs(jsonPath, std::ios::binary);
    if (!ifs.is_open()) {
        errorOut = "Failed to open config JSON file: " + jsonPath;
        return false;
    }
    nlohmann::json j;
    try {
        ifs >> j;
    } catch (const std::exception &e) {
        errorOut = "Invalid JSON in config file '" + jsonPath + "': " + e.what();
        return false;
    }
    if (!j.is_object()) {
        errorOut = "Config JSON root must be an object: " + jsonPath;
        return false;
    }

    for (auto it = j.begin(); it != j.end(); ++it) {
        if ((replayDdgi && it.key() == "ddgi") || (replayDdgiFeedback && it.key() == "ddgi_feedback")) {
            if (!it.value().is_boolean()) {
                errorOut = "Replay config " + it.key() + " must be a boolean.";
                return false;
            }
            *(it.key() == "ddgi" ? replayDdgi : replayDdgiFeedback) = it.value().get<bool>();
            continue;
        }
        std::string strVal;
        if (it.value().is_string()) {
            strVal = it.value().get<std::string>();
        } else if (it.value().is_boolean()) {
            strVal = it.value().get<bool>() ? "true" : "false";
        } else if (it.value().is_number()) {
            strVal = it.value().dump();
        } else {
            errorOut = "Unsupported non-scalar value for config key '" + it.key() + "'.";
            return false;
        }
        if (!applySceneParamOverride(params, it.key() + "=" + strVal, errorOut)) {
            return false;
        }
    }
    return true;
}

nlohmann::json toJson(const HybridSceneParams &params) {
    return nlohmann::json{
        {"sun.mode", params.sunMode},
        {"sun.azimuth_deg", params.sunAzimuthDeg},
        {"sun.elevation_deg", params.sunElevationDeg},
        {"sun.irradiance", params.sunIrradiance},
        {"sun.bias", params.sunBias},
        {"ambient.scale", params.ambientScale},
        {"exposure", params.exposure},
        {"wall.present", params.wallPresent},
        {"pillar.present", params.pillarPresent},
        {"debug.view", params.debugView},
        {"local_light.mode", params.localLightMode},
        {"local_light.max_rays", params.maxLocalRaysPerPx},
        {"shadow.soft", params.softShadows},
        {"cluster.active_mask", params.activeClusterMask},
        {"local_light.vis_cache", params.visCacheEnabled},
        {"local_light.ref_spp", params.refSpp},
        {"local_light.ref_seed", params.refSeed},
        {"local_light.game_quad_rot", params.gameQuadRot},
        {"local_light.sample_alpha", params.sampleUniformAlpha},
    };
}

bool generateM4bSoftShadowCacheFixture(const std::string &outDir,
                                       uint32_t numFrames,
                                       std::string &errorOut) {
    namespace fs = std::filesystem;
    if (outDir.empty() || numFrames == 0u || numFrames > 100000u) {
        errorOut = "Invalid M4b fixture parameters (outDir empty or numFrames out of [1, 100000]).";
        return false;
    }

    const fs::path root(outDir);
    std::error_code ec;
    fs::create_directories(root / "cameras", ec);
    fs::create_directories(root / "meshes", ec);
    fs::create_directories(root / "textures", ec);
    if (ec) {
        errorOut = "Failed to create M4b fixture directories: " + ec.message();
        return false;
    }

    auto packRgba8 = [](float r, float g, float b, float a = 1.0f) -> uint32_t {
        auto toByte = [](float v) -> uint32_t {
            const float c = std::clamp(v, 0.0f, 1.0f);
            return static_cast<uint32_t>(std::lround(c * 255.0f)) & 0xFFu;
        };
        return toByte(r) | (toByte(g) << 8u) | (toByte(b) << 16u) | (toByte(a) << 24u);
    };

    auto appendRlBoxLocal = [](std::vector<rlscene_v1::RlSceneVertex> &verts,
                               std::vector<uint32_t> &indices,
                               glm::vec3 pMin,
                               glm::vec3 pMax,
                               uint32_t colorRgba8,
                               uint32_t textureId,
                               uint32_t materialId,
                               uint32_t packedFlags,
                               float roughness,
                               float uvScale = 0.5f) {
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
                v.emission = 0.0f;
                v.lightUvPacked = 0x000F0000u;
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

        addFace({x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, {0.0f, 0.0f, 1.0f}, dx, dy);
        addFace({x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {0.0f, 0.0f, -1.0f}, dx, dy);
        addFace({x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {1.0f, 0.0f, 0.0f}, dz, dy);
        addFace({x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1.0f, 0.0f, 0.0f}, dz, dy);
        addFace({x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, {0.0f, 1.0f, 0.0f}, dx, dz);
        addFace({x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0.0f, -1.0f, 0.0f}, dx, dz);
    };

    auto writeFileHashed = [&](const fs::path &p, const std::vector<uint8_t> &bytes, std::string &shaOut) -> bool {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            errorOut = "Failed to open file for writing: " + p.string();
            return false;
        }
        if (!bytes.empty()) {
            ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        if (!ofs.good()) {
            errorOut = "Failed while writing file: " + p.string();
            return false;
        }
        shaOut = rlscene_v1::InlineSha256::hashBytesHex(bytes.data(), bytes.size());
        return true;
    };

    auto encodeVerts = [](const std::vector<rlscene_v1::RlSceneVertex> &verts) {
        std::vector<uint8_t> out(verts.size() * rlscene_v1::kVertexStrideBytes);
        for (size_t i = 0; i < verts.size(); ++i) {
            rlscene_v1::encodeRlSceneVertex(verts[i], out.data() + i * rlscene_v1::kVertexStrideBytes);
        }
        return out;
    };

    auto encodeIdxs = [](const std::vector<uint32_t> &indices) {
        std::vector<uint8_t> out(indices.size() * 4u);
        for (size_t i = 0; i < indices.size(); ++i) {
            rlscene_v1::detail::writeU32LE(out.data() + i * 4u, indices[i]);
        }
        return out;
    };

    constexpr uint32_t kWidth = 1280u;
    constexpr uint32_t kHeight = 720u;
    constexpr uint32_t kTexDim = 64u;
    constexpr double kOriginX = 4096.0;
    constexpr double kOriginY = 64.0;
    constexpr double kOriginZ = -4096.0;

    // 1. Two deterministic neutral textures.
    std::vector<uint8_t> tex0(static_cast<size_t>(kTexDim) * kTexDim * 4u, 255u);
    std::vector<uint8_t> tex1(static_cast<size_t>(kTexDim) * kTexDim * 4u, 255u);
    for (uint32_t y = 0; y < kTexDim; ++y) {
        for (uint32_t x = 0; x < kTexDim; ++x) {
            const size_t idx = (static_cast<size_t>(y) * kTexDim + x) * 4u;
            const bool checker = (((x / 8u) + (y / 8u)) & 1u) != 0u;
            const uint8_t v0 = checker ? 176u : 152u;
            tex0[idx + 0] = v0;
            tex0[idx + 1] = v0;
            tex0[idx + 2] = static_cast<uint8_t>(std::min<uint32_t>(v0 + 4u, 255u));
            tex0[idx + 3] = 255u;

            const bool seam = (y % 16u == 0u) || (x % 32u == 0u);
            const uint8_t v1 = seam ? 120u : 184u;
            tex1[idx + 0] = v1;
            tex1[idx + 1] = static_cast<uint8_t>(v1 - 16u);
            tex1[idx + 2] = static_cast<uint8_t>(v1 - 36u);
            tex1[idx + 3] = 255u;
        }
    }

    std::string tex0Sha, tex1Sha;
    if (!writeFileHashed(root / "textures" / "tex_0.rgba8", tex0, tex0Sha) ||
        !writeFileHashed(root / "textures" / "tex_1.rgba8", tex1, tex1Sha)) {
        return false;
    }

    const uint32_t kTexTintFlags = rlscene_v1::kVertexFlagUseTexture | rlscene_v1::kVertexFlagUseColorLayer;
    const uint32_t kColorOnlyFlags = rlscene_v1::kVertexFlagUseColorLayer;

    // 2. Section 0: open-top dual-compartment enclosure (floor, back wall, outer side walls).
    // Open top allows overhead sun sweep in Phase 4 while Phases 0..3 keep sun disabled and seal +X via sec_1.
    std::vector<rlscene_v1::RlSceneVertex> sec0Verts;
    std::vector<uint32_t> sec0Idx;
    appendRlBoxLocal(sec0Verts, sec0Idx, {-6.0f, -0.5f, -4.5f}, {6.0f, 0.0f, 5.5f},
                     packRgba8(0.88f, 0.88f, 0.90f), 0u, 1u, kTexTintFlags, 0.88f);
    appendRlBoxLocal(sec0Verts, sec0Idx, {-6.0f, 0.0f, -4.5f}, {6.0f, 4.5f, -4.0f},
                     packRgba8(0.92f, 0.90f, 0.88f), 1u, 2u, kTexTintFlags, 0.82f);
    appendRlBoxLocal(sec0Verts, sec0Idx, {-6.0f, 0.0f, -4.0f}, {-5.5f, 4.5f, 4.5f},
                     packRgba8(0.86f, 0.86f, 0.88f), 0u, 3u, kTexTintFlags, 0.85f);
    appendRlBoxLocal(sec0Verts, sec0Idx, {5.5f, 0.0f, -4.0f}, {6.0f, 4.5f, 4.5f},
                     packRgba8(0.86f, 0.86f, 0.88f), 0u, 3u, kTexTintFlags, 0.85f);

    // 3. Section 1: solid 1-block-thick dividing wall x in [-0.5, 0.5], y in [0.0, 4.5], z in [-4.5, 5.5].
    std::vector<rlscene_v1::RlSceneVertex> sec1Verts;
    std::vector<uint32_t> sec1Idx;
    appendRlBoxLocal(sec1Verts, sec1Idx, {-0.5f, 0.0f, -4.5f}, {0.5f, 4.5f, 5.5f},
                     packRgba8(0.76f, 0.75f, 0.72f), 0u, 4u, kTexTintFlags, 0.84f);

    // 4. Section 2 (patched in for Phase 4): floating pillar casting an elevated penumbra across the floor.
    std::vector<rlscene_v1::RlSceneVertex> sec2Verts;
    std::vector<uint32_t> sec2Idx;
    appendRlBoxLocal(sec2Verts, sec2Idx, {-1.1f, 1.5f, -1.6f}, {1.1f, 3.6f, -0.2f},
                     packRgba8(0.32f, 0.34f, 0.38f), rlscene_v1::kInvalidTextureId, 5u, kColorOnlyFlags, 0.86f);

    const std::vector<uint8_t> sec0V = encodeVerts(sec0Verts);
    const std::vector<uint8_t> sec0I = encodeIdxs(sec0Idx);
    const std::vector<uint8_t> sec1V = encodeVerts(sec1Verts);
    const std::vector<uint8_t> sec1I = encodeIdxs(sec1Idx);
    const std::vector<uint8_t> sec2V = encodeVerts(sec2Verts);
    const std::vector<uint8_t> sec2I = encodeIdxs(sec2Idx);

    std::string sec0VSha, sec0ISha, sec1VSha, sec1ISha, sec2VSha, sec2ISha;
    if (!writeFileHashed(root / "meshes" / "sec_0_r0.vbuf", sec0V, sec0VSha) ||
        !writeFileHashed(root / "meshes" / "sec_0_r0.ibuf", sec0I, sec0ISha) ||
        !writeFileHashed(root / "meshes" / "sec_1_r0.vbuf", sec1V, sec1VSha) ||
        !writeFileHashed(root / "meshes" / "sec_1_r0.ibuf", sec1I, sec1ISha) ||
        !writeFileHashed(root / "meshes" / "sec_2_r0.vbuf", sec2V, sec2VSha) ||
        !writeFileHashed(root / "meshes" / "sec_2_r0.ibuf", sec2I, sec2ISha)) {
        return false;
    }

    // Phase boundaries: exact [0..14], [15..24], [25..34], [35..44], [45..59] for default 60 frames.
    const uint32_t fP1 = (numFrames == 60u) ? 15u : (numFrames * 15u) / 60u;
    const uint32_t fP2 = (numFrames == 60u) ? 25u : std::max(fP1 + 1u, (numFrames * 25u) / 60u);
    const uint32_t fP3 = (numFrames == 60u) ? 35u : std::max(fP2 + 1u, (numFrames * 35u) / 60u);
    const uint32_t fP4 = (numFrames == 60u) ? 45u : std::max(fP3 + 1u, (numFrames * 45u) / 60u);

    // 5. Camera records: stationary clear view covering both compartments & central floating pillar shadow.
    std::vector<uint8_t> framesBytes(static_cast<size_t>(numFrames) * rlscene_v1::kFrameRecordBytes);
    const glm::vec3 eyeLocal(0.0f, 3.2f, 8.6f);
    const glm::vec3 targetLocal(0.0f, 1.4f, -1.2f);
    const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), targetLocal - eyeLocal, glm::vec3(0.0f, 1.0f, 0.0f));
    const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    glm::mat4 projMat = glm::perspectiveRH_ZO(glm::radians(60.0f), aspect, 0.1f, 160.0f);
    projMat[1][1] *= -1.0f; // Vulkan top-left Y-down

    for (uint32_t f = 0; f < numFrames; ++f) {
        rlscene_v1::RlFrameRecord rec{};
        rec.frameIndex = f;
        rec.seed = 40801u + f;
        rec.width = kWidth;
        rec.height = kHeight;
        rec.cameraPos[0] = kOriginX + static_cast<double>(eyeLocal.x);
        rec.cameraPos[1] = kOriginY + static_cast<double>(eyeLocal.y);
        rec.cameraPos[2] = kOriginZ + static_cast<double>(eyeLocal.z);
        std::memcpy(rec.cameraViewMat, &viewMat[0][0], 16u * sizeof(float));
        std::memcpy(rec.cameraProjMat, &projMat[0][0], 16u * sizeof(float));
        rec.gameTime = static_cast<float>(f) / 60.0f;
        rec.rainGradient = 0.0f;
        rec.skyType = 0u;
        rec.exposure = 1.0f;
        rec.fogColor[0] = 0.0f;
        rec.fogColor[1] = 0.0f;
        rec.fogColor[2] = 0.0f;
        rec.fogColor[3] = 1.0f;
        rec.fogStart = 64.0f;
        rec.fogEnd = 160.0f;

        if (f >= fP4 && fP4 < numFrames) {
            const uint32_t span = std::max(numFrames - 1u - fP4, 1u);
            const float t = static_cast<float>(f - fP4) / static_cast<float>(span);
            const float azDeg = -32.0f + 64.0f * t;
            const glm::vec3 sDir = sunDirectionFromAngles(azDeg, 42.0f);
            rec.sunDirection[0] = sDir.x;
            rec.sunDirection[1] = sDir.y;
            rec.sunDirection[2] = sDir.z;
            rec.fogColor[0] = 0.45f;
            rec.fogColor[1] = 0.62f;
            rec.fogColor[2] = 0.85f;
            rec.flags = rlscene_v1::kFrameFlagSunEnabled;
        } else {
            rec.sunDirection[0] = 0.0f;
            rec.sunDirection[1] = 1.0f;
            rec.sunDirection[2] = 0.0f;
            rec.flags = 0u;
        }

        rlscene_v1::encodeRlFrameRecord(
            rec, framesBytes.data() + static_cast<size_t>(f) * rlscene_v1::kFrameRecordBytes);
    }

    std::string framesSha;
    if (!writeFileHashed(root / "cameras" / "frames.bin", framesBytes, framesSha)) {
        return false;
    }

    // 6. Phase 0: 4 static local lights in -X compartment (> maxLocalRays=2 so cache warms up lights #3 & #4).
    auto makeWorldLight = [&](uint64_t id,
                              double lx, double ly, double lz,
                              float r, float g, float b,
                              float range, float radius) -> RlLocalLight {
        RlLocalLight l{};
        l.id = id;
        l.position = {kOriginX + lx, kOriginY + ly, kOriginZ + lz};
        l.color = {r, g, b};
        l.range = range;
        l.radius = radius;
        l.kind = rlscene_v1::kLightKindBlockPoint;
        l.falloff = rlscene_v1::kLightFalloffFlame;
        l.flags = 0u;
        l.priorityBias = 1.0f;
        return l;
    };

    const std::vector<RlLocalLight> initialLights = {
        makeWorldLight(301ull, -4.2, 2.2, -2.8, 11.0f, 6.5f, 2.2f, 14.0f, 0.15f),
        makeWorldLight(302ull, -1.6, 2.2, -2.8, 2.2f, 7.5f, 11.0f, 14.0f, 0.15f),
        makeWorldLight(303ull, -4.0, 1.8, 0.2, 2.5f, 10.5f, 3.5f, 14.0f, 0.15f),
        makeWorldLight(304ull, -1.8, 1.8, 0.2, 10.0f, 2.8f, 8.5f, 14.0f, 0.15f),
    };

    // 7. Build events.jsonl timeline with strictly monotonic (frame, seq) and pure numeric fields.
    std::ostringstream evStream;
    auto emitEv = [&](uint32_t frame, uint32_t seq, const std::string &op, nlohmann::json body) {
        body["frame"] = frame;
        body["seq"] = seq;
        body["op"] = op;
        evStream << body.dump() << "\n";
    };

    // Phase 1: continuous per-frame motion of Light #3 (id=303) to exercise sourceEpochLo invalidation.
    if (fP1 < fP2 && fP1 < numFrames) {
        const uint32_t endP1 = std::min(fP2, numFrames);
        const uint32_t steps = std::max(endP1 - fP1, 1u);
        for (uint32_t f = fP1; f < endP1; ++f) {
            const double t = static_cast<double>(f - fP1 + 1u) / static_cast<double>(steps);
            const double lx = -4.0 + 2.4 * t;
            const double ly = 1.8 + 0.7 * t;
            const double lz = 0.2 - 2.7 * t;
            emitEv(f, 0u, "light.upsert", toRlLocalLightJson(
                makeWorldLight(303ull, lx, ly, lz, 2.5f, 10.5f, 3.5f, 14.0f, 0.15f)));
        }
    }

    // Phase 2: open dividing wall (section.remove) -> sceneVersion bump, immediate first-frame illumination.
    if (fP2 < numFrames) {
        emitEv(fP2, 0u, "section.remove", nlohmann::json{{"id", "sec_1"}});
    }

    // Phase 3: close dividing wall (section.patch) -> sceneVersion bump, immediate first-frame 0.0000 dark room.
    if (fP3 < numFrames) {
        emitEv(fP3, 0u, "section.patch", nlohmann::json{
            {"id", "sec_1"},
            {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
            {"vertexBuffer", "sec_1_r0_vbuf"},
            {"indexBuffer", "sec_1_r0_ibuf"},
            {"revision", 1u},
            {"alphaMode", rlscene_v1::kAlphaModeOpaque},
        });
    }

    // Phase 4: remove local lights & divider wall, add floating pillar sec_2, enable sweeping sun.
    if (fP4 < numFrames) {
        uint32_t seq = 0u;
        emitEv(fP4, seq++, "light.remove", nlohmann::json{{"id", 301ull}});
        emitEv(fP4, seq++, "light.remove", nlohmann::json{{"id", 302ull}});
        emitEv(fP4, seq++, "light.remove", nlohmann::json{{"id", 303ull}});
        emitEv(fP4, seq++, "light.remove", nlohmann::json{{"id", 304ull}});
        emitEv(fP4, seq++, "section.remove", nlohmann::json{{"id", "sec_1"}});
        emitEv(fP4, seq++, "section.patch", nlohmann::json{
            {"id", "sec_2"},
            {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
            {"vertexBuffer", "sec_2_r0_vbuf"},
            {"indexBuffer", "sec_2_r0_ibuf"},
            {"revision", 0u},
            {"alphaMode", rlscene_v1::kAlphaModeOpaque},
        });
        emitEv(fP4, seq++, "weather.set", nlohmann::json{{"sunEnabled", true}});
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

    nlohmann::json lightsJson = nlohmann::json::array();
    for (const auto &l : initialLights) {
        lightsJson.push_back(toRlLocalLightJson(l));
    }

    nlohmann::json manifest{
        {"schema", rlscene_v1::kSchema},
        {"majorVersion", rlscene_v1::kMajorVersion},
        {"id", rlscene_v1::sanitizeSceneId("synth-cache-" + std::to_string(numFrames) + "f")},
        {"source", {
            {"kind", "procedural"},
            {"generator", "renderlab_m4b_fixture"},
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
            {"seed", 40801u},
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
        {"lights", lightsJson},
        {"buffers", nlohmann::json::array({
            makeBufJson("cameras_frames", "cameras/frames.bin", "frame_records", "rl_frame_record_v1",
                        rlscene_v1::kFrameRecordBytes, numFrames, framesBytes.size(), framesSha),
            makeBufJson("tex_0", "textures/tex_0.rgba8", "texture", "rgba8_srgb",
                        4u, static_cast<uint64_t>(kTexDim) * kTexDim, tex0.size(), tex0Sha),
            makeBufJson("tex_1", "textures/tex_1.rgba8", "texture", "rgba8_srgb",
                        4u, static_cast<uint64_t>(kTexDim) * kTexDim, tex1.size(), tex1Sha),
            makeBufJson("sec_0_r0_vbuf", "meshes/sec_0_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, sec0Verts.size(), sec0V.size(), sec0VSha),
            makeBufJson("sec_0_r0_ibuf", "meshes/sec_0_r0.ibuf", "index", "uint32",
                        4u, sec0Idx.size(), sec0I.size(), sec0ISha),
            makeBufJson("sec_1_r0_vbuf", "meshes/sec_1_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, sec1Verts.size(), sec1V.size(), sec1VSha),
            makeBufJson("sec_1_r0_ibuf", "meshes/sec_1_r0.ibuf", "index", "uint32",
                        4u, sec1Idx.size(), sec1I.size(), sec1ISha),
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
                {"vertexBuffer", "sec_1_r0_vbuf"},
                {"indexBuffer", "sec_1_r0_ibuf"},
                {"vertexCount", sec1Verts.size()},
                {"indexCount", sec1Idx.size()},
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

bool generateLocalLightDiagFixture(const std::string &outDir,
                                   const std::string &scenario,
                                   uint32_t lightCount,
                                   uint32_t numFrames,
                                   std::string &errorOut) {
    namespace fs = std::filesystem;
    if (outDir.empty() || numFrames == 0u || numFrames > 10000u) {
        errorOut = "Invalid local-light-diag fixture parameters (outDir empty or numFrames out of [1, 10000]).";
        return false;
    }
    if (scenario != "equal" && scenario != "front6-occluded" &&
        scenario != "global-cap" && scenario != "soft-penumbra" &&
        scenario != "all-occluded") {
        errorOut = "Unknown local-light-diag scenario '" + scenario +
                   "'. Supported: equal, front6-occluded, global-cap, soft-penumbra, all-occluded.";
        return false;
    }
    if ((scenario == "equal" || scenario == "all-occluded") && (lightCount < 1u || lightCount > 2048u)) {
        errorOut = "Scenario '" + scenario + "' requires lightCount in [1, 2048].";
        return false;
    }
    if (scenario == "global-cap" && (lightCount < 2u || lightCount > 2048u)) {
        errorOut = "Scenario 'global-cap' requires lightCount in [2, 2048].";
        return false;
    }

    const fs::path root(outDir);
    std::error_code ec;
    fs::create_directories(root / "cameras", ec);
    fs::create_directories(root / "meshes", ec);
    fs::create_directories(root / "textures", ec);
    if (ec) {
        errorOut = "Failed to create local-light-diag directories: " + ec.message();
        return false;
    }

    auto packRgba8Byte = [](uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255u) -> uint32_t {
        return static_cast<uint32_t>(r) |
               (static_cast<uint32_t>(g) << 8u) |
               (static_cast<uint32_t>(b) << 16u) |
               (static_cast<uint32_t>(a) << 24u);
    };

    auto appendRlBoxLocal = [](std::vector<rlscene_v1::RlSceneVertex> &verts,
                               std::vector<uint32_t> &indices,
                               glm::vec3 pMin,
                               glm::vec3 pMax,
                               uint32_t colorRgba8,
                               uint32_t materialId,
                               float roughness) {
        auto addFace = [&](glm::vec3 p0, glm::vec3 p1, glm::vec3 p2, glm::vec3 p3, glm::vec3 n) {
            const uint32_t base = static_cast<uint32_t>(verts.size());
            const glm::vec3 pts[4] = {p0, p1, p2, p3};
            for (int i = 0; i < 4; ++i) {
                rlscene_v1::RlSceneVertex v{};
                v.pos[0] = pts[i].x;
                v.pos[1] = pts[i].y;
                v.pos[2] = pts[i].z;
                v.normal[0] = n.x;
                v.normal[1] = n.y;
                v.normal[2] = n.z;
                v.uv[0] = 0.0f;
                v.uv[1] = 0.0f;
                v.colorRgba8 = colorRgba8;
                v.textureId = rlscene_v1::kInvalidTextureId;
                v.materialId = materialId;
                v.packedFlags = rlscene_v1::kVertexFlagUseColorLayer;
                v.roughness = roughness;
                v.emission = 0.0f;
                v.lightUvPacked = 0x000F0000u;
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
        addFace({x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, {0.0f, 0.0f, 1.0f});
        addFace({x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {0.0f, 0.0f, -1.0f});
        addFace({x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {1.0f, 0.0f, 0.0f});
        addFace({x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1.0f, 0.0f, 0.0f});
        addFace({x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, {0.0f, 1.0f, 0.0f});
        addFace({x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0.0f, -1.0f, 0.0f});
    };

    auto writeFileHashed = [&](const fs::path &p, const std::vector<uint8_t> &bytes, std::string &shaOut) -> bool {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            errorOut = "Failed to open file for writing: " + p.string();
            return false;
        }
        if (!bytes.empty()) {
            ofs.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        if (!ofs.good()) {
            errorOut = "Failed while writing file: " + p.string();
            return false;
        }
        shaOut = rlscene_v1::InlineSha256::hashBytesHex(bytes.data(), bytes.size());
        return true;
    };

    auto encodeVerts = [](const std::vector<rlscene_v1::RlSceneVertex> &verts) {
        std::vector<uint8_t> out(verts.size() * rlscene_v1::kVertexStrideBytes);
        for (size_t i = 0; i < verts.size(); ++i) {
            rlscene_v1::encodeRlSceneVertex(verts[i], out.data() + i * rlscene_v1::kVertexStrideBytes);
        }
        return out;
    };
    auto encodeIdxs = [](const std::vector<uint32_t> &indices) {
        std::vector<uint8_t> out(indices.size() * 4u);
        for (size_t i = 0; i < indices.size(); ++i) {
            rlscene_v1::detail::writeU32LE(out.data() + i * 4u, indices[i]);
        }
        return out;
    };

    constexpr uint32_t kWidth = 1280u;
    constexpr uint32_t kHeight = 720u;
    constexpr double kOriginX = 2048.0;
    constexpr double kOriginY = 64.0;
    constexpr double kOriginZ = -2048.0;

    // Exact UNORM8 albedo = 204/255 = 0.8 and exact FP16 roughness = 0.875 for analytical precision.
    const uint32_t kWallColor = packRgba8Byte(204u, 204u, 204u);
    const uint32_t kBlockerColor = packRgba8Byte(64u, 64u, 72u);
    constexpr float kWallRoughness = 0.875f;

    std::vector<rlscene_v1::RlSceneVertex> verts;
    std::vector<uint32_t> idxs;
    glm::vec3 eyeLocal(0.0f, 2.0f, 4.0f);
    glm::vec3 targetLocal(0.0f, 2.0f, -4.0f);
    std::vector<RlLocalLight> initialLights;

    auto makeWorldLight = [&](uint64_t id,
                              double lx, double ly, double lz,
                              float r, float g, float b,
                              float range, float radius,
                              uint32_t falloff = rlscene_v1::kLightFalloffFlame) -> RlLocalLight {
        RlLocalLight l{};
        l.id = id;
        l.position = {kOriginX + lx, kOriginY + ly, kOriginZ + lz};
        l.color = {r, g, b};
        l.range = range;
        l.radius = radius;
        l.kind = rlscene_v1::kLightKindBlockPoint;
        l.falloff = falloff;
        l.flags = 0u;
        l.priorityBias = 1.0f;
        return l;
    };

    if (scenario == "equal") {
        // Flat receiving wall at z = -4.0 (normal +Z). Center pixel hits exact (0, 2, -4).
        appendRlBoxLocal(verts, idxs, {-10.0f, -4.0f, -4.5f}, {10.0f, 8.0f, -4.0f}, kWallColor, 1u, kWallRoughness);

        // N equal-contribution lights on a symmetric circle of radius 1.8 in plane z = -2.0.
        // Every light has identical distance sqrt(1.8^2 + 2.0^2), identical NdotL, identical NdotH/VdotH at (0, 2, -4).
        constexpr double kRingR = 1.8;
        constexpr double kTwoPi = 6.2831853071795864769;
        initialLights.reserve(lightCount);
        for (uint32_t i = 0; i < lightCount; ++i) {
            const double angle = kTwoPi * static_cast<double>(i) / static_cast<double>(lightCount);
            const double lx = kRingR * std::cos(angle);
            const double ly = 2.0 + kRingR * std::sin(angle);
            initialLights.push_back(makeWorldLight(1001ull + i, lx, ly, -2.0, 6.0f, 5.0f, 4.0f, 16.0f, 0.10f));
        }
    } else if (scenario == "front6-occluded") {
        // Receiving wall at z = -4.0 + solid 1-block-thick opaque partition wall at x in [-2.2, -1.2], z in [-4.0, 0.5].
        appendRlBoxLocal(verts, idxs, {-10.0f, -4.0f, -4.5f}, {10.0f, 8.0f, -4.0f}, kWallColor, 1u, kWallRoughness);
        appendRlBoxLocal(verts, idxs, {-2.2f, -2.0f, -4.0f}, {-1.2f, 6.0f, 0.5f}, kBlockerColor, 2u, 0.875f);

        // Top 6 bright lights placed strictly behind the opaque partition wall (100% occluded from center (0, 2, -4)).
        for (uint32_t i = 0; i < 6u; ++i) {
            const double ly = 1.0 + 0.4 * static_cast<double>(i);
            initialLights.push_back(makeWorldLight(2001ull + i, -2.8, ly, -2.0, 12.0f, 10.0f, 8.0f, 16.0f, 0.10f));
        }
        // 7th weaker light placed on the unobstructed +X side: visible at center (0, 2, -4), rank 6 in cluster.
        initialLights.push_back(makeWorldLight(2007ull, 2.8, 2.0, -2.0, 5.0f, 6.0f, 7.0f, 16.0f, 0.10f));
    } else if (scenario == "global-cap") {
        // Receiving wall at z = -6.0; camera at (0, 2, 8) looking at (0, 2, -6).
        eyeLocal = glm::vec3(0.0f, 2.0f, 8.0f);
        targetLocal = glm::vec3(0.0f, 2.0f, -6.0f);
        appendRlBoxLocal(verts, idxs, {-12.0f, -4.0f, -6.5f}, {12.0f, 8.0f, -6.0f}, kWallColor, 1u, kWallRoughness);

        // (lightCount - 1) near-camera decoy lights inside frustum with high rankScore (close to camera)
        // and short range = 2.0 so they never reach the back wall at z = -6.0.
        const uint32_t decoyCount = lightCount - 1u;
        initialLights.reserve(lightCount);
        for (uint32_t i = 0; i < decoyCount; ++i) {
            const uint32_t ix = i % 16u;
            const uint32_t iy = (i / 16u) % 16u;
            const uint32_t iz = i / 256u;
            const double lx = -1.2 + 2.4 * (static_cast<double>(ix) / 15.0);
            const double ly = 1.4 + 1.2 * (static_cast<double>(iy) / 15.0);
            const double lz = 4.0 + 1.8 * (static_cast<double>(iz) / 7.0);
            initialLights.push_back(makeWorldLight(10001ull + i, lx, ly, lz, 12.0f, 10.0f, 8.0f, 2.0f, 0.10f));
        }
        // Sole visible back-wall light: distance 12 blocks from camera (lower CPU rankScore than all decoys).
        initialLights.push_back(makeWorldLight(500001ull, 0.0, 2.0, -4.0, 10.0f, 8.0f, 5.0f, 12.0f, 0.10f));
    } else if (scenario == "soft-penumbra") {
        // Receiving wall at z = -4.0, off-axis area light at (2.8, 2.2, -1.2), blocker at x in [0.8, 1.4], z in [-3.0, -2.2].
        // Shadow edge projects straight across x = 0 (center of wall) with a wide smooth penumbra.
        appendRlBoxLocal(verts, idxs, {-10.0f, -4.0f, -4.5f}, {10.0f, 8.0f, -4.0f}, kWallColor, 1u, kWallRoughness);
        appendRlBoxLocal(verts, idxs, {0.8f, 0.2f, -3.0f}, {1.4f, 3.8f, -2.2f}, kBlockerColor, 2u, 0.875f);
        initialLights.push_back(makeWorldLight(3001ull, 2.8, 2.2, -1.2, 16.0f, 13.0f, 9.0f, 18.0f, 0.25f,
                                               rlscene_v1::kLightFalloffInvSq));
    } else if (scenario == "all-occluded") {
        // Full-screen receiving wall at z = -4.0 (normal +Z) and a full-extent 1-block-thick solid opaque wall
        // strictly behind the camera at z in [5.0, 6.0]. All lights sit at z = 7.0 (in front of receiving wall so
        // NdotL > 0 and candCount == lightCount == 8 > 4 across the entire frame, while 100% occluded by the solid wall).
        appendRlBoxLocal(verts, idxs, {-10.0f, -4.0f, -4.5f}, {10.0f, 8.0f, -4.0f}, kWallColor, 1u, kWallRoughness);
        appendRlBoxLocal(verts, idxs, {-30.0f, -24.0f, 5.0f}, {30.0f, 28.0f, 6.0f}, kBlockerColor, 2u, 0.875f);

        constexpr double kRingR = 1.5;
        constexpr double kTwoPi = 6.2831853071795864769;
        initialLights.reserve(lightCount);
        for (uint32_t i = 0; i < lightCount; ++i) {
            const double angle = kTwoPi * static_cast<double>(i) / static_cast<double>(lightCount);
            const double lx = kRingR * std::cos(angle);
            const double ly = 2.0 + kRingR * std::sin(angle);
            const float scale = std::max(1.0f - 0.1f * static_cast<float>(i), 0.25f);
            initialLights.push_back(makeWorldLight(4001ull + i, lx, ly, 7.0,
                                                   16.0f * scale, 14.0f * scale, 12.0f * scale, 24.0f, 0.10f));
        }
    }

    const std::vector<uint8_t> secV = encodeVerts(verts);
    const std::vector<uint8_t> secI = encodeIdxs(idxs);
    std::string secVSha, secISha;
    if (!writeFileHashed(root / "meshes" / "sec_0_r0.vbuf", secV, secVSha) ||
        !writeFileHashed(root / "meshes" / "sec_0_r0.ibuf", secI, secISha)) {
        return false;
    }

    std::vector<uint8_t> framesBytes(static_cast<size_t>(numFrames) * rlscene_v1::kFrameRecordBytes);
    const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), targetLocal - eyeLocal, glm::vec3(0.0f, 1.0f, 0.0f));
    const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
    glm::mat4 projMat = glm::perspectiveRH_ZO(glm::radians(60.0f), aspect, 0.1f, 160.0f);
    projMat[1][1] *= -1.0f;

    for (uint32_t f = 0; f < numFrames; ++f) {
        rlscene_v1::RlFrameRecord rec{};
        rec.frameIndex = f;
        rec.seed = 70101u + f;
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
        rec.flags = 0u; // Sun disabled to isolate local direct lighting.
        rlscene_v1::encodeRlFrameRecord(
            rec, framesBytes.data() + static_cast<size_t>(f) * rlscene_v1::kFrameRecordBytes);
    }

    std::string framesSha;
    if (!writeFileHashed(root / "cameras" / "frames.bin", framesBytes, framesSha)) {
        return false;
    }

    {
        std::ofstream efs(root / "events.jsonl", std::ios::binary | std::ios::trunc);
        if (!efs.is_open()) {
            errorOut = "Failed to create empty events.jsonl.";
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

    nlohmann::json lightsJson = nlohmann::json::array();
    for (const auto &l : initialLights) {
        lightsJson.push_back(toRlLocalLightJson(l));
    }

    const std::string sceneId = rlscene_v1::sanitizeSceneId(
        "p0-1-" + scenario + "-" + std::to_string(initialLights.size()) + "L-" + std::to_string(numFrames) + "f");
    nlohmann::json manifest{
        {"schema", rlscene_v1::kSchema},
        {"majorVersion", rlscene_v1::kMajorVersion},
        {"id", sceneId},
        {"source", {
            {"kind", "procedural"},
            {"generator", "renderlab_local_light_diag"},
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
            {"seed", 70101u},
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
        {"lights", lightsJson},
        {"buffers", nlohmann::json::array({
            makeBufJson("cameras_frames", "cameras/frames.bin", "frame_records", "rl_frame_record_v1",
                        rlscene_v1::kFrameRecordBytes, numFrames, framesBytes.size(), framesSha),
            makeBufJson("sec_0_r0_vbuf", "meshes/sec_0_r0.vbuf", "vertex", "rl_scene_vertex_v1",
                        rlscene_v1::kVertexStrideBytes, verts.size(), secV.size(), secVSha),
            makeBufJson("sec_0_r0_ibuf", "meshes/sec_0_r0.ibuf", "index", "uint32",
                        4u, idxs.size(), secI.size(), secISha),
        })},
        {"textures", nlohmann::json::array()},
        {"sections", nlohmann::json::array({
            {
                {"id", "sec_0"},
                {"originBlocks", {kOriginX, kOriginY, kOriginZ}},
                {"vertexBuffer", "sec_0_r0_vbuf"},
                {"indexBuffer", "sec_0_r0_ibuf"},
                {"vertexCount", verts.size()},
                {"indexCount", idxs.size()},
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

} // namespace hybrid_core
