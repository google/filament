/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_VULKANSEMAPHOREMANAGER_H
#define TNT_FILAMENT_BACKEND_VULKAN_VULKANSEMAPHOREMANAGER_H

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/VulkanSemaphore.h"

#include <bluevk/BlueVK.h>

#include <cstdint>
#include <deque>
#include <utility>

namespace filament::backend {

// Recycles semaphores. The pool grows on demand, and gc() shrinks it back to a small size.
class VulkanSemaphoreManager {
public:
    using Semaphore = fvkmemory::resource_ptr<VulkanSemaphore>;

    VulkanSemaphoreManager(VkDevice device, fvkmemory::ResourceManager* resourceManager);
    ~VulkanSemaphoreManager() = default;

    void terminate();
    Semaphore acquire();

    // Destroys the semaphores that have been idle for more than FVK_MAX_SYNC_OBJECT_AGE frames, as
    // long as the pool is larger than its minimum size. Must be called once per frame.
    void gc();

    // Destroys all of the idle semaphores.
    void evictAll();

private:
    // Number of semaphores that are created up front, and that gc() does not go below.
    static constexpr uint32_t MIN_POOL_SIZE = 4;

    friend struct VulkanSemaphore;
    void recycle(VkSemaphore semaphore);
    void destroy(VkSemaphore semaphore);

    VkDevice mDevice;
    fvkmemory::ResourceManager* mResourceManager;
    // The idle semaphores with the frame they were recycled in, least recently used first.
    std::deque<std::pair<uint64_t, VkSemaphore>> mPool;
    // Counts both the idle semaphores and the ones in use.
    uint32_t mNumSemaphores = 0;
    uint64_t mCurrFrame = 0;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKAN_VULKANSEMAPHOREMANAGER_H
