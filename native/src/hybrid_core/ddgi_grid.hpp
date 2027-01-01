#pragma once

#include <glm/glm.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace hybrid_core {

// Mirror common/ddgi_grid.glsl. Local grid indices map to persistent physical
// slots. Each slot has two banks, so updating a subset never copies the atlas.
class DdgiGrid {
  public:
    static constexpr int width = 24, height = 12, depth = 24;
    static constexpr uint32_t count = width * height * depth;
    static constexpr uint32_t budget = 2048;
    static constexpr uint32_t previousEnvironment = 1u << 30;
    static constexpr uint32_t previousLocal = 1u << 31;
    static constexpr uint32_t bankMask = previousEnvironment - 1u;
    static_assert(4u * count <= bankMask);
    static constexpr uint32_t probeBytes = 16 + 2 * 36 * 8 + 196 * 4;
    struct Frame {
        glm::vec4 origin[2]; // position of first probe relative to camera, spacing
        glm::uvec2 lookup[2 * count]; // physical bank index, accumulated updates (0 invalid)
        uint32_t work[budget]; // logical index for each compute workgroup
        uint32_t localSamples[2 * count]; // zero suppresses all old local-light energy at resolve
        uint32_t previous[2 * count]; // pre-update bank + separate environment/local validity bits
        glm::uvec4 options; // x = diffuse feedback enabled
    };
    static_assert(sizeof(Frame) == 48 + count * 32 + budget * 4);

    DdgiGrid() : slots(2 * count), candidates(count) {}

    void schedule(glm::dvec3 camera, bool reset, Frame &out, bool resetLocal = false, bool feedback = false) {
        ++tick;
        out.options = glm::uvec4(feedback ? 1u : 0u, 0u, 0u, 0u);
        if (reset) std::fill(slots.begin(), slots.end(), Slot{});
        for (int level = 0; level < 2; ++level) {
            const int spacing = level == 0 ? 1 : 4;
            const glm::ivec3 first = glm::ivec3(glm::floor(camera / double(spacing))) -
                                     glm::ivec3(width / 2, height / 2, depth / 2);
            const glm::dvec3 start = glm::dvec3(first) * double(spacing) + 0.5 - camera;
            out.origin[level] = glm::vec4(glm::vec3(start), float(spacing));
            uint32_t i = 0;
            bool pendingLocalRefresh = false;
            for (int z = 0; z < depth; ++z) {
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x, ++i) {
                        const glm::ivec3 cell = first + glm::ivec3(x, y, z);
                        const uint32_t id = level * count + wrap(cell.x, width) +
                            width * (wrap(cell.y, height) + height * wrap(cell.z, depth));
                        auto &slot = slots[id];
                        if (slot.cell != cell) slot = Slot{cell};
                        if (resetLocal) slot.localSamples = 0;
                        const uint32_t logical = level * count + i;
                        out.lookup[logical] = glm::uvec2(id * 2 + (slot.samples & 1u), slot.samples);
                        out.localSamples[logical] = slot.localSamples;
                        // Snapshot the bank before the work list toggles it. No invocation
                        // may sample a bank another workgroup is writing this frame.
                        out.previous[logical] = feedback && slot.samples
                            ? out.lookup[logical].x | previousEnvironment | (slot.localSamples ? previousLocal : 0u)
                            : 0u;
                        const int dx = 2 * x + 1 - width, dy = 2 * y + 1 - height, dz = 2 * z + 1 - depth;
                        pendingLocalRefresh |= slot.samples != 0 && slot.localSamples == 0;
                        candidates[i] = Candidate{slot.last, dx * dx + dy * dy + dz * dz, logical};
                    }
                }
            }
            // Fill new cells from the camera out, then rotate through the oldest.
            constexpr uint32_t nearBudget = budget * 3 / 4;
            const uint32_t updates = level == 0 ? nearBudget : budget - nearBudget;
            const auto oldest = [](const Candidate &a, const Candidate &b) {
                if (a.last != b.last) return a.last < b.last;
                if (a.distance != b.distance) return a.distance < b.distance;
                return a.logical < b.logical;
            };
            auto remaining = candidates.begin();
            if (pendingLocalRefresh) {
                // Local invalidation can happen every frame while a lamp moves.
                // Reserve one quarter for old sky/depth cells so the outer grid
                // still progresses even if every local sample stays invalid.
                remaining += updates * 3 / 4;
                std::nth_element(candidates.begin(), remaining, candidates.end(),
                                 [&out, &oldest](const Candidate &a, const Candidate &b) {
                    const bool validA = out.localSamples[a.logical] != 0;
                    const bool validB = out.localSamples[b.logical] != 0;
                    if (validA != validB) return !validA;
                    if (!validA && a.distance != b.distance) return a.distance < b.distance;
                    if (!validA) return a.logical < b.logical;
                    return oldest(a, b);
                });
            }
            std::nth_element(remaining, candidates.begin() + updates, candidates.end(), oldest);
            for (uint32_t j = 0; j < updates; ++j) {
                const uint32_t logical = candidates[j].logical;
                out.work[level * nearBudget + j] = logical;
                auto &entry = out.lookup[logical];
                auto &slot = slots[entry.x / 2];
                slot.last = tick;
                entry.x ^= 1u;
                entry.y = ++slot.samples;
                out.localSamples[logical] = ++slot.localSamples;
            }
        }
    }

  private:
    static int wrap(int v, int n) { return (v % n + n) % n; }
    struct Slot {
        glm::ivec3 cell{0};
        uint32_t samples = 0;
        uint32_t localSamples = 0;
        uint64_t last = 0;
    };
    struct Candidate {
        uint64_t last;
        int distance;
        uint32_t logical;
    };
    uint64_t tick = 0;
    std::vector<Slot> slots;
    std::vector<Candidate> candidates;
};

} // namespace hybrid_core
