/*
 * Copyright (C) 2019 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "vulkan/platform/VulkanPlatformSwapChainImpl.h"
#include "vulkan/utils/Helper.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"

#include <backend/DriverEnums.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>
#include <private/utils/InternalDebugRegistry.h>

#include <utils/debug.h>
#include <utils/ImmutableCString.h>
#include <utils/Logger.h>
#include <utils/Panic.h>
#include <utils/PrivateImplementation-impl.h>

#include <algorithm>
#include <iterator>

using namespace utils;
using namespace bluevk;

namespace filament::backend {

struct VulkanPlatformPrivate {
    using QueueAssignment = VulkanPlatform::QueueAssignment;
    using QueueIndices = VulkanPlatform::QueueIndices;
    using QueueFamilyDescription = VulkanPlatform::QueueFamilyDescription;
    static constexpr uint32_t INVALID_VK_INDEX = VulkanPlatform::INVALID_VK_INDEX;

    VkInstance mInstance = VK_NULL_HANDLE;
    VkPhysicalDevice mPhysicalDevice = VK_NULL_HANDLE;
    VkDevice mDevice = VK_NULL_HANDLE;
    QueueIndices mGraphicsQueue;
    VkQueue mGraphicsQueueHandle = VK_NULL_HANDLE;
    QueueIndices mAsyncQueue;
    VkQueue mAsyncQueueHandle = VK_NULL_HANDLE;
    QueueIndices mProtectedGraphicsQueue;
    VkQueue mProtectedGraphicsQueueHandle = VK_NULL_HANDLE;
    VulkanContext mContext = {};
    VulkanPlatform::ExtensionSet mEnabledLayers;

    bool mSharedContext = false;
    bool mForceXCBSwapchain = false;

    int64_t mPresentationTime = 0;
};

namespace {

// Use #define to avoid unused variable warnings
#define LAYER_VALIDATION_NAME "VK_LAYER_KHRONOS_validation"
#define LAYER_LUNARG_API_DUMP_NAME "VK_LAYER_LUNARG_api_dump"
#define LAYER_RENDERDOC_CAPTURE_NAME "VK_LAYER_RENDERDOC_Capture"

using ExtensionSet = VulkanPlatform::ExtensionSet;

// Redeclare to the anonymous namespace for convenience.
using QueueAssignment = VulkanPlatformPrivate::QueueAssignment;
using QueueIndices = VulkanPlatformPrivate::QueueIndices;
using QueueFamilyDescription = VulkanPlatformPrivate::QueueFamilyDescription;
constexpr uint32_t INVALID_VK_INDEX = VulkanPlatformPrivate::INVALID_VK_INDEX;

inline utils::FixedCapacityVector<char const*> toCStrVector(ExtensionSet const& set) {
    auto result = utils::FixedCapacityVector<char const*>::with_capacity(set.size());
    for (auto const& item : set) {
        result.push_back(item.c_str());
    }
    return result;
}

template<typename StringLike>
inline std::string_view toStringView(StringLike const& str) {
    if constexpr (std::is_same_v<std::decay_t<StringLike>, utils::ImmutableCString> ||
                  std::is_same_v<std::decay_t<StringLike>, utils::CString>) {
        return std::string_view(str.data(), str.size());
    } else {
        return std::string_view(str);
    }
}

template<typename StringLike>
inline bool setContains(ExtensionSet const& set, StringLike const& extension) {
    std::string_view const target = toStringView(extension);
    return std::find_if(set.cbegin(), set.cend(), [&](utils::ImmutableCString const& item) {
        return std::string_view(item.data(), item.size()) == target;
    }) != set.cend();
}

template<typename T>
inline utils::ImmutableCString toImmutableCString(T const& str) {
    if constexpr (std::is_same_v<std::decay_t<T>, utils::ImmutableCString>) {
        return str;
    } else if constexpr (std::is_same_v<std::decay_t<T>, std::string_view>) {
        return utils::ImmutableCString(str.data(), str.size());
    } else {
        return utils::ImmutableCString(str);
    }
}

template<typename... Args>
inline void setInsert(ExtensionSet& set, Args&&... args) {
    constexpr size_t count = sizeof...(args);
    size_t const requiredCapacity = set.size() + count;
    if (requiredCapacity > set.capacity()) {
        set.reserve(requiredCapacity + 5);
    }
    auto pushOne = [&set](auto&& arg) {
        if (!setContains(set, arg)) {
            set.emplace_back(toImmutableCString(std::forward<decltype(arg)>(arg)));
        }
    };
    (pushOne(std::forward<Args>(args)), ...);
}

template<typename StringLike>
inline void setErase(ExtensionSet& set, StringLike const& extension) {
    std::string_view const target = toStringView(extension);
    auto it = std::find_if(set.begin(), set.end(), [&](utils::ImmutableCString const& item) {
        return std::string_view(item.data(), item.size()) == target;
    });
    if (it != set.end()) {
        set.erase(it);
    }
}

ExtensionSet getLayers(bool enableRenderdoc) {
    ExtensionSet TARGET_LAYERS = {
#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
        LAYER_VALIDATION_NAME,
#if FVK_ENABLED(FVK_DEBUG_DUMP_API)
        LAYER_LUNARG_API_DUMP_NAME,
#endif
#endif
    };

    if (enableRenderdoc) {
        setInsert(TARGET_LAYERS, LAYER_RENDERDOC_CAPTURE_NAME);
    }

    ExtensionSet enabledLayers;
    FixedCapacityVector<VkLayerProperties> const availableLayers =
            fvkutils::enumerate(vkEnumerateInstanceLayerProperties);
    for (auto const& desired: TARGET_LAYERS) {
        auto itr = std::find_if(availableLayers.cbegin(), availableLayers.cend(),
                [&](VkLayerProperties const& layer) {
                    return std::string_view(layer.layerName) ==
                           std::string_view(desired.data(), desired.size());
                });
        if (itr != availableLayers.cend()) {
            FVK_LOGI << "Enabling Vulkan layer: " << desired.c_str();
            setInsert(enabledLayers, desired);
        }
    }
    return enabledLayers;
}

template<typename StructA, typename StructB>
StructA* chainStruct(StructA* structA, StructB* structB) {
    structB->pNext = const_cast<void*>(structA->pNext);
    structA->pNext = (void*) structB;
    return structA;
}

bool shouldSkipFormat(VkFormat format) {
    // Skip formats that require extensions.
    for (VkFormat const extFormat: fvkutils::EXT_VK_FORMATS) {
        if (format == extFormat) {
            return true;
        }
    }
    return false;
}

void printDeviceInfo(VkInstance instance, VkPhysicalDevice device) {
    // Print some driver or MoltenVK information if it is available.
    if (vkGetPhysicalDeviceProperties2) {
        VkPhysicalDeviceDriverProperties driverProperties = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
        };
        VkPhysicalDeviceProperties2 physicalDeviceProperties2 = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        };
        chainStruct(&physicalDeviceProperties2, &driverProperties);
        vkGetPhysicalDeviceProperties2(device, &physicalDeviceProperties2);
        FVK_LOGI << "Vulkan device driver: " << driverProperties.driverName << " "
                 << driverProperties.driverInfo;
    }

    VkPhysicalDeviceProperties deviceProperties;
    vkGetPhysicalDeviceProperties(device, &deviceProperties);

    // Print out some properties of the GPU for diagnostic purposes.
    //
    // Ideally, the vendors register their vendor ID's with Khronos so that apps can make an
    // id => string mapping. However, in practice this hasn't happened. At the time of this
    // writing the gpuinfo database has the following ID's:
    //
    //     0x1002 - AMD
    //     0x1010 - ImgTec
    //     0x10DE - NVIDIA
    //     0x13B5 - ARM
    //     0x106B - APPLE
    //     0x5143 - Qualcomm
    //     0x8086 - INTEL
    //
    // Since we don't have any vendor-specific workarounds yet, there's no need to make this
    // mapping in code. The "deviceName" string informally reveals the marketing name for the
    // GPU. (e.g., Quadro)
    uint32_t const driverVersion = deviceProperties.driverVersion;
    uint32_t const vendorID = deviceProperties.vendorID;
    uint32_t const deviceID = deviceProperties.deviceID;
    int const major = VK_VERSION_MAJOR(deviceProperties.apiVersion);
    int const minor = VK_VERSION_MINOR(deviceProperties.apiVersion);

    FixedCapacityVector<VkPhysicalDevice> const physicalDevices
            = fvkutils::enumerate(vkEnumeratePhysicalDevices, instance);

    FVK_LOGI << "Selected physical device '" << deviceProperties.deviceName << "' from "
                  << physicalDevices.size() << " physical devices. "
                  << "(vendor " << utils::io::hex << vendorID << ", "
                  << "device " << deviceID << ", "
                  << "driver " << driverVersion << ", " << utils::io::dec << "api " << major << "."
                  << minor << ")";
}

#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
void printDepthFormats(VkPhysicalDevice device) {
    // For diagnostic purposes, print useful information about available depth formats.
    // Note that Vulkan is more constrained than OpenGL ES 3.1 in this area.
    constexpr VkFormatFeatureFlags required =
            VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    FVK_LOGI << "Sampleable depth formats: ";
    for (VkFormat const format : fvkutils::ALL_VK_FORMATS) {
        // Skip formats that require extensions.
        if (shouldSkipFormat(format)) {
            continue;
        }

        VkFormatProperties props;

        vkGetPhysicalDeviceFormatProperties(device, format, &props);
        if ((props.optimalTilingFeatures & required) == required) {
            FVK_LOGI << format << " ";
        }
    }
    FVK_LOGI << "";
}
#endif

ExtensionSet getInstanceExtensions(ExtensionSet const& externallyRequiredExts,
        bool enableDebugUtils) {
    ExtensionSet TARGET_EXTS = {
        // Request all cross-platform extensions.
        VK_KHR_SURFACE_EXTENSION_NAME,

    // Request these if available.
#if defined(__APPLE__)
        VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME,
#endif

#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
        VK_EXT_DEBUG_REPORT_EXTENSION_NAME,
#endif
    };

    if (enableDebugUtils) {
        setInsert(TARGET_EXTS, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    }

    ExtensionSet exts;
    FixedCapacityVector<VkExtensionProperties> const availableExts =
            fvkutils::enumerate(vkEnumerateInstanceExtensionProperties,
                    static_cast<char const*>(nullptr) /* pLayerName */);
    for (auto const& extension: availableExts) {
        std::string_view name { extension.extensionName };

        // To workaround an Adreno bug where the extension name could be of 0 length.
        if (name.empty()) {
            continue;
        }

        if (setContains(TARGET_EXTS, name) || setContains(externallyRequiredExts, name)) {
            setInsert(exts, name);
        }
    }
    return exts;
}

