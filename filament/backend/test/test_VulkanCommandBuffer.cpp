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

#include "BackendTest.h"
#include "Skip.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanSemaphore.h"
#include "vulkan/VulkanSemaphoreManager.h"

#include <backend/platforms/VulkanPlatform.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <vector>

namespace test {

using namespace filament::backend;

namespace {

constexpr size_t HANDLE_ARENA_SIZE = 1024 * 1024;

} // namespace

// Two command buffer pools that share an age counter, like the regular and the protected pools of
// VulkanCommands. Both use the graphics queue, so that this runs on devices that do not support
// protected content.
class VulkanCommandBufferTest : public BackendTest {
protected:
    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan command buffers");

        auto const* platform = static_cast<VulkanPlatform const*>(getPlatform());
        mResourceManager = std::make_unique<fvkmemory::ResourceManager>(HANDLE_ARENA_SIZE,
                /*disableUseAfterFreeCheck=*/false, /*disablePoolHandleTags=*/false);
        mSemaphoreManager = std::make_unique<VulkanSemaphoreManager>(platform->getDevice(),
                mResourceManager.get());
        for (auto& pool: mPools) {
            pool = std::make_unique<CommandBufferPool>(mContext, platform->getDevice(),
                    platform->getGraphicsQueue(), platform->getGraphicsQueueFamilyIndex(),
                    mSemaphoreManager.get(), /*isProtected=*/false, mAgeCounter, [] {});
        }
        mResource = mSemaphoreManager->acquire();
        mThreadSafeResource =
                fvkmemory::resource_ptr<VulkanFence>::construct(mResourceManager.get());
    }

    void TearDown() override {
        if (!mResourceManager) {
            return;
        }
        for (auto& pool: mPools) {
            pool.reset();
        }
        mSubmitted.clear();
        mResource = {};
        mThreadSafeResource = {};
        mResourceManager->terminate();
        mSemaphoreManager->terminate();
    }

    void acquireBoth(VulkanCommandBuffer& commands) {
        commands.acquire(mResource);
        commands.acquire(mThreadSafeResource);
    }

    void submit(CommandBufferPool& pool) {
        // Nothing waits on the semaphore, so hold it to prevent it from being signaled again.
        mSubmitted.push_back(pool.flush());
    }

    static void waitAndReclaim(CommandBufferPool& pool) {
        pool.wait();
        pool.gc();
    }

    // Expects that command buffers hold `count` references to each resource.
    void expectHeld(size_t count) {
        // This fixture holds the other reference.
        EXPECT_EQ(mResource->getCount(), count + 1);
        EXPECT_EQ(mThreadSafeResource->getCount(), count + 1);
    }

    VulkanContext mContext;
    fvkutils::CommandBufferAgeCounter mAgeCounter;
    std::unique_ptr<fvkmemory::ResourceManager> mResourceManager;
    std::unique_ptr<VulkanSemaphoreManager> mSemaphoreManager;
    std::unique_ptr<CommandBufferPool> mPools[2];
    std::vector<fvkmemory::resource_ptr<VulkanSemaphore>> mSubmitted;

    fvkmemory::resource_ptr<VulkanSemaphore> mResource;
    fvkmemory::resource_ptr<VulkanFence> mThreadSafeResource;
};

TEST_F(VulkanCommandBufferTest, AcquireHoldsResourceOnce) {
    CommandBufferPool& pool = *mPools[0];
    acquireBoth(pool.getRecording());
    acquireBoth(pool.getRecording());
    acquireBoth(pool.getRecording());
    expectHeld(1);

    submit(pool);
    expectHeld(1);

    waitAndReclaim(pool);
    expectHeld(0);
}

TEST_F(VulkanCommandBufferTest, EachCommandBufferHoldsResource) {
    CommandBufferPool& pool = *mPools[0];
    acquireBoth(pool.getRecording());
    submit(pool);

    // The first command buffer has not been reclaimed, so this one needs its own reference.
    acquireBoth(pool.getRecording());
    expectHeld(2);

    // This only reclaims the first one.
    waitAndReclaim(pool);
    expectHeld(1);

    submit(pool);
    waitAndReclaim(pool);
    expectHeld(0);

    // This reuses a VulkanCommandBuffer that has already held the resources.
    acquireBoth(pool.getRecording());
    expectHeld(1);
}

TEST_F(VulkanCommandBufferTest, InterleavedCommandBuffersBothHoldResource) {
    CommandBufferPool& first = *mPools[0];
    CommandBufferPool& second = *mPools[1];
    acquireBoth(first.getRecording());
    acquireBoth(second.getRecording());
    acquireBoth(first.getRecording());
    acquireBoth(second.getRecording());

    // The second command buffer is still recording, and must keep the resources alive by itself.
    submit(first);
    waitAndReclaim(first);
    EXPECT_GT(mResource->getCount(), 1u);
    EXPECT_GT(mThreadSafeResource->getCount(), 1u);

    submit(second);
    waitAndReclaim(second);
    expectHeld(0);
}

} // namespace test
