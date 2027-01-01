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

#ifndef TNT_FILAMENT_BACKEND_VULKANFENCEPOOL_H
#define TNT_FILAMENT_BACKEND_VULKANFENCEPOOL_H

#include "VulkanAsyncHandles.h"
#include "VulkanContext.h"

#include <utils/compiler.h>
#include <utils/Mutex.h>

#include <deque>
#include <utility>
#include <vector>

namespace filament::backend {

/**
 * Manages the lifecycle for VkFence objects. Thread-safe so fences whose last shared_ptr
 * reference is dropped from a caller/worker thread (e.g. VulkanDriver::fenceWait on the main or
 * FrameInfoGpuComplete thread) can be safely returned to the pool.
 */
class VulkanFencePool {
public:
    // Creates `minPoolSize` fences up front. The pool grows on demand, and gc() shrinks it back to
    // that size.
    VulkanFencePool(VulkanContext const& context, VkDevice device, uint32_t minPoolSize);

    // Acquires a shareable fence status object that contains
    // a fence acquired from the pool. The fence status will
    // be cleared, and the fence reclaimed, once the shared_ptr
    // goes out of scope.
    std::shared_ptr<VulkanCmdFence> acquireFenceStatus() noexcept;

    // Forgets the cmdFences that are no longer alive. This does not destroy any fence.
    void removeExpiredStatuses() noexcept;

    // Destroys the fences that have been idle for more than FVK_MAX_SYNC_OBJECT_AGE frames, as long
    // as the pool is larger than its minimum size. Must be called once per frame.
    void gc() noexcept;

    // Destroys all of the idle fences.
    void evictAll() noexcept;

    // Reclaims fences from all fenceStatus objects, and then clears the
    // fence list.
    void terminate() noexcept;

private:
    // Acquires a fence from the pool. This is private because we need mechanisms
    // to ensure that all fences are returned *during* terminate. Instead, users
    // can use acquireFenceStatus(), which tracks fences.
    VkFence acquireFence() noexcept UTILS_REQUIRES(mMutex);

    // Releases a fence back into the pool. Typically done in the recycle function
    // of a VulkanCmdFence created by this pool.
    void releaseFence(VkFence fence, bool submitted) noexcept;

    // Allocates a fence within the pool. This is done when there are no free fences
    // available to give out in acquireFence().
    VkFence allocateFence() const noexcept;

    // Releases a fence from the pool. This is done when there are many idle fences,
    // as well as when the pool is terminated.
    void destroyFence(VkFence fence) const noexcept;

    VulkanContext const& mContext;
    const VkDevice mDevice;
    const uint32_t mMinPoolSize;
    utils::Mutex mMutex;
    std::deque<std::pair<uint64_t, VkFence>> mFences UTILS_GUARDED_BY(mMutex);
    std::vector<std::weak_ptr<VulkanCmdFence>> mFenceStatuses UTILS_GUARDED_BY(mMutex);
    uint32_t mNumFences UTILS_GUARDED_BY(mMutex) = 0;
    uint64_t mCurrFrame UTILS_GUARDED_BY(mMutex) = 0;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANFENCEPOOL_H