ExtensionSet getDeviceExtensions(VkPhysicalDevice device, bool enableDebugUtils = false,
        ExtensionSet const& enabledLayers = {}) {
    ExtensionSet const TARGET_EXTS = {
    // We only support external image for Android for now, but nothing bars us from
    // supporting other platforms.
#if defined(__ANDROID__)

        // Required for external images
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,

        // External samplers
        VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,

        // VK_GOOGLE_display_timing (for setting presentation time)
        VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME,
#endif
        // MoltenVk is the only non-conformant implementation we're interested in.
#if defined(__APPLE__)
        VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
#endif
        VK_KHR_MULTIVIEW_EXTENSION_NAME,

        // Required for VK_KHR_pipeline_binary
        VK_KHR_PIPELINE_BINARY_EXTENSION_NAME,

        // Required for dynamic rendering
        VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
        VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME,
        VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME,
        VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,

        VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME,

        VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME,
        VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME,

        // Allows timer queries to be reset on the host with vkResetQueryPoolEXT instead of by
        // recording vkCmdResetQueryPool. Host-side reset is preferred because Arm reported that
        // vkCmdResetQueryPool can cause GPU bubbles, which led ANGLE to make the same switch
        // (angleproject:6692, https://anglebug.com/42265186). On Pixel 11 (PowerVR),
        // vkCmdResetQueryPool has also been observed to execute as a compute workload. The
        // extension is only enabled on the device if the hostQueryReset feature is supported;
        // otherwise VulkanQueryManager falls back to vkCmdResetQueryPool.
        VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME,

        // Allows pipelines to be restricted to either protected or unprotected command buffers.
        // This is required to use protected memory on ARM proprietary drivers, where enabling
        // protected memory otherwise causes excessive load/store unit activity (see b/208458772).
        // It is only enabled on the device if protected memory is also supported.
        VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME,

#if FVK_ENABLED(FVK_DEBUG_SHADER_MODULE)
        VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME,
#endif
    };
    ExtensionSet exts;
    auto collectExtensions = [&](FixedCapacityVector<VkExtensionProperties> const& extensions) {
        for (auto const& extension: extensions) {
            std::string_view name { extension.extensionName };

            // To workaround an Adreno bug where the extension name could be of 0 length.
            if (name.empty()) {
                continue;
            }

            if (setContains(TARGET_EXTS, name) ||
                    (enableDebugUtils && name == VK_EXT_DEBUG_MARKER_EXTENSION_NAME)) {
                setInsert(exts, name);
            }
        }
    };
    // Identify supported physical device extensions
    collectExtensions(fvkutils::enumerate(vkEnumerateDeviceExtensionProperties, device,
            static_cast<const char*>(nullptr) /* pLayerName */));
    for (auto const& layer: enabledLayers) {
        collectExtensions(
                fvkutils::enumerate(vkEnumerateDeviceExtensionProperties, device, layer.c_str()));
    }
    return exts;
}

// This method is used to enable/disable extensions based on external factors (i.e.
// driver/device workarounds).
std::tuple<ExtensionSet, ExtensionSet> pruneExtensions(VkPhysicalDevice device,
        Platform::DriverConfig const& driverConfig, ExtensionSet const& instExts,
        ExtensionSet const& deviceExts) noexcept {
    ExtensionSet newInstExts = instExts;
    ExtensionSet newDeviceExts = deviceExts;

    // debugUtils and debugMarkers extensions are used mutually exclusively.
    if (setContains(newInstExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) &&
            setContains(newDeviceExts, VK_EXT_DEBUG_MARKER_EXTENSION_NAME)) {
        setErase(newDeviceExts, VK_EXT_DEBUG_MARKER_EXTENSION_NAME);
    }

#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
    // debugMarker must also request debugReport the instance extension. So check if that's present.
    if (setContains(newDeviceExts, VK_EXT_DEBUG_MARKER_EXTENSION_NAME) &&
            !setContains(newInstExts, VK_EXT_DEBUG_REPORT_EXTENSION_NAME)) {
        setErase(newDeviceExts, VK_EXT_DEBUG_MARKER_EXTENSION_NAME);
    }
#endif

    if (driverConfig.stereoscopicType != StereoscopicType::MULTIVIEW) {
        setErase(newDeviceExts, VK_KHR_MULTIVIEW_EXTENSION_NAME);
    }

    return std::tuple(newInstExts, newDeviceExts);
}

FixedCapacityVector<VkQueueFamilyProperties> getPhysicalDeviceQueueFamilyPropertiesHelper(
        VkPhysicalDevice device) {
    uint32_t queueFamiliesCount;
    vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamiliesCount, nullptr);
    FixedCapacityVector<VkQueueFamilyProperties> queueFamiliesProperties(queueFamiliesCount);
    if (queueFamiliesCount > 0) {
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamiliesCount,
                queueFamiliesProperties.data());
    }
    return queueFamiliesProperties;
}

uint32_t identifyQueueFamilyIndex(VkPhysicalDevice physicalDevice, VkQueueFlags flags) {
    FixedCapacityVector<VkQueueFamilyProperties> const queueFamiliesProperties
            = getPhysicalDeviceQueueFamilyPropertiesHelper(physicalDevice);
    uint32_t queueFamilyIndex = INVALID_VK_INDEX;
    for (uint32_t j = 0; j < queueFamiliesProperties.size(); ++j) {
        VkQueueFamilyProperties props = queueFamiliesProperties[j];
        // All of the requested flags must be supported by the family.
        if (props.queueCount != 0 && (props.queueFlags & flags) == flags) {
            queueFamilyIndex = j;
            break;
        }
    }
    return queueFamilyIndex;
}

// Provide a preference ordering of device types.
// Enum based on:
// https://registry.khronos.org/vulkan/specs/1.3-extensions/man/html/VkPhysicalDeviceType.html
inline int deviceTypeOrder(VkPhysicalDeviceType deviceType) {
    constexpr std::array<VkPhysicalDeviceType, 5> TYPES = {
            VK_PHYSICAL_DEVICE_TYPE_OTHER,
            VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU,
            VK_PHYSICAL_DEVICE_TYPE_CPU,
            VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
            VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,
    };
    if (auto itr = std::find(TYPES.begin(), TYPES.end(), deviceType); itr != TYPES.end()) {
        return std::distance(TYPES.begin(), itr);
    }
    return -1;
}

