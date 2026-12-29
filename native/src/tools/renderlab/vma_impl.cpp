// Single VMA implementation unit for standalone RenderLab executables.
// Kept outside hybrid_core.lib so prismrt.dll (which owns prism/gpu/vma.cpp) can link hybrid_core cleanly in M2.
#include <volk.h>

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#define VMA_IMPLEMENTATION
#include <vk_mem_alloc.h>
