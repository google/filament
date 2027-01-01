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

#include "VulkanAsyncHandles.h"

#include "VulkanFencePool.h"

#include <backend/DriverEnums.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

using namespace bluevk;

namespace filament::backend {

VulkanCmdFence::VulkanCmdFence(VkFence fence, std::function<void(VkFence)> recycleFn)
    : mFence(fence), mRecycleFn(recycleFn) {
}

VulkanCmdFence::~VulkanCmdFence() {
    if (mRecycleFn != nullptr) {
        mRecycleFn(mFence);
    }
}

std::shared_ptr<VulkanCmdFence> VulkanCmdFence::completed() noexcept {
    auto cmdFence = std::make_shared<VulkanCmdFence>(VK_NULL_HANDLE);
    cmdFence->mStatus = VK_SUCCESS;
    return cmdFence;
}

void VulkanCmdFence::refreshStatus(VkDevice device) {
    if (mFence != VK_NULL_HANDLE) {
        VkResult const status = vkGetFenceStatus(device, mFence);
        if (status == VK_SUCCESS) {
            setStatus(status);
        } else if (status < 0) {
            fail(status);
        }
    }
}

FenceStatus VulkanCmdFence::wait(VkDevice device, uint64_t const timeout,
    std::chrono::steady_clock::time_point const until) {
    {
        // Hold the fence until we've determined we've checked the status, and
        // want to wait on the fence.
        std::shared_lock rl(mLock);

        // If the vulkan fence has not been submitted yet, we need to wait for that before we
        // can use vkWaitForFences()
        if (mStatus == VK_INCOMPLETE) {
            bool const success = mCond.wait_until(rl, until, [this] {
                // Internally we use the VK_INCOMPLETE status to mean "not yet submitted".
                // When this fence gets submitted, its status changes to VK_NOT_READY.
                return mStatus != VK_INCOMPLETE || mCanceled;
            });
            if (!success) {
                // !success indicates a timeout or cancel
                return mCanceled ? FenceStatus::ERROR : FenceStatus::TIMEOUT_EXPIRED;
            }
        }

        // The fence could have already signaled, avoid calling into vkWaitForFences()
        if (mStatus == VK_SUCCESS) {
            return FenceStatus::CONDITION_SATISFIED;
        }

        // Or it could have been canceled, return immediately
        if (mCanceled) {
            return FenceStatus::ERROR;
        }
    }

    // If we're here, we know that vkQueueSubmit has been called (because it sets the status
    // to VK_NOT_READY).
    // However, since we're going to wait on the fence, and because the fence is guaranteed
    // to stay in scope as long as this VulkanCmdFence is still alive, we do not need a lock
    // here.
    VkResult const status = vkWaitForFences(device, 1, &mFence, VK_TRUE, timeout);
    if (status == VK_TIMEOUT) {
        return FenceStatus::TIMEOUT_EXPIRED;
    }

    if (status == VK_SUCCESS) {
        setStatus(status);
        return FenceStatus::CONDITION_SATISFIED;
    }

    if (status < 0) {
        fail(status);
    }
    return FenceStatus::ERROR; // not supported
}

void VulkanCmdFence::swapRecycleFn(std::function<void(VkFence)> recycleFn) {
    mRecycleFn = recycleFn;
}

} // namespace filament::backend
