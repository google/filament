/*
 * Copyright (C) 2024 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_UTILS_HELPER_H
#define TNT_FILAMENT_BACKEND_VULKAN_UTILS_HELPER_H

#include "vulkan/VulkanConstants.h"

#include <backend/DriverEnums.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/bitset.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Panic.h>

#include <cstdint>

namespace filament::backend::fvkutils {

struct ProtectedMemorySupportParams {
    bool featureFlagEnabled = true;
    bool sharedContext = false;
    bool physicalDeviceProtectedMemory = false;
    bool physicalDevicePipelineProtectedAccess = false;
    uint32_t vendorId = 0;
    VkDriverId driverId = VK_DRIVER_ID_MAX_ENUM;
};

struct ProtectedMemorySupportResult {
    bool protectedMemorySupported = false;
    bool pipelineProtectedAccessSupported = false;
};

// Returns whether protected memory is enabled by the feature flag manager, defaulting to true
// when no FeatureFlagManager is provided.
inline bool isProtectedMemoryFeatureFlagEnabled(
        utils::FeatureFlagManager const* featureFlagManager) noexcept {
    return featureFlagManager
            ? featureFlagManager->features.backend.vulkan.enable_protected_memory
            : true;
}

// Evaluates whether protected memory prerequisites (feature flag, device capability, and
// vendor/driver workarounds) are met before requesting a protected graphics queue.
inline bool shouldRequestProtectedMemory(ProtectedMemorySupportParams const& params) noexcept {
    constexpr uint32_t kVendorArm = 0x13B5;
    constexpr uint32_t kVendorIntel = 0x8086;
    bool const isARM = params.vendorId == kVendorArm;
    bool const isIntel = params.vendorId == kVendorIntel;
    bool const isMesaPanVK = params.driverId == VK_DRIVER_ID_MESA_PANVK;
    bool const isARMProprietary = isARM && !isMesaPanVK;

    return params.featureFlagEnabled && !params.sharedContext &&
           params.physicalDeviceProtectedMemory &&
           (!isARMProprietary || params.physicalDevicePipelineProtectedAccess) && !isIntel;
}

// Computes final protected memory and VK_EXT_pipeline_protected_access enablement given
// device/flag prerequisites and whether a protected graphics queue family was found.
inline ProtectedMemorySupportResult resolveProtectedMemorySupport(
        ProtectedMemorySupportParams const& params, bool hasProtectedQueue) noexcept {
    bool const protectedMemorySupported = shouldRequestProtectedMemory(params) && hasProtectedQueue;
    return {
        .protectedMemorySupported = protectedMemorySupported,
        .pipelineProtectedAccessSupported =
                protectedMemorySupported && params.physicalDevicePipelineProtectedAccess,
    };
}

inline bool equivalent(const VkRect2D& a, const VkRect2D& b) {
    // These are all integers so there's no need for an epsilon.
    return a.extent.width == b.extent.width && a.extent.height == b.extent.height &&
           a.offset.x == b.offset.x && a.offset.y == b.offset.y;
}

inline bool equivalent(const VkExtent2D& a, const VkExtent2D& b) {
    return a.height == b.height && a.width == b.width;
}

// Helper function for the vkEnumerateX methods. These methods have the format of
// VkResult vkEnumerateX(InputType1 arg1, InputTyp2 arg2, ..., uint32_t* size,
//         OutputType* output_arg)
// Instead of macros and explicitly listing the template params, Variadic Template was also
// considered, but because the "variadic" part of the vk methods (i.e. the inputs) are before the
// non-variadic parts, this breaks the template type matching logic. Hence, we use a macro approach
// here.
#define EXPAND_ENUM(...)                                                                           \
    uint32_t size = 0;                                                                             \
    VkResult result = func(__VA_ARGS__, nullptr);                                                  \
    if (result != VK_SUCCESS) {                                                                    \
        FVK_LOGE << "enumerate size error=" << static_cast<int32_t>(result);                       \
        return {};                                                                                 \
    }                                                                                              \
    utils::FixedCapacityVector<OutType> ret(size);                                                 \
    result = func(__VA_ARGS__, ret.data());                                                        \
    if (result != VK_SUCCESS) {                                                                    \
        FVK_LOGE << "enumerate error=" << static_cast<int32_t>(result);                            \
        return {};                                                                                 \
    }                                                                                              \
    return std::move(ret);

#define EXPAND_ENUM_NO_ARGS() EXPAND_ENUM(&size)
#define EXPAND_ENUM_ARGS(...) EXPAND_ENUM(__VA_ARGS__, &size)

template <typename OutType>
utils::FixedCapacityVector<OutType> enumerate(VKAPI_ATTR VkResult (*func)(uint32_t*, OutType*)) {
    EXPAND_ENUM_NO_ARGS();
}

template <typename InType, typename OutType>
utils::FixedCapacityVector<OutType> enumerate(
        VKAPI_ATTR VkResult (*func)(InType, uint32_t*, OutType*), InType inData) {
    EXPAND_ENUM_ARGS(inData);
}

template <typename InTypeA, typename InTypeB, typename OutType>
utils::FixedCapacityVector<OutType> enumerate(
        VKAPI_ATTR VkResult (*func)(InTypeA, InTypeB, uint32_t*, OutType*), InTypeA inDataA,
        InTypeB inDataB) {
    EXPAND_ENUM_ARGS(inDataA, inDataB);
}

#undef EXPAND_ENUM
#undef EXPAND_ENUM_NO_ARGS
#undef EXPAND_ENUM_ARGS

} // namespace filament::backend::fvkutils

#endif // TNT_FILAMENT_BACKEND_VULKAN_UTILS_HELPER_H
