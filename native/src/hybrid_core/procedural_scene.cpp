#include "hybrid_core/procedural_scene.hpp"

#include "hybrid_core/frame_contract.hpp"
#include "hybrid_core/local_light_contract.hpp"

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>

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
        params.debugView = val;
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
            return true;
        } catch (...) {
            errorOut = "Invalid integer for local_light.max_rays: '" + val + "'.";
            return false;
        }
    }

    errorOut = "Unknown config parameter key: '" + key + "'.";
    return false;
}

bool loadSceneParamsJsonFile(const std::string &jsonPath,
                             HybridSceneParams &params,
                             std::string &errorOut) {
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
        {"local_light.max_rays", params.maxLocalRaysPerPx},
    };
}

} // namespace hybrid_core