VkPhysicalDevice selectPhysicalDevice(VkInstance instance,
        VulkanPlatform::Customization::GPUPreference const& gpuPreference) {
    FixedCapacityVector<VkPhysicalDevice> const physicalDevices =
            fvkutils::enumerate(vkEnumeratePhysicalDevices, instance);
    if (physicalDevices.empty()) {
        FVK_LOGE << "Unable to find any Vulkan physical devices.";
        return VK_NULL_HANDLE;
    }
    struct DeviceInfo {
        VkPhysicalDevice device = VK_NULL_HANDLE;
        VkPhysicalDeviceType deviceType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
        int8_t index = -1;
        std::string_view name;
    };
    FixedCapacityVector<DeviceInfo> deviceList(physicalDevices.size());

    for (size_t deviceInd = 0; deviceInd < physicalDevices.size(); ++deviceInd) {
        auto const candidateDevice = physicalDevices[deviceInd];
        VkPhysicalDeviceProperties targetDeviceProperties;
        vkGetPhysicalDeviceProperties(candidateDevice, &targetDeviceProperties);

        int const major = VK_VERSION_MAJOR(targetDeviceProperties.apiVersion);
        int const minor = VK_VERSION_MINOR(targetDeviceProperties.apiVersion);

        // Does the device support the required Vulkan level?
        if (major < FVK_REQUIRED_VERSION_MAJOR) {
            continue;
        }
        if (major == FVK_REQUIRED_VERSION_MAJOR && minor < FVK_REQUIRED_VERSION_MINOR) {
            continue;
        }

        // Does the device have any command queues that support graphics?
        // In theory, we should also ensure that the device supports presentation of our
        // particular VkSurface, but we don't have a VkSurface yet, so we'll skip this requirement.
        if (identifyQueueFamilyIndex(candidateDevice, VK_QUEUE_GRAPHICS_BIT)
            == INVALID_VK_INDEX) {
            continue;
        }

        // Does the device support the VK_KHR_swapchain extension?
        FixedCapacityVector<VkExtensionProperties> const extensions
                = fvkutils::enumerate(vkEnumerateDeviceExtensionProperties,
                        candidateDevice, static_cast<char const*>(nullptr) /* pLayerName */);
        bool const supportsSwapchain =
                std::any_of(extensions.begin(), extensions.end(), [](auto const& ext) {
                    return !strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
                });
        if (!supportsSwapchain) {
            continue;
        }
        deviceList[deviceInd] = {
            .device = candidateDevice,
            .deviceType = targetDeviceProperties.deviceType,
            .index = (int8_t) deviceInd,
            .name = targetDeviceProperties.deviceName,
        };
    }

    FILAMENT_CHECK_PRECONDITION(gpuPreference.index < static_cast<int32_t>(deviceList.size()))
            << "Provided GPU index=" << gpuPreference.index
            << " >= the number of GPUs=" << static_cast<int32_t>(deviceList.size());

    // Sort the found devices
    std::sort(deviceList.begin(), deviceList.end(),
            [pref = gpuPreference](DeviceInfo const& a, DeviceInfo const& b) {
                if (b.device == VK_NULL_HANDLE) {
                    return false;
                }
                if (a.device == VK_NULL_HANDLE) {
                    return true;
                }
                if (!pref.deviceName.empty()) {
                    if (a.name.find(pref.deviceName.c_str()) != a.name.npos) {
                        return false;
                    }
                    if (b.name.find(pref.deviceName.c_str()) != b.name.npos) {
                        return true;
                    }
                }
                if (pref.index == a.index) {
                    return false;
                }
                if (pref.index == b.index) {
                    return true;
                }
                return deviceTypeOrder(a.deviceType) < deviceTypeOrder(b.deviceType);
            });
    auto device = deviceList.back().device;
    if (device == VK_NULL_HANDLE) {
        FVK_LOGE << "Unable to find suitable device.";
    }
    return device;
}

fvkutils::VkFormatList findAttachmentDepthStencilFormats(VkPhysicalDevice device) {
    VkFormatFeatureFlags const features = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;

    // The ordering here indicates the preference of choosing depth+stencil format.
    constexpr VkFormat formats[] = {
        VK_FORMAT_D32_SFLOAT,
        VK_FORMAT_X8_D24_UNORM_PACK32,

        VK_FORMAT_D32_SFLOAT_S8_UINT,
        VK_FORMAT_D24_UNORM_S8_UINT,
    };
    std::vector<VkFormat> selectedFormats;
    for (VkFormat format: formats) {
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(device, format, &props);
        if ((props.optimalTilingFeatures & features) == features) {
            selectedFormats.push_back(format);
        }
    }
    fvkutils::VkFormatList ret(selectedFormats.size());
    std::copy(selectedFormats.begin(), selectedFormats.end(), ret.begin());
    return ret;
}

fvkutils::VkFormatList findBlittableDepthStencilFormats(VkPhysicalDevice device) {
    std::vector<VkFormat> selectedFormats;
    constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;

    for (VkFormat const format : fvkutils::ALL_VK_FORMATS) {
        // Skip formats that require extensions.
        if (shouldSkipFormat(format)) {
            continue;
        }

        if (fvkutils::isVkDepthFormat(format)) {
            VkFormatProperties props;
            vkGetPhysicalDeviceFormatProperties(device, format, &props);
            if ((props.optimalTilingFeatures & required) == required) {
                selectedFormats.push_back(format);
            }
        }
    }
    fvkutils::VkFormatList ret(selectedFormats.size());
    std::copy(selectedFormats.begin(), selectedFormats.end(), ret.begin());
    return ret;
}

/**
 *  Check if the GPU has a unified memory architecture.
 */
bool hasUnifiedMemoryArchitecture(VkPhysicalDeviceMemoryProperties memoryProperties) noexcept {
    // Try to identify if the platform is running on a Unified Memory Architecture by inspecting the
    // memory heap flags, if they are all VK_MEMORY_HEAP_DEVICE_LOCAL_BIT it's UMA, otherwise not
    // enough information to make a decision, so default to false.
    for (uint32_t i = 0; i < memoryProperties.memoryHeapCount; ++i) {
        if ((memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0) {
            return false;
        }
    }
    return true;
}

VkQueueGlobalPriorityKHR getVkQueueGlobalPriority(
    Platform::GpuContextPriority priority) {
  switch (priority) {
    case Platform::GpuContextPriority::LOW:
      return VK_QUEUE_GLOBAL_PRIORITY_LOW_KHR;
    case Platform::GpuContextPriority::MEDIUM:
      return VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;
    case Platform::GpuContextPriority::HIGH:
      return VK_QUEUE_GLOBAL_PRIORITY_HIGH_KHR;
    case Platform::GpuContextPriority::REALTIME:
      return VK_QUEUE_GLOBAL_PRIORITY_REALTIME_KHR;
    case Platform::GpuContextPriority::DEFAULT:
      return VK_QUEUE_GLOBAL_PRIORITY_MEDIUM_KHR;
  }
}

}// anonymous namespace

using SwapChainPtr = VulkanPlatform::SwapChainPtr;

void VulkanPlatform::terminate() {
    if (!mImpl->mSharedContext) {
        if (mImpl->mDevice != VK_NULL_HANDLE) {
            vkDestroyDevice(mImpl->mDevice, VKALLOC);
            mImpl->mDevice = VK_NULL_HANDLE;
        }
        if (mImpl->mInstance != VK_NULL_HANDLE) {
            vkDestroyInstance(mImpl->mInstance, VKALLOC);
            mImpl->mInstance = VK_NULL_HANDLE;
        }
    }
}

