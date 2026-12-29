#include "hybrid_core/vulkan_doctor.hpp"

#include "hybrid_core/metrics.hpp"

#include <volk.h>

#include <algorithm>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace hybrid_core {

namespace {

std::string deviceTypeToString(VkPhysicalDeviceType type) {
    switch (type) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "INTEGRATED_GPU";
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "DISCRETE_GPU";
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "VIRTUAL_GPU";
        case VK_PHYSICAL_DEVICE_TYPE_CPU: return "CPU";
        default: return "OTHER";
    }
}

} // namespace

DoctorReport runVulkanDoctor(int requestedDeviceIndex) {
    DoctorReport report{};

    const VkResult volkRes = volkInitialize();
    if (volkRes != VK_SUCCESS) {
        report.loaderAvailable = false;
        report.blockedReason = "volkInitialize() failed (VkResult=" + std::to_string(static_cast<int>(volkRes)) +
                               "): Vulkan loader (vulkan-1.dll / libvulkan) not found.";
        finalizeDoctorReport(report, requestedDeviceIndex);
        return report;
    }

    report.loaderAvailable = true;

    uint32_t loaderApiVersion = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion != nullptr) {
        if (vkEnumerateInstanceVersion(&loaderApiVersion) != VK_SUCCESS) {
            loaderApiVersion = VK_API_VERSION_1_0;
        }
    }
    report.instanceApiVersion = formatVulkanVersion(loaderApiVersion);

    const uint32_t requestedInstanceApi = std::min(loaderApiVersion, VK_API_VERSION_1_4);

    VkApplicationInfo appInfo{};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "Radiante RenderLab";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.pEngineName = "hybrid_core";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    appInfo.apiVersion = requestedInstanceApi;

    VkInstanceCreateInfo instanceInfo{};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.pApplicationInfo = &appInfo;

    VkInstance instance = VK_NULL_HANDLE;
    const VkResult instRes = vkCreateInstance(&instanceInfo, nullptr, &instance);
    if (instRes != VK_SUCCESS || instance == VK_NULL_HANDLE) {
        report.status = "BLOCKED";
        report.exitCode = ExitCode::BlockedCapability;
        report.blockedReason = "vkCreateInstance failed (VkResult=" + std::to_string(static_cast<int>(instRes)) + ").";
        return report;
    }

    volkLoadInstance(instance);

    uint32_t deviceCount = 0;
    const VkResult enumRes = vkEnumeratePhysicalDevices(instance, &deviceCount, nullptr);
    if (enumRes != VK_SUCCESS || deviceCount == 0) {
        vkDestroyInstance(instance, nullptr);
        report.blockedReason = "vkEnumeratePhysicalDevices returned 0 Vulkan devices (VkResult=" +
                               std::to_string(static_cast<int>(enumRes)) + ").";
        finalizeDoctorReport(report, requestedDeviceIndex);
        return report;
    }

    std::vector<VkPhysicalDevice> physDevices(deviceCount);
    if (vkEnumeratePhysicalDevices(instance, &deviceCount, physDevices.data()) != VK_SUCCESS) {
        vkDestroyInstance(instance, nullptr);
        report.status = "BLOCKED";
        report.exitCode = ExitCode::DeviceOrInternalError;
        report.blockedReason = "Failed to fetch Vulkan physical device handles.";
        return report;
    }

    report.devices.reserve(deviceCount);

    for (uint32_t i = 0; i < deviceCount; ++i) {
        VkPhysicalDevice phys = physDevices[i];
        DeviceReport dev{};
        dev.index = i;

        VkPhysicalDeviceProperties baseProps{};
        vkGetPhysicalDeviceProperties(phys, &baseProps);

        dev.deviceName = baseProps.deviceName;
        dev.deviceType = deviceTypeToString(baseProps.deviceType);
        dev.vendorId = baseProps.vendorID;
        dev.deviceId = baseProps.deviceID;
        dev.apiVersionRaw = baseProps.apiVersion;
        dev.apiVersion = formatVulkanVersion(baseProps.apiVersion);
        dev.driverVersionRaw = baseProps.driverVersion;
        dev.timestampPeriodNs = baseProps.limits.timestampPeriod;
        dev.timestampComputeAndGraphics = (baseProps.limits.timestampComputeAndGraphics == VK_TRUE);

        // Enumerate device extensions.
        std::set<std::string> extensions;
        uint32_t extCount = 0;
        if (vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, nullptr) == VK_SUCCESS && extCount > 0) {
            std::vector<VkExtensionProperties> extProps(extCount);
            if (vkEnumerateDeviceExtensionProperties(phys, nullptr, &extCount, extProps.data()) == VK_SUCCESS) {
                for (const auto &ext : extProps) {
                    extensions.insert(ext.extensionName);
                }
            }
        }

        const bool hasAsExt = extensions.count(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) > 0;
        const bool hasRqExt = extensions.count(VK_KHR_RAY_QUERY_EXTENSION_NAME) > 0;
        const bool hasDhoExt = extensions.count(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) > 0;
        const bool hasMemBudgetExt = extensions.count(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME) > 0;
        dev.memoryBudgetExtensionSupported = hasMemBudgetExt;

        // Properties2 (UUID, LUID, Driver info) when instance and device both support >= 1.1.
        const bool canUseProps2 = (requestedInstanceApi >= VK_API_VERSION_1_1) &&
                                  (baseProps.apiVersion >= VK_API_VERSION_1_1) &&
                                  (vkGetPhysicalDeviceProperties2 != nullptr);
        if (canUseProps2) {
            VkPhysicalDeviceProperties2 props2{};
            props2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;

            VkPhysicalDeviceIDProperties idProps{};
            idProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;

            VkPhysicalDeviceDriverProperties driverProps{};
            driverProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;

            props2.pNext = &idProps;
            if (baseProps.apiVersion >= VK_API_VERSION_1_2) {
                idProps.pNext = &driverProps;
            }

            vkGetPhysicalDeviceProperties2(phys, &props2);

            dev.deviceUuid = formatHexBytes(idProps.deviceUUID, VK_UUID_SIZE);
            dev.luidValid = (idProps.deviceLUIDValid == VK_TRUE);
            if (dev.luidValid) {
                dev.deviceLuid = formatHexBytes(idProps.deviceLUID, VK_LUID_SIZE);
            }
            if (baseProps.apiVersion >= VK_API_VERSION_1_2) {
                dev.driverName = driverProps.driverName;
                dev.driverInfo = driverProps.driverInfo;
            }
        }

        // Queue families.
        uint32_t qfCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, nullptr);
        std::vector<VkQueueFamilyProperties> qfProps(qfCount);
        if (qfCount > 0) {
            vkGetPhysicalDeviceQueueFamilyProperties(phys, &qfCount, qfProps.data());
        }
        dev.queueFamilies.reserve(qfCount);
        for (uint32_t q = 0; q < qfCount; ++q) {
            QueueFamilyReport qfr{};
            qfr.index = q;
            qfr.queueCount = qfProps[q].queueCount;
            qfr.timestampValidBits = qfProps[q].timestampValidBits;
            qfr.graphics = (qfProps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
            qfr.compute = (qfProps[q].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
            qfr.transfer = (qfProps[q].queueFlags & VK_QUEUE_TRANSFER_BIT) != 0;
            dev.queueFamilies.push_back(qfr);
        }

        // Memory heaps + optional VK_EXT_memory_budget.
        VkPhysicalDeviceMemoryProperties memProps{};
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budgetProps{};
        budgetProps.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        bool budgetQueried = false;

        if (canUseProps2 && vkGetPhysicalDeviceMemoryProperties2 != nullptr) {
            VkPhysicalDeviceMemoryProperties2 memProps2{};
            memProps2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
            if (hasMemBudgetExt) {
                memProps2.pNext = &budgetProps;
                budgetQueried = true;
            }
            vkGetPhysicalDeviceMemoryProperties2(phys, &memProps2);
            memProps = memProps2.memoryProperties;
        } else {
            vkGetPhysicalDeviceMemoryProperties(phys, &memProps);
        }

        dev.memoryHeaps.reserve(memProps.memoryHeapCount);
        for (uint32_t h = 0; h < memProps.memoryHeapCount; ++h) {
            MemoryHeapReport hr{};
            hr.index = h;
            hr.sizeBytes = memProps.memoryHeaps[h].size;
            hr.deviceLocal = (memProps.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
            hr.budgetValid = budgetQueried;
            if (budgetQueried) {
                hr.budgetBytes = budgetProps.heapBudget[h];
                hr.usageBytes = budgetProps.heapUsage[h];
            }
            if (hr.deviceLocal) {
                dev.totalDeviceLocalBytes += hr.sizeBytes;
                if (budgetQueried) {
                    dev.totalDeviceLocalBudgetBytes += hr.budgetBytes;
                    dev.totalDeviceLocalUsageBytes += hr.usageBytes;
                }
            }
            dev.memoryHeaps.push_back(hr);
        }

        // Features2 capability probe.
        DeviceCapabilityProbe probe{};
        probe.apiVersion = baseProps.apiVersion;
        probe.hasAccelerationStructureExt = hasAsExt;
        probe.hasRayQueryExt = hasRqExt;
        probe.hasDeferredHostOperationsExt = hasDhoExt;
        probe.hasMemoryBudgetExt = hasMemBudgetExt;
        probe.timestampPeriodNs = dev.timestampPeriodNs;
        probe.timestampComputeAndGraphics = dev.timestampComputeAndGraphics;
        probe.queueFamilies = dev.queueFamilies;

        if (canUseProps2 && vkGetPhysicalDeviceFeatures2 != nullptr) {
            VkPhysicalDeviceFeatures2 features2{};
            features2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;

            VkPhysicalDeviceVulkan12Features vk12{};
            vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

            VkPhysicalDeviceVulkan13Features vk13{};
            vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

            VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeatures{};
            asFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;

            VkPhysicalDeviceRayQueryFeaturesKHR rqFeatures{};
            rqFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;

            void **tail = &features2.pNext;
            if (baseProps.apiVersion >= VK_API_VERSION_1_2) {
                *tail = &vk12;
                tail = &vk12.pNext;
            }
            if (baseProps.apiVersion >= VK_API_VERSION_1_3) {
                *tail = &vk13;
                tail = &vk13.pNext;
            }
            if (hasAsExt) {
                *tail = &asFeatures;
                tail = &asFeatures.pNext;
            }
            if (hasRqExt) {
                *tail = &rqFeatures;
                tail = &rqFeatures.pNext;
            }

            vkGetPhysicalDeviceFeatures2(phys, &features2);

            if (baseProps.apiVersion >= VK_API_VERSION_1_2) {
                probe.hasBufferDeviceAddress = (vk12.bufferDeviceAddress == VK_TRUE);
                probe.hasTimelineSemaphore = (vk12.timelineSemaphore == VK_TRUE);
                probe.hasScalarBlockLayout = (vk12.scalarBlockLayout == VK_TRUE);
                probe.hasDescriptorIndexing = (vk12.descriptorIndexing == VK_TRUE);
            }
            if (baseProps.apiVersion >= VK_API_VERSION_1_3) {
                probe.hasDynamicRendering = (vk13.dynamicRendering == VK_TRUE);
                probe.hasSynchronization2 = (vk13.synchronization2 == VK_TRUE);
            }
            if (hasAsExt) {
                probe.hasAccelerationStructureFeature = (asFeatures.accelerationStructure == VK_TRUE);
            }
            if (hasRqExt) {
                probe.hasRayQueryFeature = (rqFeatures.rayQuery == VK_TRUE);
            }
        }

        evaluateDeviceCapabilities(probe, dev);
        report.devices.push_back(std::move(dev));
    }

    vkDestroyInstance(instance, nullptr);

    finalizeDoctorReport(report, requestedDeviceIndex);
    return report;
}

} // namespace hybrid_core
