/*
 * Copyright (C) 2021 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANBLITTER_H
#define TNT_FILAMENT_BACKEND_VULKANBLITTER_H

#include "VulkanCommands.h"
#include "VulkanContext.h"

#include <utils/compiler.h>

namespace filament::backend {

class VulkanBlitter {
public:
    VulkanBlitter(VkPhysicalDevice physicalDevice, VulkanCommands* commands) noexcept;

    void copy(VulkanAttachment dst, VkOffset3D dstOffset,
            VulkanAttachment src, VkOffset3D srcOffset,
            VkExtent3D extent);

    void blit(VkFilter filter,
            VulkanAttachment dst, const VkOffset3D* dstRectPair,
            VulkanAttachment src, const VkOffset3D* srcRectPair);

    void resolve(VulkanAttachment dst, VulkanAttachment src);

    void terminate() noexcept;

private:
    UTILS_UNUSED VkPhysicalDevice mPhysicalDevice;
    VulkanCommands* mCommands;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANBLITTER_H