// This is the main entry point for context creation.
Driver* VulkanPlatform::createDriver(void* sharedContext,
        Platform::DriverConfig const& driverConfig) {
    // Load Vulkan entry points.
    if (!bluevk::initialize()) {
        FVK_LOGE << "BlueVK is unable to load entry points.";
        return nullptr;
    }

    if (vkEnumerateInstanceVersion == nullptr) {
        FVK_LOGE << "Vulkan 1.1 loader is required (vkEnumerateInstanceVersion not found).";
        return nullptr;
    }
    uint32_t instanceVersion = 0;
    if (VkResult const result = vkEnumerateInstanceVersion(&instanceVersion);
            result != VK_SUCCESS) {
        FVK_LOGE << "vkEnumerateInstanceVersion failed. error=" << static_cast<int32_t>(result);
        return nullptr;
    }
    int const loaderMajor = VK_VERSION_MAJOR(instanceVersion);
    int const loaderMinor = VK_VERSION_MINOR(instanceVersion);
    if (loaderMajor < FVK_REQUIRED_VERSION_MAJOR ||
            (loaderMajor == FVK_REQUIRED_VERSION_MAJOR &&
                    loaderMinor < FVK_REQUIRED_VERSION_MINOR)) {
        FVK_LOGE << "Vulkan loader version " << loaderMajor << "." << loaderMinor
                 << " is below required " << FVK_REQUIRED_VERSION_MAJOR << "."
                 << FVK_REQUIRED_VERSION_MINOR << ".";
        return nullptr;
    }

    if (sharedContext) {
        VulkanSharedContext const* scontext = (VulkanSharedContext const*) sharedContext;
        // All fields of VulkanSharedContext should be present.
        FILAMENT_CHECK_PRECONDITION(scontext->instance != VK_NULL_HANDLE)
                << "Client needs to provide VkInstance";
        FILAMENT_CHECK_PRECONDITION(scontext->physicalDevice != VK_NULL_HANDLE)
                << "Client needs to provide VkPhysicalDevice";
        FILAMENT_CHECK_PRECONDITION(scontext->logicalDevice != VK_NULL_HANDLE)
                << "Client needs to provide VkDevice";
        FILAMENT_CHECK_PRECONDITION(scontext->graphicsQueueFamilyIndex != INVALID_VK_INDEX)
                << "Client needs to provide graphics queue family index";
        FILAMENT_CHECK_PRECONDITION(scontext->graphicsQueueIndex != INVALID_VK_INDEX)
                << "Client needs to provide graphics queue index";

        mImpl->mInstance = scontext->instance;
        mImpl->mPhysicalDevice = scontext->physicalDevice;
        mImpl->mDevice = scontext->logicalDevice;
        mImpl->mGraphicsQueue.family = scontext->graphicsQueueFamilyIndex;
        mImpl->mGraphicsQueue.index = scontext->graphicsQueueIndex;

        mImpl->mSharedContext = true;
    }

    // When createDriver() returns nullptr, FEngine::~FEngine() destroys mPlatform without calling
    // terminate() (which is only called from VulkanDriver::terminate()). Destroy any owned
    // VkInstance and clear initialized handles/fields so callers do not leak resources or observe
    // dangling handles via getters or terminate().
    auto cleanupOnFailure = [this]() noexcept {
        if (!mImpl->mSharedContext && mImpl->mInstance != VK_NULL_HANDLE) {
            vkDestroyInstance(mImpl->mInstance, VKALLOC);
        }
        mImpl->mDevice = VK_NULL_HANDLE;
        mImpl->mInstance = VK_NULL_HANDLE;
        mImpl->mPhysicalDevice = VK_NULL_HANDLE;
        mImpl->mGraphicsQueue = {};
        mImpl->mGraphicsQueueHandle = VK_NULL_HANDLE;
        mImpl->mAsyncQueue = {};
        mImpl->mAsyncQueueHandle = VK_NULL_HANDLE;
        mImpl->mProtectedGraphicsQueue = {};
        mImpl->mProtectedGraphicsQueueHandle = VK_NULL_HANDLE;
        mImpl->mEnabledLayers.clear();
        mImpl->mSharedContext = false;
        mImpl->mForceXCBSwapchain = false;
    };

    bool enableDebugUtils = false;
    bool enableDebugUtilsNames = false;
    if (driverConfig.debugRegistry &&
            driverConfig.debugRegistry->hasProperty("d.vulkan.debug_utils_names")) {
        driverConfig.debugRegistry->getProperty("d.vulkan.debug_utils_names",
                &enableDebugUtilsNames);
        enableDebugUtils = enableDebugUtils || enableDebugUtilsNames;
    }

    bool enableRenderDocCapture = false;
    if (driverConfig.debugRegistry &&
            driverConfig.debugRegistry->hasProperty("d.vulkan.renderdoc_capture")) {
        driverConfig.debugRegistry->getProperty("d.vulkan.renderdoc_capture",
                &enableRenderDocCapture);
    }

    ExtensionSet instExts;
    // If using a shared context, we do not assume any extensions.
    if (!mImpl->mSharedContext) {
        // This constains instance extensions that are required for the platform, which includes
        // swapchain surface extensions.
        auto const& swapchainExts = getSwapchainInstanceExtensions();
        instExts = getInstanceExtensions(swapchainExts, enableDebugUtils);

#if defined(FILAMENT_SUPPORTS_XCB) && defined(FILAMENT_SUPPORTS_XLIB)
        // For the special case where we're on linux and both xcb and xlib are "required", then we
        // check if the set of supported extensions contain both of them.  If only xcb is supported,
        // we force XCB surface creation.  This workaround is needed for the default swiftshader
        // build where only XCB is available.
        if (setContains(swapchainExts, VK_KHR_XCB_SURFACE_EXTENSION_NAME) &&
                setContains(swapchainExts, VK_KHR_XLIB_SURFACE_EXTENSION_NAME)) {
            // If only XCB is supported (and not Xlib), force the XCB path in swapchain creation.
            mImpl->mForceXCBSwapchain = !setContains(instExts, VK_KHR_XLIB_SURFACE_EXTENSION_NAME) &&
                                        setContains(instExts, VK_KHR_XCB_SURFACE_EXTENSION_NAME);
        }
#endif

        for (auto const& ext: getRequiredInstanceExtensions()) {
            setInsert(instExts, ext);
        }
    }
    if (mImpl->mInstance == VK_NULL_HANDLE) {
        createInstance(instExts, enableRenderDocCapture);
    }
    if (mImpl->mInstance == VK_NULL_HANDLE) {
        FVK_LOGE << "Failed to create Vulkan instance.";
        cleanupOnFailure();
        return nullptr;
    }

    bluevk::bindInstance(mImpl->mInstance);

    VulkanPlatform::Customization::GPUPreference const pref = getCustomization().gpu;
    bool const hasGPUPreference = pref.index >= 0 || !pref.deviceName.empty();
    FILAMENT_CHECK_PRECONDITION(!(hasGPUPreference && sharedContext))
            << "Cannot both share context and indicate GPU preference";

    if (mImpl->mPhysicalDevice == VK_NULL_HANDLE) {
        mImpl->mPhysicalDevice = selectVkPhysicalDevice(mImpl->mInstance);
    }
    if (mImpl->mPhysicalDevice == VK_NULL_HANDLE) {
        FVK_LOGE << "Failed to select Vulkan physical device.";
        cleanupOnFailure();
        return nullptr;
    }

    printDeviceInfo(mImpl->mInstance, mImpl->mPhysicalDevice);

    ExtensionSet deviceExts;
    // If a shared context is not used, we will use our own provided list; otherwise, we do not
    // assume any extensions.
    if (!mImpl->mSharedContext) {
        deviceExts = getDeviceExtensions(mImpl->mPhysicalDevice, enableDebugUtils,
                mImpl->mEnabledLayers);
        auto [prunedInstExts, prunedDeviceExts] =
                pruneExtensions(mImpl->mPhysicalDevice, driverConfig, instExts, deviceExts);
        instExts = prunedInstExts;
        deviceExts = prunedDeviceExts;
    }

    // Query all the supported physical device features and enable/disable any feature as needed
    queryAndSetDeviceFeatures(driverConfig, instExts, deviceExts, sharedContext);

    // VK_EXT_pipeline_protected_access is only enabled on the device when it is used, i.e. when
    // both the extension's feature and protected memory are supported.
    if (!mImpl->mContext.mPipelineProtectedAccessSupported) {
        setErase(deviceExts, VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME);
    }

    if (!mImpl->mContext.isHostQueryResetSupported()) {
        setErase(deviceExts, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME);
    }

    if (!mImpl->mContext.isMaintenance5Supported() ||
            !mImpl->mContext.isPipelineBinarySupported()) {
        setErase(deviceExts, VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
        setErase(deviceExts, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME);
    }

    mImpl->mContext.mDebugUtilsNamesEnabled =
            mImpl->mContext.mDebugUtilsEnabled && enableDebugUtilsNames;
    mImpl->mContext.mRenderDocCaptureEnabled = enableRenderDocCapture;

    VulkanContext const& context = mImpl->mContext;

    MiscDeviceFeatures requestedFeatures {};

    if (setContains(deviceExts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
        requestedFeatures.dynamicRendering =
                context.mDynamicRenderingFeatures.dynamicRendering == VK_TRUE;
    }

    if (setContains(deviceExts, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
        requestedFeatures.imageView2Don3DImage =
                context.mPortabilitySubsetFeatures.imageView2DOn3DImage == VK_TRUE;
    }

    if (context.mGlobalPrioritySupported) {
        requestedFeatures.gpuContextPriority = driverConfig.gpuContextPriority;
    }

    if (!mImpl->mSharedContext) {
        auto queueAssignment = getQueueAssignment(
                mImpl->mPhysicalDevice,
                mImpl->mContext.mProtectedMemorySupported /* requestProtected */,
                driverConfig.asynchronousMode ==
                        AsynchronousMode::THREAD_PREFERRED /* requestAsync */);

        mImpl->mGraphicsQueue = queueAssignment.graphics;
        mImpl->mAsyncQueue = queueAssignment.async;
        mImpl->mProtectedGraphicsQueue = queueAssignment.prtctd;

        createLogicalDeviceAndQueues(
                queueAssignment.descriptions,
                deviceExts,
                context.mPhysicalDeviceFeatures.features,
                context.mPhysicalDeviceVk11Features,
                requestedFeatures);
    }

    if (mImpl->mDevice == VK_NULL_HANDLE) {
        FVK_LOGE << "Failed to create Vulkan logical device.";
        cleanupOnFailure();
        return nullptr;
    }
    assert_invariant(mImpl->mGraphicsQueue.family != INVALID_VK_INDEX);
    assert_invariant(mImpl->mGraphicsQueue.index != INVALID_VK_INDEX);

    vkGetDeviceQueue(mImpl->mDevice, mImpl->mGraphicsQueue.family, mImpl->mGraphicsQueue.index,
            &mImpl->mGraphicsQueueHandle);
    assert_invariant(mImpl->mGraphicsQueueHandle != VK_NULL_HANDLE);

    if (mImpl->mAsyncQueue.family != INVALID_VK_INDEX) {
        assert_invariant(mImpl->mAsyncQueue.index != INVALID_VK_INDEX);
        vkGetDeviceQueue(mImpl->mDevice, mImpl->mAsyncQueue.family, mImpl->mAsyncQueue.index,
            &mImpl->mAsyncQueueHandle);
        assert_invariant(mImpl->mAsyncQueueHandle != VK_NULL_HANDLE);
    }

    if (mImpl->mProtectedGraphicsQueue.family != INVALID_VK_INDEX) {
        assert_invariant(mImpl->mProtectedGraphicsQueue.index != INVALID_VK_INDEX);
        VkDeviceQueueInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2,
            .flags = VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT,
            .queueFamilyIndex = mImpl->mProtectedGraphicsQueue.family,
            .queueIndex = mImpl->mProtectedGraphicsQueue.index,
        };
        vkGetDeviceQueue2(mImpl->mDevice, &info, &mImpl->mProtectedGraphicsQueueHandle);
        assert_invariant(mImpl->mProtectedGraphicsQueueHandle != VK_NULL_HANDLE);
    }

#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
    printDepthFormats(mImpl->mPhysicalDevice);
#endif

    return VulkanDriver::create(this, mImpl->mContext, driverConfig);
}

// This needs to be explictly written for
// utils::PrivateImplementation<VulkanPlatformPrivate>::PrivateImplementation() to be properly
// defined.
VulkanPlatform::VulkanPlatform() = default;

VulkanPlatform::~VulkanPlatform() = default;

utils::CString VulkanPlatform::getDeviceInfo(DeviceInfoType infoType,
        Driver* driver) const {
    if (mImpl->mPhysicalDevice == VK_NULL_HANDLE) {
        return {};
    }
    auto& context = mImpl->mContext;
    switch (infoType) {
        case DeviceInfoType::VULKAN_DEVICE_NAME: {
            return utils::CString(context.getPhysicalDeviceName());
        }
        case DeviceInfoType::VULKAN_DRIVER_NAME: {
            return context.isDriverPropertiesSupported() ? utils::CString(context.getDriverName())
                                                         : utils::CString();
        }
        case DeviceInfoType::VULKAN_DRIVER_INFO: {
            return context.isDriverPropertiesSupported() ? utils::CString(context.getDriverInfo())
                                                         : utils::CString();
        }
        default:
            FILAMENT_CHECK_POSTCONDITION(false) << "Unsupported DeviceInfoType for VulkanPlatform";
            return {};
    }
}

VulkanPlatform::SwapChainBundle VulkanPlatform::getSwapChainBundle(SwapChainPtr handle) {
    return static_cast<VulkanPlatformSwapChainBase*>(handle)->getSwapChainBundle();
}

VkResult VulkanPlatform::acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) {
    return static_cast<VulkanPlatformSwapChainBase*>(handle)->acquire(outImageSyncData);
}

VkResult VulkanPlatform::present(SwapChainPtr handle, uint32_t index, VkSemaphore finishedDrawing) {
    auto sw = static_cast<VulkanPlatformSwapChainBase*>(handle);
    sw->setPresentationTime(mImpl->mPresentationTime);
    return sw->present(index, finishedDrawing);
}

bool VulkanPlatform::hasResized(SwapChainPtr handle) {
    return static_cast<VulkanPlatformSwapChainBase*>(handle)->hasResized();
}

bool VulkanPlatform::isProtected(SwapChainPtr handle) {
    return static_cast<VulkanPlatformSwapChainBase*>(handle)->isProtected();
}

VkResult VulkanPlatform::recreate(SwapChainPtr handle) {
    return static_cast<VulkanPlatformSwapChainBase*>(handle)->recreate();
}

void VulkanPlatform::destroy(SwapChainPtr handle) {
    delete static_cast<VulkanPlatformSwapChainBase*>(handle);
}

SwapChainPtr VulkanPlatform::createSwapChain(void* nativeWindow, uint64_t flags,
        VkExtent2D extent) {
    assert_invariant(nativeWindow || (extent.width != 0 && extent.height != 0));
    bool const headless = extent.width != 0 && extent.height != 0;
    if (headless) {
        VulkanPlatformHeadlessSwapChain* swapchain = new VulkanPlatformHeadlessSwapChain(
                mImpl->mContext, mImpl->mDevice, mImpl->mGraphicsQueueHandle, extent, flags);
        return swapchain;
    }

    if (mImpl->mForceXCBSwapchain) {
        flags |= SWAP_CHAIN_CONFIG_ENABLE_XCB;
    }

    if (flags & backend::SWAP_CHAIN_CONFIG_PROTECTED_CONTENT) {
        if (!mImpl->mContext.mProtectedMemorySupported) {
            LOG(WARNING) << "protected swapchain requested, but VulkanPlatform does not support it";
        }
    }

    auto [surface, fallbackExtent] = createVkSurfaceKHR(nativeWindow, mImpl->mInstance, flags);
    // The VulkanPlatformSurfaceSwapChain now `owns` the surface.
    VulkanPlatformSurfaceSwapChain* swapchain = new VulkanPlatformSurfaceSwapChain(mImpl->mContext,
            mImpl->mPhysicalDevice, mImpl->mDevice, mImpl->mGraphicsQueueHandle, mImpl->mInstance,
            surface, fallbackExtent, nativeWindow, flags);
    return swapchain;
}

Platform::Sync* VulkanPlatform::createSync(
        std::shared_ptr<VulkanCmdFence> fenceStatus) noexcept {
    return new(std::nothrow) VulkanSync(std::move(fenceStatus));
}

void VulkanPlatform::destroySync(Sync* sync) noexcept {
    // Sync must be a VulkanSync*, since it was created by VulkanPlatform's
    // createSync object.
    // Note: the cast is required, as Platform::Sync does not have a virtual
    // destructor, and therefore it is undefined behavior to delete the base
    // class.
    delete static_cast<VulkanSync*>(sync);
}

VkInstance VulkanPlatform::getInstance() const noexcept {
    return mImpl->mInstance;
}

VkDevice VulkanPlatform::getDevice() const noexcept {
    return mImpl->mDevice;
}

VkPhysicalDevice VulkanPlatform::getPhysicalDevice() const noexcept {
    return mImpl->mPhysicalDevice;
}

uint32_t VulkanPlatform::getGraphicsQueueFamilyIndex() const noexcept {
    return mImpl->mGraphicsQueue.family;
}

uint32_t VulkanPlatform::getGraphicsQueueIndex() const noexcept {
    return mImpl->mGraphicsQueue.index;
}

VkQueue VulkanPlatform::getGraphicsQueue() const noexcept {
    return mImpl->mGraphicsQueueHandle;
}

uint32_t VulkanPlatform::getAsyncQueueFamilyIndex() const noexcept {
    return mImpl->mAsyncQueue.family;
}

uint32_t VulkanPlatform::getAsyncQueueIndex() const noexcept {
    return mImpl->mAsyncQueue.index;
}

VkQueue VulkanPlatform::getAsyncQueue() const noexcept {
    return mImpl->mAsyncQueueHandle;
}

uint32_t VulkanPlatform::getProtectedGraphicsQueueFamilyIndex() const noexcept {
    return mImpl->mProtectedGraphicsQueue.family;
}

uint32_t VulkanPlatform::getProtectedGraphicsQueueIndex() const noexcept {
    return mImpl->mProtectedGraphicsQueue.index;
}

VkQueue VulkanPlatform::getProtectedGraphicsQueue() const noexcept {
    return mImpl->mProtectedGraphicsQueueHandle;
}

bool VulkanPlatform::isRenderDocCaptureEnabled() const noexcept {
    return mImpl->mContext.isRenderDocCaptureEnabled();
}

VkExternalFenceHandleTypeFlagBits VulkanPlatform::getFenceExportFlags() const noexcept {
    // By default, fences should not be exportable.
    return static_cast<VkExternalFenceHandleTypeFlagBits>(0);
}

bool VulkanPlatform::isTransientAttachmentSupported() const noexcept {
    return mImpl->mContext.isLazilyAllocatedMemorySupported();
}

bool VulkanPlatform::isProtectedMemorySupported() const noexcept {
    return mImpl->mContext.isProtectedMemorySupported();
}

VkPhysicalDeviceLimits const& VulkanPlatform::getPhysicalDeviceLimits() const noexcept {
    return mImpl->mContext.getPhysicalDeviceLimits();
}

void VulkanPlatform::registerPipelineCachePrewarmExternalFormat(
        const ExternalYcbcrFormat& format) noexcept {
    mImpl->mContext.addPipelineCachePrewarmExternalFormat(format);
}

VkInstance VulkanPlatform::createVkInstance(const VkInstanceCreateInfo& createInfo) noexcept {
    VkInstance instance = VK_NULL_HANDLE;
    VkResult const result = vkCreateInstance(&createInfo, VKALLOC, &instance);
    if (result != VK_SUCCESS) {
        FVK_LOGE << "Unable to create Vulkan instance. error=" << static_cast<int32_t>(result);
        return VK_NULL_HANDLE;
    }
    return instance;
}

VkPhysicalDevice VulkanPlatform::selectVkPhysicalDevice(VkInstance instance) noexcept {
    VulkanPlatform::Customization::GPUPreference const pref = getCustomization().gpu;
    return selectPhysicalDevice(instance, pref);
}

VkDevice VulkanPlatform::createVkDevice(const VkDeviceCreateInfo& createInfo) noexcept {
    VkDevice device = VK_NULL_HANDLE;
    VkResult const result = vkCreateDevice(mImpl->mPhysicalDevice, &createInfo, VKALLOC, &device);
    if (result != VK_SUCCESS) {
        FVK_LOGE << "vkCreateDevice error=" << static_cast<int32_t>(result);
        return VK_NULL_HANDLE;
    }
    return device;
}

void VulkanPlatform::createInstance(ExtensionSet const& requiredExts,
        bool enableRenderdoc) noexcept {
    // Create the Vulkan instance.
    VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pEngineName = "Filament",
        .apiVersion =
                VK_MAKE_API_VERSION(0, FVK_REQUIRED_VERSION_MAJOR, FVK_REQUIRED_VERSION_MINOR, 0),
    };

    VkInstanceCreateInfo instanceCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
    };
    bool validationFeaturesSupported = false;

    auto const enabledLayers = getLayers(enableRenderdoc);
    mImpl->mEnabledLayers = enabledLayers;
    auto const enabledLayersCStr = toCStrVector(enabledLayers);

    if (!enabledLayersCStr.empty()) {
        if (setContains(enabledLayers, LAYER_VALIDATION_NAME)) {
            // If layers are supported, Check if VK_EXT_validation_features is supported.
            FixedCapacityVector<VkExtensionProperties> const availableValidationExts =
                    fvkutils::enumerate(vkEnumerateInstanceExtensionProperties,
                            "VK_LAYER_KHRONOS_validation");
            validationFeaturesSupported =
                    std::find_if(availableValidationExts.cbegin(), availableValidationExts.cend(),
                            [&](VkExtensionProperties const& ext) {
                                return strcmp(ext.extensionName,
                                               VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME) == 0;
                            }) != availableValidationExts.cend();
        }
        instanceCreateInfo.enabledLayerCount = (uint32_t) enabledLayersCStr.size();
        instanceCreateInfo.ppEnabledLayerNames = enabledLayersCStr.data();
    }
