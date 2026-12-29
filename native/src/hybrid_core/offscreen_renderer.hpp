#pragma once

#include "hybrid_core/types.hpp"

namespace hybrid_core {

// Executes a completely headless, swapchain-free Vulkan offscreen render and reads back RGBA8 pixels + GPU timestamps.
OffscreenRenderResult renderOffscreen(const OffscreenRenderConfig &config);

} // namespace hybrid_core
