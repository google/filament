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

#ifndef TNT_FILAMENT_BACKEND_VULKANASYNCHANDLES_H
#define TNT_FILAMENT_BACKEND_VULKANASYNCHANDLES_H

#include "DriverBase.h"

#include "vulkan/memory/Resource.h"

#include <backend/DriverEnums.h>
#include <backend/Platform.h>

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/Mutex.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace filament::backend {

class VulkanFencePool;
class VulkanQueryManager;

// Wrapper to enable use of shared_ptr for implementing shared ownership of low-level Vulkan fences.
struct VulkanCmdFence {
    explicit VulkanCmdFence(VkFence fence,
                            std::function<void(VkFence)> recycleFn = nullptr);
    ~VulkanCmdFence();

    // Creates a VulkanCmdFence with its status set to VK_SUCCESS. It holds
    // a null handle; it is assumed that any user of this object will avoid
    // using the fence handle directly if getStatus() returns VK_SUCCESS, as
    // in that case, it's likely the fence is being reused for other passes,
    // and is not in the expected state anyway.
    static std::shared_ptr<VulkanCmdFence> completed() noexcept;

    // Updates the status to reflect the fact that the underlying fence was
    // used in a submission.
    inline void markSubmitted() {
        setStatus(VK_NOT_READY);
    }

    // Checks the underlying fence to see if the underlying process is complete.
    // Updates the underlying status if the fence has signaled.
    void refreshStatus(VkDevice device);

    inline VkFence getVkFence() {
        return mFence;
    }

    // Checks what the status of the fence is. Note: refreshStatus() should be called
    // prior to getStatus(), either on tick() or directly prior. This method will
    // not proactively check if the fence has signaled since the status was last set.
    VkResult getStatus() {
        std::shared_lock const rl(mLock);
        return mStatus;
    }

    FenceStatus wait(VkDevice device, uint64_t timeout,
        std::chrono::steady_clock::time_point until);

    void cancel() {
        std::lock_guard const l(mLock);
        mCanceled = true;
        mCond.notify_all();
    }

    void fail(VkResult const error) {
        std::lock_guard const l(mLock);
        mStatus = error;
        mCanceled = true;
        mCond.notify_all();
    }

private:
    // The lifecycle of this object will often be managed by a
    // VulkanFencePool. This allows it to update the recycle function
    // when the pool is being terminated.
    friend class VulkanFencePool;

    // Updates the status of the fence, notifying all listeners of
    // mCond.
    void setStatus(VkResult const value) {
        std::lock_guard const l(mLock);
        mStatus = value;
        mCond.notify_all();
    }

    // Used by the fence pool when it terminates, essentially
    // used to transfer ownership of the VkFence from the fence pool
    // to this VulkanCmdFence.
    void swapRecycleFn(std::function<void(VkFence)> recycleFn);

    std::shared_mutex mLock; // NOLINT(*-include-cleaner)
    std::condition_variable_any mCond;
    bool mCanceled = false;
    // Internally we use the VK_INCOMPLETE status to mean "not yet submitted". When this fence
    // gets submitted, its status changes to VK_NOT_READY. Finally, when the GPU actually
    // finishes executing the command buffer, the status changes to VK_SUCCESS.
    VkResult mStatus{ VK_INCOMPLETE };
    VkFence const mFence;

    std::function<void(VkFence)> mRecycleFn;
};

struct VulkanFence : public HwFence, fvkmemory::ThreadSafeResource {
    VulkanFence() {}

    void setFence(std::shared_ptr<VulkanCmdFence> fence) {
        sharedFence = std::move(fence);
    }

    std::pair<std::shared_ptr<VulkanCmdFence>, bool> getStatus() const {
        return { sharedFence, canceled };
    }

    void cancel() const {
        if (sharedFence) {
            sharedFence->cancel();
        }
        canceled = true;
    }

private:
    mutable bool canceled = false;
    std::shared_ptr<VulkanCmdFence> sharedFence;
};

struct VulkanSync : fvkmemory::ThreadSafeResource, public HwSync {
    struct CallbackData {
        CallbackHandler* handler;
        Platform::SyncCallback cb;
        Platform::Sync* sync;
        void* userData;
    };

    VulkanSync() {}
    utils::Mutex lock;
    std::vector<std::unique_ptr<CallbackData>> conversionCallbacks;
};

// A pair of timestamp queries in VulkanQueryManager's VkQueryPool, at indices 2 * index and
// 2 * index + 1, together with the fences of the command buffers that wrote to them. The two
// fences differ when the start and stop timestamps were recorded in different command buffers,
// and stopping is null if the pair was never ended.
struct VulkanQueryPair {
    static constexpr uint32_t INVALID = UINT32_MAX;

    uint32_t index = INVALID;
    std::shared_ptr<VulkanCmdFence> starting;
    std::shared_ptr<VulkanCmdFence> stopping;
};

struct VulkanTimerQuery : public HwTimerQuery, fvkmemory::ThreadSafeResource {
    VulkanTimerQuery() = default;

private:
    // All of the state is owned and managed by VulkanQueryManager.
    friend class VulkanQueryManager;

    // Guards the state shared between the backend thread, which binds query pairs, and the
    // thread calling getTimerQueryValue, which reads them.
    utils::Mutex mMutex;
    // The query pair bound by the most recent beginTimerQuery. Its index is INVALID if the timer
    // has never been begun or if its last begin failed.
    VulkanQueryPair mPair UTILS_GUARDED_BY(mMutex);
    // True if the last beginTimerQuery failed because no query pair was free.
    bool mFailed UTILS_GUARDED_BY(mMutex) = false;

    // True between a beginTimerQuery and its matching endTimerQuery. Backend thread only.
    bool mActive = false;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANHASYNCANDLES_H