#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
    else {
#if defined(__ANDROID__)
        FVK_LOGD << "Validation layers are not available; did you set jniLibs in your "
                 << "gradle file?";
#else
        FVK_LOGD << "Validation layer not available; did you install the Vulkan SDK?\n"
                 << "Please ensure that VK_LAYER_PATH is set correctly.";
#endif // __ANDROID__
    }
#endif // FVK_ENABLED(FVK_DEBUG_VALIDATION)

    // The Platform class can require 1 or 2 instance extensions, plus we'll request at most 6
    // instance extensions here in the common code. So that's a max of 8.
    ExtensionSet enabledExts = requiredExts;

    if (validationFeaturesSupported) {
        setInsert(enabledExts, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
    }

    auto const enabledExtsCStr = toCStrVector(enabledExts);

    if (!enabledExtsCStr.empty()) {
        instanceCreateInfo.enabledExtensionCount = uint32_t(enabledExtsCStr.size());
        instanceCreateInfo.ppEnabledExtensionNames = enabledExtsCStr.data();

        if (setContains(enabledExts, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            instanceCreateInfo.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
    }

    // Validation features
    std::array<VkValidationFeatureEnableEXT, 2> enables = {
        VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT,
        VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT,
    };
    VkValidationFeaturesEXT features = {
        .sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT,
        .enabledValidationFeatureCount = enables.size(),
        .pEnabledValidationFeatures = enables.data(),
    };
    if (validationFeaturesSupported) {
        chainStruct(&instanceCreateInfo, &features);
    }

    mImpl->mInstance = createVkInstance(instanceCreateInfo);
}

bool VulkanContext::shouldUseSpecConstantWorkaround(VkDriverId driverId, uint32_t vendorId,
        uint32_t driverVersion, bool driverPropertiesSupported) noexcept {
    // Default to keeping SPIR-V specialization constant rewriting enabled because older mobile
    // drivers have spec-constant bugs (see Spirv.h). Only disable it on desktop/software drivers
    // not known to be affected.
    if (driverPropertiesSupported && driverId != 0) {
        switch (driverId) {
            case VK_DRIVER_ID_NVIDIA_PROPRIETARY:
            case VK_DRIVER_ID_AMD_PROPRIETARY:
            case VK_DRIVER_ID_AMD_OPEN_SOURCE:
            case VK_DRIVER_ID_MESA_RADV:
            case VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS:
            case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
            case VK_DRIVER_ID_MESA_LLVMPIPE:
            case VK_DRIVER_ID_GOOGLE_SWIFTSHADER:
                return false;
            case VK_DRIVER_ID_MOLTENVK:
                // MoltenVK added macro-based specialization (used for SPIRV-Cross array lengths)
                // in 1.3.0; driverVersion encodes MVK_VERSION as major*10000 + minor*100 + patch.
                return driverVersion < 10300u;
            default:
                return true;
        }
    }
    switch (vendorId) {
        case 0x10DE:  // NVIDIA
        case 0x1002:  // AMD
        case 0x8086:  // Intel
        case 0x10005: // Mesa (llvmpipe / lavapipe)
            return false;
        default:
            return true;
    }
}

void VulkanPlatform::queryAndSetDeviceFeatures(Platform::DriverConfig const& driverConfig,
        ExtensionSet const& instExts, ExtensionSet const& deviceExts,
        void* sharedContext) noexcept {
    VulkanContext& context = mImpl->mContext;

    VkPhysicalDeviceProtectedMemoryFeatures queryProtectedMemoryFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES,
    };
    // Note that we're chaining a struct on the stack into a struct in context, which will then be
    // passed to the driver. However, this should be ok since the use of
    // queryProtectedMemoryFeatures is only in this function.
    chainStruct(&context.mPhysicalDeviceFeatures, &queryProtectedMemoryFeatures);
    chainStruct(&context.mPhysicalDeviceFeatures, &context.mPhysicalDeviceVk11Features);

    if (setContains(deviceExts, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mDynamicRenderingFeatures);
    }

    if (setContains(deviceExts, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
        // We are on a non-conformant vulkan implementation so we need to ascertain if the features
        // we need are available.
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mPortabilitySubsetFeatures);
    }

    VkPhysicalDeviceGlobalPriorityQueryFeaturesKHR globalPriorityFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES_KHR,
    };
    if (setContains(deviceExts, VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &globalPriorityFeatures);
    }

    if (setContains(deviceExts, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mVertexInputDynamicStateFeatures);
    }

    if (setContains(deviceExts, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mExtendedDynamicStateFeatures);
    }

    if (setContains(deviceExts, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mExtendedDynamicState2Features);
    }

    if (setContains(deviceExts, VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mColorWriteEnableFeatures);
    }

    if (setContains(deviceExts, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mHostQueryResetFeatures);
    }

    if (setContains(deviceExts, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME)) {
        context.mPipelineBinaryFeatures = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR,
        };
        chainStruct(&context.mPhysicalDeviceFeatures, &context.mPipelineBinaryFeatures);
    }

    VkPhysicalDevicePipelineProtectedAccessFeaturesEXT pipelineProtectedAccessFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_PROTECTED_ACCESS_FEATURES_EXT,
    };
    if (setContains(deviceExts, VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME)) {
        chainStruct(&context.mPhysicalDeviceFeatures, &pipelineProtectedAccessFeatures);
    }

    if (vkGetPhysicalDeviceProperties2) {
        chainStruct(&context.mPhysicalDeviceProperties, &context.mDriverProperties);
        context.mDriverPropertiesSupported = true;
    }

    // Initialize the following fields: physicalDeviceProperties, memoryProperties,
    // physicalDeviceFeatures.
    if (vkGetPhysicalDeviceProperties2) {
        vkGetPhysicalDeviceProperties2(mImpl->mPhysicalDevice, &context.mPhysicalDeviceProperties);
    } else {
        vkGetPhysicalDeviceProperties(mImpl->mPhysicalDevice,
                &context.mPhysicalDeviceProperties.properties);
    }

    if (vkGetPhysicalDeviceFeatures2) {
        vkGetPhysicalDeviceFeatures2(mImpl->mPhysicalDevice, &context.mPhysicalDeviceFeatures);
    } else {
        vkGetPhysicalDeviceFeatures(mImpl->mPhysicalDevice,
                &context.mPhysicalDeviceFeatures.features);
    }

    vkGetPhysicalDeviceMemoryProperties(mImpl->mPhysicalDevice, &context.mMemoryProperties);

    // Store the extension support in the context
    if (sharedContext) {
        VulkanSharedContext const* scontext = (VulkanSharedContext const*) sharedContext;
        context.mDebugUtilsEnabled = scontext->debugUtilsEnabled;
        context.mDebugMarkersSupported = scontext->debugMarkersSupported;
    } else {
        context.mDebugUtilsEnabled = setContains(instExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        context.mDebugMarkersSupported =
                setContains(deviceExts, VK_EXT_DEBUG_MARKER_EXTENSION_NAME);
        context.mPipelineCreationFeedbackSupported =
                setContains(deviceExts, VK_EXT_PIPELINE_CREATION_FEEDBACK_EXTENSION_NAME);
        context.mGlobalPrioritySupported = globalPriorityFeatures.globalPriorityQuery == VK_TRUE;
        context.mGoogleDisplayTimingEnabled =
                setContains(deviceExts, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    }

    // Pass along relevant driver config (feature flags)
    context.mAsyncPipelineCachePrewarmingEnabled =
            (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features.backend.vulkan
                                                       .enable_pipeline_cache_prewarming
                                             : false);
    context.mParallelShaderCompileDisabled =
            (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features.backend
                                                       .disable_parallel_shader_compile
                                             : false);
    context.mStagingBufferBypassEnabled =
            (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features.backend.vulkan
                                                       .enable_staging_buffer_bypass
                                             : false);
    context.mPipelineDynamicStateEnabled =
            (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features.backend
                                                       .vulkan.enable_pipeline_dynamic_state
                                             : false);
    context.mPipelineCachePersistenceEnabled =
            (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features.backend
                                                       .vulkan.enable_pipeline_cache_persistence
                                             : false);

    {
        // http://b/208458772. ARM proprietary driver supports this protected memory extension but
        // we are seeing excessive load/store unit activity when this extension is enabled, even if
        // not been used. Disable this extension on older ARM platforms that don't support
        // VK_EXT_pipeline_protected_access.
        // http://anglebug.com/42266183
        //
        // http://b/381285096. On Intel platforms, we want to prevent protected
        // queues being used as we cannot handle the teardown scenario if PXP termination occurs.
        // http://b/512497379. We cannot handle teardown in Android on Intel either so it is left
        // disabled there to avoid app compat issues until TODO: http://b/540469298
        uint32_t const vendorId = context.getPhysicalDeviceVendorId();
        bool const isARM = vendorId == 0x13B5;
        bool const isIntel = vendorId == 0x8086;
        bool const isMesaPanVK = context.mDriverProperties.driverID == VK_DRIVER_ID_MESA_PANVK;
        bool const isARMProprietary = isARM && !isMesaPanVK;
        bool const hasPipelineProtectedAccess =
                pipelineProtectedAccessFeatures.pipelineProtectedAccess == VK_TRUE;

        bool const protectedMemoryPrerequisite =
                !sharedContext && queryProtectedMemoryFeatures.protectedMemory == VK_TRUE &&
                (!isARMProprietary || hasPipelineProtectedAccess) && !isIntel;

        // Here we try to assign the queues (family index and index) given what we know.
        if (protectedMemoryPrerequisite) {
            auto queueAssignment = getQueueAssignment(mImpl->mPhysicalDevice,
                    true /* requestProtected */,
                    driverConfig.asynchronousMode ==
                            AsynchronousMode::THREAD_PREFERRED /* requestAsync */);

            context.mProtectedMemorySupported = protectedMemoryPrerequisite &&
                                                queueAssignment.prtctd.family != INVALID_VK_INDEX;
        }
        // When available, VK_EXT_pipeline_protected_access is used to mark every pipeline as either
        // protected-only or unprotected-only, which allows the driver to avoid the overhead of
        // supporting protected memory in pipelines that never access it.
        context.mPipelineProtectedAccessSupported =
                context.mProtectedMemorySupported && hasPipelineProtectedAccess;
    }

    if (driverConfig.debugRegistry &&
            driverConfig.debugRegistry->hasProperty("d.vulkan.renderdoc_capture")) {
        driverConfig.debugRegistry->getProperty("d.vulkan.renderdoc_capture",
                &context.mRenderDocCaptureEnabled);
    }

    context.mRequiresSpecConstantWorkaround = VulkanContext::shouldUseSpecConstantWorkaround(
            context.mDriverProperties.driverID, context.getPhysicalDeviceVendorId(),
            context.mPhysicalDeviceProperties.properties.driverVersion,
            context.mDriverPropertiesSupported);
    // Test/debug override (not registered by Engine.cpp).
    if (driverConfig.debugRegistry &&
            driverConfig.debugRegistry->hasProperty("d.vulkan.spec_constant_workaround")) {
        driverConfig.debugRegistry->getProperty("d.vulkan.spec_constant_workaround",
                &context.mRequiresSpecConstantWorkaround);
    }

    // Check the availability of lazily allocated memory
    context.mLazilyAllocatedMemorySupported = false;
    // RenderDoc doesn't support lazy allocated memory
    if (!context.mRenderDocCaptureEnabled) {
        for (uint32_t i = 0, typeCount = context.mMemoryProperties.memoryTypeCount; i < typeCount;
                ++i) {
            VkMemoryType const type = context.mMemoryProperties.memoryTypes[i];
            if (type.propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) {
                context.mLazilyAllocatedMemorySupported = true;
                assert_invariant(type.propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                break;
            }
        }
    }

    context.mIsUnifiedMemoryArchitecture = hasUnifiedMemoryArchitecture(context.mMemoryProperties);
    context.mDepthStencilFormats = findAttachmentDepthStencilFormats(mImpl->mPhysicalDevice);
    assert_invariant(context.mDepthStencilFormats.size() > 0);
    context.mBlittableDepthStencilFormats =
            findBlittableDepthStencilFormats(mImpl->mPhysicalDevice);
    context.mFenceExportFlags = getFenceExportFlags();
}

QueueAssignment VulkanPlatform::getQueueAssignment(VkPhysicalDevice physicalDevice,
        bool requestProtectedQueue, bool requestAsyncQueue) const {
    FixedCapacityVector<VkQueueFamilyProperties> const queueFamiliesProperties =
            getPhysicalDeviceQueueFamilyPropertiesHelper(physicalDevice);
    FixedCapacityVector<QueueFamilyDescription> families(queueFamiliesProperties.size());
    for (uint32_t j = 0; j < queueFamiliesProperties.size(); ++j) {
        VkQueueFamilyProperties const& props = queueFamiliesProperties[j];

        families[j] = {
            .count = props.queueCount,
            .protectedUsed = 0,
            .unprotectedUsed = 0,
            .isGraphics = bool(props.queueFlags & VK_QUEUE_GRAPHICS_BIT),
            .isProtected = bool(props.queueFlags & VK_QUEUE_PROTECTED_BIT),
            .isTransfer =  bool(props.queueFlags & VK_QUEUE_TRANSFER_BIT)
        };
    }

    QueueAssignment assign = {};

    auto getQueueFamilyIndex = [&families](auto itr) {
        return std::distance(families.begin(), itr);
    };

    auto useAQueue = [](FixedCapacityVector<QueueFamilyDescription>::iterator itr,
                             bool isProtected) {
        uint32_t index = INVALID_VK_INDEX;
        if (isProtected) {
            index = itr->protectedUsed++;
        } else {
            index = itr->unprotectedUsed++;
        }
        return index;
    };

    // We need to account for the following queues (all need to be distinct).
    //  - unprotected, async queue
    //  - protected, graphics queue
    //  - unprotected, graphics queue
    using QueuePredicate = bool (*)(QueueFamilyDescription const&);
    QueuePredicate hasTransferQ = [](QueueFamilyDescription const& desc) -> bool {
        return !desc.isGraphics && desc.isTransfer &&
               desc.count > desc.protectedUsed + desc.unprotectedUsed;
    };
    QueuePredicate hasProtectedQ = [](QueueFamilyDescription const& desc) -> bool {
        return desc.isGraphics && desc.isProtected &&
               (desc.count > desc.protectedUsed + desc.unprotectedUsed);
    };
    QueuePredicate hasGraphicsQ = [](QueueFamilyDescription const& desc) -> bool {
        return desc.isGraphics && desc.count > desc.protectedUsed + desc.unprotectedUsed;
    };

    // Graphics queue
    {
        auto itr = std::find_if(families.begin(), families.end(), hasGraphicsQ);
        // We should have found a graphics queue.
        assert_invariant(itr != families.end());
        assign.graphics.family = getQueueFamilyIndex(itr);
        assign.graphics.index = useAQueue(itr, false /* protected */);
    }

    if (requestProtectedQueue) {
        auto itr = std::find_if(families.begin(), families.end(), hasProtectedQ);
        if (itr != families.end()) {
            assign.prtctd.family = getQueueFamilyIndex(itr);
            assign.prtctd.index = useAQueue(itr, true /* protected */);
        }
    }

    // Try to find an async queue.  Note that we prefer a separate transfer queue for the async
    // work, but if it's not available, then we'd use a graphics queue if that is present.
    if (requestAsyncQueue) {
        for (auto testFunc: { hasTransferQ, hasGraphicsQ }) {
            auto itr = std::find_if(families.begin(), families.end(), testFunc);
            if (itr != families.end()) {
                assign.async.family = getQueueFamilyIndex(itr);
                assign.async.index = useAQueue(itr, false /* protected */);
                break;
            }
        }
    }

    assign.descriptions = std::move(families);
    return assign;
}

void VulkanPlatform::createLogicalDeviceAndQueues(
        FixedCapacityVector<QueueFamilyDescription> const& queueFamilies,
        ExtensionSet const& deviceExtensions,
        VkPhysicalDeviceFeatures const& features,
        VkPhysicalDeviceVulkan11Features const& vk11Features,
        MiscDeviceFeatures const& requestedFeatures) noexcept {
    VulkanContext& context = mImpl->mContext;


    // At most 2 queues in one create info (graphics + async, or protected).
    float queuePriority[] = { 1.0f, 1.0f };
    VkDeviceCreateInfo deviceCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
    };
    FixedCapacityVector<const char*> requestExtensions;
    requestExtensions.reserve(deviceExtensions.size() + 1);

    // TODO: We don't really need this if we only ever expect headless swapchains.
    requestExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    for (auto const& ext: deviceExtensions) {
        requestExtensions.push_back(ext.data());
    }

    bool const requiresGpuPriority =
            requestedFeatures.gpuContextPriority != Platform::GpuContextPriority::DEFAULT;
    VkDeviceQueueGlobalPriorityCreateInfoKHR queuePriorityCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_KHR,
        .globalPriority = getVkQueueGlobalPriority(requestedFeatures.gpuContextPriority),
    };

    std::vector<VkDeviceQueueCreateInfo> queuesCreateInfos;
    bool hasProtectedQueue = false;

    for (uint32_t index = 0; index < queueFamilies.size(); ++index) {
        auto const& family = queueFamilies[index];

        // No assigned queues in this family.
        if (family.protectedUsed + family.unprotectedUsed == 0) {
            continue;
        }

        bool const hasProtected = family.protectedUsed > 0;
        hasProtectedQueue = hasProtectedQueue || hasProtected;

        VkDeviceQueueCreateInfo createInfo = {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = index,
            .queueCount = family.unprotectedUsed,
            .pQueuePriorities = &queuePriority[0],
        };

        if (requiresGpuPriority) {
            chainStruct(&createInfo, &queuePriorityCreateInfo);
        }

        if (hasProtected) {
            // Due to VUID-VkDeviceCreateInfo-queueFamilyIndex-02802, we need to use a separate
            // VkDeviceQueueCreateInfo.
            VkDeviceQueueCreateInfo protectedCreateInfo = createInfo;
            protectedCreateInfo.flags = createInfo.flags | VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
            protectedCreateInfo.queueCount = family.protectedUsed;
            queuesCreateInfos.push_back(protectedCreateInfo);
        }

        if (createInfo.queueCount > 0) {
            queuesCreateInfos.push_back(createInfo);
        }
    }

    deviceCreateInfo.queueCreateInfoCount = queuesCreateInfos.size();
    deviceCreateInfo.pQueueCreateInfos = queuesCreateInfos.data();

    // We could simply enable all supported features, but since that may have performance
    // consequences let's just enable the features we need.
    VkPhysicalDeviceFeatures enabledFeatures = {
        .depthClamp = features.depthClamp,
        .samplerAnisotropy = features.samplerAnisotropy,
        .textureCompressionETC2 = features.textureCompressionETC2,
        .textureCompressionBC = features.textureCompressionBC,
    };

    VkPhysicalDeviceFeatures2 enabledFeatures2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .features = enabledFeatures,
    };
    chainStruct(&deviceCreateInfo, &enabledFeatures2);

    VkPhysicalDeviceVulkan11Features enabledVk11Features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .multiview = vk11Features.multiview,
