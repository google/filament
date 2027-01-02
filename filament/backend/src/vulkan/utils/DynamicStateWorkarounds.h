/*
 * Copyright (C) 2026 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_UTILS_DYNAMICSTATEWORKAROUNDS_H
#define TNT_FILAMENT_BACKEND_VULKAN_UTILS_DYNAMICSTATEWORKAROUNDS_H

#include <bluevk/BlueVK.h>

#include <stdint.h>

namespace filament::backend::fvkutils {

// How to avoid the problems that a driver has with dynamic state. Each extension is disabled on its
// own, so a bug in one of them doesn't prevent from using the other ones.
struct DynamicStateWorkarounds {
    bool disableVertexInputDynamicState = false; // VK_EXT_vertex_input_dynamic_state
    bool disableExtendedDynamicState = false;    // VK_EXT_extended_dynamic_state
    bool disableExtendedDynamicState2 = false;   // VK_EXT_extended_dynamic_state2
    bool disableColorWriteEnable = false;        // VK_EXT_color_write_enable

    // Binding a pipeline can lose the dynamic state, including the one of Vulkan 1.0.
    bool setStateAfterPipelineBind = false;
};

// The arguments are the fields of VkPhysicalDeviceProperties and VkPhysicalDeviceDriverProperties.
DynamicStateWorkarounds getDynamicStateWorkarounds(uint32_t vendorID, VkDriverId driverID,
        uint32_t driverVersion) noexcept;

} // namespace filament::backend::fvkutils

#endif // TNT_FILAMENT_BACKEND_VULKAN_UTILS_DYNAMICSTATEWORKAROUNDS_H
