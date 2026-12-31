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

#include "VulkanSemaphoreManager.h"

#include "VulkanConstants.h"

#include <utils/Panic.h>

using namespace bluevk;

namespace {

VkSemaphore createSemaphore(VkDevice device) {
    VkSemaphore semaphore = VK_NULL_HANDLE;
    VkSemaphoreCreateInfo semaphoreInfo = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    VkResult const result = vkCreateSemaphore(device, &semaphoreInfo, VKALLOC, &semaphore);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "Unable to create semaphore." << " error=" << static_cast<int32_t>(result);
    return semaphore;
}

} // namespace

namespace filament::backend {

VulkanSemaphoreManager::VulkanSemaphoreManager(VkDevice device,
        fvkmemory::ResourceManager* resourceManager)
    : mDevice(device),
      mResourceManager(resourceManager) {
    for (size_t i = 0; i < MIN_POOL_SIZE; ++i) {
        mPool.emplace_back(mCurrFrame, createSemaphore(mDevice));
    }
    mNumSemaphores = MIN_POOL_SIZE;
}

void VulkanSemaphoreManager::terminate() {
    evictAll();
}

void VulkanSemaphoreManager::gc() {
    ++mCurrFrame;
    while (mNumSemaphores > MIN_POOL_SIZE && !mPool.empty() &&
            mPool.front().first + FVK_MAX_SYNC_OBJECT_AGE < mCurrFrame) {
        destroy(mPool.front().second);
        mPool.pop_front();
    }
}

void VulkanSemaphoreManager::evictAll() {
    for (auto const& [frame, semaphore] : mPool) {
        destroy(semaphore);
    }
    mPool.clear();
}

VulkanSemaphoreManager::Semaphore VulkanSemaphoreManager::acquire() {
    VkSemaphore semaphore;
    if (!mPool.empty()) {
        semaphore = mPool.back().second;
        mPool.pop_back();
    } else {
        semaphore = createSemaphore(mDevice);
        ++mNumSemaphores;
    }
    return Semaphore::construct(mResourceManager, this, semaphore);
}

void VulkanSemaphoreManager::recycle(VkSemaphore semaphore) {
    mPool.emplace_back(mCurrFrame, semaphore);
}

void VulkanSemaphoreManager::destroy(VkSemaphore semaphore) {
    vkDestroySemaphore(mDevice, semaphore, VKALLOC);
    --mNumSemaphores;
}

} // namespace filament::backend
