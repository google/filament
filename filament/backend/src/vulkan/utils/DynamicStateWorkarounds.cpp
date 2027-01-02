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

#include "vulkan/utils/DynamicStateWorkarounds.h"

#include <bluevk/BlueVK.h>

#include <stdint.h>

namespace filament::backend::fvkutils {

DynamicStateWorkarounds getDynamicStateWorkarounds(uint32_t const vendorID,
        VkDriverId const driverID, uint32_t const driverVersion) noexcept {
    // The open source and virtualized drivers also report the vendor of the GPU, but they have
    // their own versions. The driver ID is only known with Vulkan 1.2 or VK_KHR_driver_properties.
    auto const isProprietary = [=](uint32_t const vendor, VkDriverId const proprietaryID) {
        return vendorID == vendor && (driverID == VkDriverId(0) || driverID == proprietaryID);
    };
    bool const isARMProprietary = isProprietary(0x13B5, VK_DRIVER_ID_ARM_PROPRIETARY);
    bool const isQualcommProprietary = isProprietary(0x5143, VK_DRIVER_ID_QUALCOMM_PROPRIETARY);
    bool const isPowerVRProprietary = isProprietary(0x1010, VK_DRIVER_ID_IMAGINATION_PROPRIETARY);
    bool const isSamsungProprietary = isProprietary(0x144D, VK_DRIVER_ID_SAMSUNG_PROPRIETARY);

    // Most of these come from ANGLE, see supportsVertexInputDynamicState and
    // supportsExtendedDynamicState in its vk_renderer.cpp.
    DynamicStateWorkarounds workarounds;

    if (isARMProprietary) {
        // The errata are in https://developer.arm.com/documentation/SDEN-3735689.
        // - Before r44p1, the state isn't always kept when a pipeline is bound (erratum 3809538).
        workarounds.setStateAfterPipelineBind = driverVersion < VK_MAKE_VERSION(44, 1, 0);
        // - Before r48, the strides of the vertex buffers can be applied to the wrong buffers.
        workarounds.disableVertexInputDynamicState = driverVersion < VK_MAKE_VERSION(48, 0, 0);
        // - http://issuetracker.google.com/336411904. Some GPUs have regressions from r46 to r51.
        workarounds.disableExtendedDynamicState2 = driverVersion < VK_MAKE_VERSION(51, 0, 0);
        // - Before r52, vkCmdSetCullMode() also culls points and lines.
        workarounds.disableExtendedDynamicState = driverVersion < VK_MAKE_VERSION(52, 0, 0);
    }

    if (isQualcommProprietary) {
        // http://anglebug.com/381384988
        workarounds.disableVertexInputDynamicState = driverVersion < VK_MAKE_VERSION(512, 777, 0);
    }

    if (isPowerVRProprietary) {
        // http://issuetracker.google.com/469320616. It works, but it's slow.
        workarounds.disableVertexInputDynamicState = true;
        // http://issuetracker.google.com/472763050. The dynamic topology has rendering issues.
        workarounds.disableExtendedDynamicState = true;
    }

    if (isSamsungProprietary) {
        // The dynamic topology is buggy without VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, which
        // isn't used.
        workarounds.disableExtendedDynamicState = true;
    }

    if (driverID == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS) {
        // http://anglebug.com/42265637
        workarounds.disableVertexInputDynamicState = true;
    }

    return workarounds;
}

} // namespace filament::backend::fvkutils
