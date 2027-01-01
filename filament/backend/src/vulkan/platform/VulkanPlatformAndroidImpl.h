/*
 * Copyright (C) 2027 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_PLATFORM_VULKANPLATFORMANDROIDIMPL_H
#define TNT_FILAMENT_BACKEND_VULKAN_PLATFORM_VULKANPLATFORMANDROIDIMPL_H

#include <backend/platforms/VulkanPlatformAndroid.h>

#include <cstdint>

namespace filament::backend {

// The platform that Filament creates when the app doesn't provide one. Unlike in the public class,
// nothing can derive from this one, so it's free to bypass the overridable functions.
class VulkanPlatformAndroidImpl final : public VulkanPlatformAndroid {
public:
    using VulkanPlatformAndroid::createVkImageFromExternal;
    ImageData createVkImageFromExternal(ExternalImageHandleRef image, uint32_t logicalWidth,
            uint32_t logicalHeight, ExternalImageMetadata const& metadata) const override;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKAN_PLATFORM_VULKANPLATFORMANDROIDIMPL_H
