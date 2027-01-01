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

#include <cstdint>
#include <deque>
#include <memory>
#include <utility>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend {

/**
 * Manages the lifecycle for VkFence objects. Thread-safe so fences whose last shared_ptr
 * reference is dropped from a caller/worker thread (e.g. VulkanDriver::fenceWait on the main or
 * FrameInfoGpuComplete thread) can be safely returned to the pool.
 *
 * Every VulkanCmdFence that the pool hands out shares its ownership, so that a fence can be
 * released at any time relative to terminate(), including while terminate() is running on another
 * thread. This does not keep the VkDevice alive: every VulkanCmdFence, including the ones held
 * outside of the backend, must be destroyed before vkDestroyDevice().
 */
class VulkanFencePool : public std::enable_shared_from_this<VulkanFencePool> {
    // Only create() can make one of these, which guarantees that a shared_ptr owns the pool.
    struct Passkey {
        explicit Passkey() = default;
    };

public:
    static std::shared_ptr<VulkanFencePool> create(VulkanContext const& context, VkDevice device,
            uint32_t minPoolSize);

    VulkanFencePool(Passkey, VulkanContext const& context, VkDevice device, uint32_t minPoolSize);

    // Acquires a shareable fence status object that contains
    // a fence acquired from the pool. The fence status will
    // be cleared, and the fence reclaimed, once the shared_ptr
    // goes out of scope.
    std::shared_ptr<VulkanCmdFence> acquireFenceStatus() noexcept;

    // Destroys the fences that have been idle for a few frames, down to the minimum pool size.
    // This advances the age of the idle fences, so it should be called once per frame.
    void gc() noexcept;

    // Destroys all idle fences. The fences that are still in use are destroyed when they are
    // released. No fence can be acquired after this.
    void terminate() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;

    // Allows a VulkanCmdFence to release its fence when it is destroyed.
    friend struct VulkanCmdFence;

    // Acquires a fence from the pool. This is private because every fence must be released.
    // Instead, users can use acquireFenceStatus(), which releases its fence on destruction.
    VkFence acquireFence() noexcept UTILS_REQUIRES(mMutex);

    // Releases a fence back into the pool, or destroys it if the pool has been terminated. Called
    // on any thread by the destructor of a VulkanCmdFence created by this pool.
    void releaseFence(VkFence fence) noexcept;

    // Allocates a fence within the pool. This is done when there are no free fences
    // available to give out in acquireFence().
    VkFence allocateFence() const noexcept;

    // Releases a fence from the pool. This is done when there are many idle fences,
    // as well as when the pool is terminated.
    void destroyFence(VkFence fence) const noexcept;

    // Must not be used after terminate(). The VkDevice of a shared context can outlive this
    // context, in which case a fence can still be released once the context is gone.
    VulkanContext const& mContext;
    const VkDevice mDevice;
    const uint32_t mMinPoolSize;
    utils::Mutex mMutex;
    std::deque<std::pair<uint64_t, VkFence>> mFences UTILS_GUARDED_BY(mMutex);
    uint32_t mNumFences UTILS_GUARDED_BY(mMutex) = 0;
    uint64_t mCurrFrame UTILS_GUARDED_BY(mMutex) = 0;
    bool mTerminated UTILS_GUARDED_BY(mMutex) = false;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANFENCEPOOL_H