#if defined(__ANDROID__)
        .samplerYcbcrConversion = vk11Features.samplerYcbcrConversion,
#endif
    };
    chainStruct(&deviceCreateInfo, &enabledVk11Features);

    deviceCreateInfo.enabledExtensionCount = (uint32_t) requestExtensions.size();
    deviceCreateInfo.ppEnabledExtensionNames = requestExtensions.data();

    VkPhysicalDeviceDynamicRenderingFeaturesKHR dynamicRendering = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR,
        .dynamicRendering = requestedFeatures.dynamicRendering ? VK_TRUE : VK_FALSE,
    };
    if (setContains(deviceExtensions, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &dynamicRendering);
    }

    VkPhysicalDevicePortabilitySubsetFeaturesKHR portability = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR,
        .imageViewFormatSwizzle = VK_TRUE,
        .imageView2DOn3DImage = requestedFeatures.imageView2Don3DImage ? VK_TRUE : VK_FALSE,
        .mutableComparisonSamplers = VK_TRUE,
    };
    if (setContains(deviceExtensions, VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &portability);
    }

    VkPhysicalDeviceProtectedMemoryFeatures protectedMemory = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES,
        .protectedMemory = VK_TRUE,
    };
    if (hasProtectedQueue) {
        // Enable protected memory, if requested.
        chainStruct(&deviceCreateInfo, &protectedMemory);
    }

    VkPhysicalDevicePipelineProtectedAccessFeaturesEXT pipelineProtectedAccess = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_PROTECTED_ACCESS_FEATURES_EXT,
        .pipelineProtectedAccess = VK_TRUE,
    };
    if (setContains(deviceExtensions, VK_EXT_PIPELINE_PROTECTED_ACCESS_EXTENSION_NAME)) {
        assert_invariant(hasProtectedQueue);
        chainStruct(&deviceCreateInfo, &pipelineProtectedAccess);
    }

    VkPhysicalDeviceGlobalPriorityQueryFeaturesKHR globalPriority = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GLOBAL_PRIORITY_QUERY_FEATURES_KHR,
        .globalPriorityQuery = VK_TRUE,
    };
    if (requiresGpuPriority) {
        chainStruct(&deviceCreateInfo, &globalPriority);
    }

    if (setContains(deviceExtensions, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &context.mVertexInputDynamicStateFeatures);
    }

    if (setContains(deviceExtensions, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &context.mExtendedDynamicStateFeatures);
    }

    if (setContains(deviceExtensions, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &context.mExtendedDynamicState2Features);
    }

    if (setContains(deviceExtensions, VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &context.mColorWriteEnableFeatures);
    }

    if (setContains(deviceExtensions, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
        chainStruct(&deviceCreateInfo, &context.mMaintenance5);
    }

    // Enable pipeline binaries if supported by the device extensions
    if (setContains(deviceExtensions, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME) &&
        context.isPipelineBinarySupported()) {
        chainStruct(&deviceCreateInfo, &context.mPipelineBinaryFeatures);
    }

    // Note this part of the logic can take into account input from the frontend
    // of from the caller of the platform API, but for now just use the logic
    // of whether the extension is present. Right now the flag is off.
    if (false) {
        if (context.isPipelineBinarySupported()) {
            context.mPipelineCacheEvictionPolicy = 
                PipelineCacheEvictionPolicy::SIZE;
        } else {
            context.mPipelineCacheEvictionPolicy = 
                PipelineCacheEvictionPolicy::COUNT;
        }
    }

    VkPhysicalDeviceHostQueryResetFeaturesEXT hostQueryReset = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES_EXT,
        .hostQueryReset = VK_TRUE,
    };
    if (setContains(deviceExtensions, VK_EXT_HOST_QUERY_RESET_EXTENSION_NAME)) {
        assert_invariant(context.isHostQueryResetSupported());
        chainStruct(&deviceCreateInfo, &hostQueryReset);
    }

    mImpl->mDevice = createVkDevice(deviceCreateInfo);
}

bool VulkanPlatform::isPresentationTimeSupported() const noexcept {
    // VulkanPlatformSurfaceSwapChain::present() forwards the presentation time through
    // VK_GOOGLE_display_timing, which is the only mechanism the default swapchain implementation
    // supports. That extension is only ever requested on Android, so this is false everywhere
    // else.
    return mImpl->mContext.isGoogleDisplayTimingEnabled();
}

void VulkanPlatform::setPresentationTime(int64_t presentTime) noexcept {
    mImpl->mPresentationTime = presentTime;
}

} // namespace filament::backend
