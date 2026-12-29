#pragma once

#include "hybrid_core/types.hpp"

namespace hybrid_core {

// Runs a headless Vulkan capability probe without creating any window or swapchain.
DoctorReport runVulkanDoctor(int requestedDeviceIndex = -1);

} // namespace hybrid_core
