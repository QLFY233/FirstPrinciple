#pragma once

#include <glm/glm.hpp>

#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>

namespace hybrid_core {

// Sun shadow mode for Radiante Hybrid lighting (matches hybrid.yaml / hybrid_lighting.glsl).
enum class HybridSunShadowMode : uint32_t {
    Off = 0u,
    RayQuery = 1u,
    Simple = 2u,
};

// Runtime debug visualizations for Radiante Hybrid lighting (matches hybrid.yaml / hybrid_lighting.glsl).
enum class HybridDebugView : uint32_t {
    Off = 0u,
    Albedo = 1u,
    Normal = 2u,
    Depth = 3u,
    SunVis = 4u,
    Motion = 5u,
    MaterialId = 6u,
    LocalLight = 7u,
    ClusterDensity = 8u,
    Indirect = 9u,
    Probes = 10u,
    SkyAssist = 11u,
};

inline bool parseHybridSunShadowMode(std::string_view text, HybridSunShadowMode &out) noexcept {
    if (text == "ray_query") {
        out = HybridSunShadowMode::RayQuery;
        return true;
    }
    if (text == "simple") {
        out = HybridSunShadowMode::Simple;
        return true;
    }
    if (text == "off") {
        out = HybridSunShadowMode::Off;
        return true;
    }
    return false;
}

inline std::string_view hybridSunShadowModeName(HybridSunShadowMode mode) noexcept {
    switch (mode) {
        case HybridSunShadowMode::Off: return "off";
        case HybridSunShadowMode::RayQuery: return "ray_query";
        case HybridSunShadowMode::Simple: return "simple";
    }
    return "ray_query";
}

inline bool parseHybridDebugView(std::string_view text, HybridDebugView &out) noexcept {
    if (text == "off") {
        out = HybridDebugView::Off;
        return true;
    }
    if (text == "albedo") {
        out = HybridDebugView::Albedo;
        return true;
    }
    if (text == "normal") {
        out = HybridDebugView::Normal;
        return true;
    }
    if (text == "depth") {
        out = HybridDebugView::Depth;
        return true;
    }
    if (text == "sun_vis") {
        out = HybridDebugView::SunVis;
        return true;
    }
    if (text == "motion") {
        out = HybridDebugView::Motion;
        return true;
    }
    if (text == "material_id") {
        out = HybridDebugView::MaterialId;
        return true;
    }
    if (text == "local_light") {
        out = HybridDebugView::LocalLight;
        return true;
    }
    if (text == "cluster_density") {
        out = HybridDebugView::ClusterDensity;
        return true;
    }
    if (text == "indirect" || text == "probes") {
        out = text == "indirect" ? HybridDebugView::Indirect : HybridDebugView::Probes;
        return true;
    }
    if (text == "sky_assist") {
        out = HybridDebugView::SkyAssist;
        return true;
    }
    return false;
}

inline std::string_view hybridDebugViewName(HybridDebugView view) noexcept {
    switch (view) {
        case HybridDebugView::Off: return "off";
        case HybridDebugView::Albedo: return "albedo";
        case HybridDebugView::Normal: return "normal";
        case HybridDebugView::Depth: return "depth";
        case HybridDebugView::SunVis: return "sun_vis";
        case HybridDebugView::Motion: return "motion";
        case HybridDebugView::MaterialId: return "material_id";
        case HybridDebugView::LocalLight: return "local_light";
        case HybridDebugView::ClusterDensity: return "cluster_density";
        case HybridDebugView::Indirect: return "indirect";
        case HybridDebugView::Probes: return "probes";
        case HybridDebugView::SkyAssist: return "sky_assist";
    }
    return "off";
}

// RadianteRenderer.toRendererView left-multiplies Minecraft's right-handed -Z view matrix by diag(-1, 1, -1)
// so upstream ray tracing view space looks down +Z. Left-multiplying again by diag(-1, 1, -1) restores the
// standard -Z view matrix expected by Vulkan rasterization and RenderLab offline replay.
inline glm::mat4 undoRadianteViewFlip(const glm::mat4 &radianteView) noexcept {
    glm::mat4 out = radianteView;
    for (int col = 0; col < 4; ++col) {
        out[col][0] = -out[col][0];
        out[col][2] = -out[col][2];
    }
    return out;
}

// Normalizes Radiante's WorldUBO.cameraProjMat (glToVulkan * mcProj) into a standard Vulkan [0, 1] forward-Z
// projection matrix (near -> 0.0, far -> 1.0) suitable for LESS_OR_EQUAL depth testing:
// Minecraft 26.4's Vulkan RenderPearl projection is reverse-Z [1..0] (P_mc[3][2] = +nf/(f-n) > 0, P_mc[2][3] = -1),
// so after Buffers::setAndUploadWorldUniformBuffer applies glToVulkan (z' = 0.5*z + 0.5*w), WorldUBO.cameraProjMat
// maps near -> 1.0 and far -> 0.5 (P[3][2] > 0). Remapping row2' = 2*row3 - 2*row2 restores full-range forward-Z
// [0, 1], while leaving already forward-Z projections (P[3][2] <= 0) unchanged.
inline glm::mat4 normalizeVulkanForwardZProj(const glm::mat4 &proj) noexcept {
    if (proj[2][3] < 0.0f && proj[3][2] > 0.0f) {
        glm::mat4 out = proj;
        for (int col = 0; col < 4; ++col) {
            out[col][2] = 2.0f * proj[col][3] - 2.0f * proj[col][2];
        }
        return out;
    }
    return proj;
}

// Normalizes a Vulkan projection matrix into full-range Vulkan [1, 0] reverse-Z
// (near -> 1.0, far -> 0.0) suitable for GREATER_OR_EQUAL depth testing and clear = 0.0:
//   1. Vulkan forward-Z [0, 1] (e.g. .rlscene v1 or glm::perspectiveRH_ZO: P[2][3] < 0, P[3][2] < 0):
//      remaps row2' = row3 - row2 (z_rev = 1 - z_fwd).
//   2. Minecraft 26.4 reverse-Z [1, 0] passed through Buffers's glToVulkan (z' = 0.5*z + 0.5*w, mapping
//      near -> 1.0 and far -> 0.5: P[2][3] < 0, P[3][2] > 0, P[2][2] < 0):
//      remaps row2' = 2*row2 - row3 (exact inverse of glToVulkan's Z transform, preserving both finite
//      and infinite far planes).
//   3. Already Vulkan reverse-Z [1, 0] (finite P[2][2] > 0 or infinite P[2][2] == 0, with P[3][2] > 0):
//      returned unchanged (idempotent).
inline glm::mat4 normalizeVulkanReverseZProj(const glm::mat4 &proj) noexcept {
    if (proj[2][3] < 0.0f) {
        if (proj[3][2] < 0.0f) {
            glm::mat4 out = proj;
            for (int col = 0; col < 4; ++col) {
                out[col][2] = proj[col][3] - proj[col][2];
            }
            return out;
        }
        if (proj[3][2] > 0.0f && proj[2][2] < 0.0f) {
            glm::mat4 out = proj;
            for (int col = 0; col < 4; ++col) {
                out[col][2] = 2.0f * proj[col][2] - proj[col][3];
            }
            return out;
        }
    }
    return proj;
}

// Negates clip-space Y (row 1) of a projection matrix. Used by in-game HybridModule because
// Radiante's internal image2D targets (and Minecraft's framebuffer handoff) place pixel.y = 0 at
// the bottom of the screen (OpenGL Y-up), whereas RenderLab's offscreen PNG output places y = 0
// at the top of the screen (Vulkan Y-down).
inline glm::mat4 flipProjectionY(const glm::mat4 &proj) noexcept {
    glm::mat4 out = proj;
    for (int col = 0; col < 4; ++col) {
        out[col][1] = -out[col][1];
    }
    return out;
}

// Applies Minecraft's first-person hand FOV ratio (WorldUBO.handFovScale = tan(hudFov/2) / tan(worldFov/2))
// to a projection matrix by dividing clip XY (rows 0 and 1) by handFovScale before sub-pixel jitter,
// keeping held items at Minecraft's fixed 70-degree HUD FOV regardless of the world FOV setting.
inline glm::mat4 applyHandFovScale(const glm::mat4 &proj, float handFovScale) noexcept {
    if (!std::isfinite(handFovScale) || handFovScale <= 1e-4f || std::fabs(handFovScale - 1.0f) < 1e-6f) {
        return proj;
    }
    const float invScale = 1.0f / handFovScale;
    glm::mat4 out = proj;
    for (int col = 0; col < 4; ++col) {
        out[col][0] *= invScale;
        out[col][1] *= invScale;
    }
    return out;
}

// Applies sub-pixel Halton jitter (in pixels, matching WorldUBO.cameraJitter) to a Vulkan projection matrix.
// Upstream raygen samples at pixelCenter = pixel + 0.5 + cameraJitter, so rasterization shifts clip XY by
// (-2*jitter.x/width, -2*jitter.y/height) * w so pixel center (pixel + 0.5) samples the identical sub-pixel ray.
inline glm::mat4 applyVulkanPixelJitter(const glm::mat4 &proj,
                                        const glm::vec2 &jitterPx,
                                        uint32_t width,
                                        uint32_t height) noexcept {
    if (width == 0u || height == 0u) return proj;
    if (jitterPx.x == 0.0f && jitterPx.y == 0.0f) return proj;

    const float tx = -2.0f * jitterPx.x / static_cast<float>(width);
    const float ty = -2.0f * jitterPx.y / static_cast<float>(height);

    glm::mat4 out = proj;
    for (int col = 0; col < 4; ++col) {
        out[col][0] += tx * proj[col][3];
        out[col][1] += ty * proj[col][3];
    }
    return out;
}

// Six-plane view frustum extracted directly from a Vulkan clip-space (0 <= z <= w) view-projection matrix.
// Each plane (a, b, c, d) satisfies a*x + b*y + c*z + d >= 0 for points inside the frustum.
struct HybridFrustum {
    std::array<glm::vec4, 6> planes{};

