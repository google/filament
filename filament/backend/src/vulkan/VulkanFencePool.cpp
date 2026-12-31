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

#include "VulkanFencePool.h"

#include "VulkanConstants.h"

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

static constexpr uint32_t TIME_BEFORE_EVICTION = 3;

}  // namespace

std::shared_ptr<VulkanFencePool> VulkanFencePool::create(VulkanContext const& context,
        VkDevice device, uint32_t minPoolSize) {
    return std::make_shared<VulkanFencePool>(Passkey{}, context, device, minPoolSize);
}

VulkanFencePool::VulkanFencePool(Passkey,
                                 VulkanContext const& context,
                                 VkDevice device,
                                 uint32_t minPoolSize)
    : mContext(context), mDevice(device), mMinPoolSize(minPoolSize)
{
    for (size_t i = 0; i < minPoolSize; ++i) {
        VkFence fence = allocateFence();
        assert_invariant(fence != VK_NULL_HANDLE);
        if (fence != VK_NULL_HANDLE) {
            mFences.push_back(std::make_pair(mCurrFrame, fence));
        }
    }
    mNumFences = mFences.size();  // Only count the fences we successfully acquired.
}

std::shared_ptr<VulkanCmdFence> VulkanFencePool::acquireFenceStatus() noexcept {
    utils::LockGuard const lock(mMutex);
    assert_invariant(!mTerminated);
    return std::make_shared<VulkanCmdFence>(acquireFence(), shared_from_this());
}

void VulkanFencePool::gc() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("vulkanfencepool::gc");
    utils::LockGuard const lock(mMutex);

    ++mCurrFrame;
    while (mNumFences > mMinPoolSize && !mFences.empty() &&
           mFences.front().first + TIME_BEFORE_EVICTION < mCurrFrame) {
        destroyFence(mFences.front().second);
        mFences.pop_front();
        --mNumFences;
    }

    FVK_SYSTRACE_END();
}

void VulkanFencePool::terminate() noexcept {
    utils::LockGuard const lock(mMutex);
    // From now on, releaseFence() destroys the fences instead of returning them to the pool.
    mTerminated = true;

    for (const auto& fence : mFences) {
        destroyFence(fence.second);
    }
    mFences.clear();
    mNumFences = 0;
}

VkFence VulkanFencePool::acquireFence() noexcept {
    if (!mFences.empty()) {
        VkFence fence = mFences.back().second;
        mFences.pop_back();
        return fence;
    } else {
        VkFence fence = allocateFence();
        FILAMENT_CHECK_POSTCONDITION(fence != VK_NULL_HANDLE);
        ++mNumFences;
        return fence;
    }
}

void VulkanFencePool::releaseFence(VkFence fence) noexcept {
    // This only happens if fence allocation failed, which is a fairly
    // major issue.
    FILAMENT_CHECK_PRECONDITION(fence != VK_NULL_HANDLE);

    utils::LockGuard const lock(mMutex);
    if (UTILS_UNLIKELY(mTerminated)) {
        destroyFence(fence);
        return;
    }
    // Reset the fence before returning it to the pool of available
    // fences.
    if (VkResult const result = vkResetFences(mDevice, 1, &fence);
            UTILS_UNLIKELY(result != VK_SUCCESS)) {
        // The fence might still be signaled, in which case it cannot be submitted again.
        FVK_LOGW << "Failed to reset fence: " << result << "; destroying it.";
        destroyFence(fence);
        --mNumFences;
        return;
    }
    mFences.push_back(std::make_pair(mCurrFrame, fence));
}

VkFence VulkanFencePool::allocateFence() const noexcept {
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo createInfo {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .pNext = VK_NULL_HANDLE,
        .flags = 0,
    };
    VkExportFenceCreateInfo exportFenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
        .handleTypes = mContext.getFenceExportFlags()
    };
    // Necessary to guard this. Otherwise, swiftshader would throw an error.
    if (mContext.getFenceExportFlags()) {
        createInfo.pNext = &exportFenceCreateInfo;
    }
    VkResult res = vkCreateFence(mDevice, &createInfo, VKALLOC, &fence);
    if (res != VK_SUCCESS) {
        FVK_LOGE << "Failed to create fence: " << res << "; skipping. This may cause issues later.";
        return VK_NULL_HANDLE;
    }
    return fence;
}

void VulkanFencePool::destroyFence(VkFence fence) const noexcept {
    vkDestroyFence(mDevice, fence, VKALLOC);
}

} // namespace filament::backend