    static HybridFrustum extractVulkan(const glm::mat4 &viewProj) noexcept {
        auto row = [&](int r) noexcept {
            return glm::vec4(viewProj[0][r], viewProj[1][r], viewProj[2][r], viewProj[3][r]);
        };
        const glm::vec4 r0 = row(0);
        const glm::vec4 r1 = row(1);
        const glm::vec4 r2 = row(2);
        const glm::vec4 r3 = row(3);

        HybridFrustum f{};
        f.planes[0] = r3 + r0; // Left:   x >= -w
        f.planes[1] = r3 - r0; // Right:  x <= +w
        f.planes[2] = r3 + r1; // Bottom: y >= -w
        f.planes[3] = r3 - r1; // Top:    y <= +w
        f.planes[4] = r2;      // Clip z >= 0 (Near in forward-Z, Far in reverse-Z; degenerate for infinite far)
        f.planes[5] = r3 - r2; // Clip z <= w (Far in forward-Z, Near in reverse-Z)

        for (glm::vec4 &p : f.planes) {
            const float len = std::sqrt(p.x * p.x + p.y * p.y + p.z * p.z);
            if (std::isfinite(len) && len > 1e-8f) {
                p /= len;
            } else {
                // Degenerate plane: keep conservative so nothing is falsely culled.
                p = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
            }
        }
        return f;
    }

    bool intersectsAabb(const glm::vec3 &minCorner, const glm::vec3 &maxCorner) const noexcept {
        for (const glm::vec4 &p : planes) {
            const float px = (p.x >= 0.0f) ? maxCorner.x : minCorner.x;
            const float py = (p.y >= 0.0f) ? maxCorner.y : minCorner.y;
            const float pz = (p.z >= 0.0f) ? maxCorner.z : minCorner.z;
            if (p.x * px + p.y * py + p.z * pz + p.w < 0.0f) {
                return false;
            }
        }
        return true;
    }

    bool intersectsSphere(const glm::vec3 &center, float radius) const noexcept {
        const float r = (std::isfinite(radius) && radius > 0.0f) ? radius : 0.0f;
        for (const glm::vec4 &p : planes) {
            if (p.x * center.x + p.y * center.y + p.z * center.z + p.w < -r) {
                return false;
            }
        }
        return true;
    }
};

} // namespace hybrid_core
