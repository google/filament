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
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanFencePool.h"
#include "vulkan/VulkanSemaphoreManager.h"

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>

#include <bluevk/BlueVK.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace test {

using namespace filament::backend;

namespace {

constexpr auto FOREVER = std::chrono::steady_clock::time_point::max();

// Replaces a BlueVK entry point for the lifetime of this object.
template<typename T>
class ScopedHook {
public:
    ScopedHook(T& entryPoint, T hook) : mEntryPoint(entryPoint), mOriginal(entryPoint) {
        mEntryPoint = hook;
    }
    ~ScopedHook() { mEntryPoint = mOriginal; }

    ScopedHook(ScopedHook const&) = delete;
    ScopedHook& operator=(ScopedHook const&) = delete;

    T original() const { return mOriginal; }

private:
    T& mEntryPoint;
    T const mOriginal;
};

// A device that only knows about fences and submissions. The submitted command buffers complete
// when complete() is called, or when they are waited on: only the oldest one if a single fence is
// enough to satisfy the wait. Losing the device completes all of them, because their commands are
// considered complete from then on. There can only be one instance at a time.
class FakeDevice {
public:
    FakeDevice() { sInstance = this; }

    ~FakeDevice() {
        EXPECT_TRUE(mFences.empty()) << mFences.size() << " leaked fences";
        sInstance = nullptr;
    }

    VkDevice device() const { return reinterpret_cast<VkDevice>(uintptr_t(1)); }
    VkQueue queue() const { return reinterpret_cast<VkQueue>(uintptr_t(2)); }

    // Marks a fence as submitted.
    void submit(VkFence fence) {
        std::lock_guard const lock(mLock);
        checkAlive(fence);
        EXPECT_EQ(mFences[fence], FenceState::IDLE);
        mFences[fence] = FenceState::PENDING;
        mPending.push_back(fence);
    }

    // Completes a submission.
    void complete(VkFence fence) {
        std::lock_guard const lock(mLock);
        signal(fence);
    }

    size_t getFenceCount() const {
        std::lock_guard const lock(mLock);
        return mFences.size();
    }

    size_t getPendingCount() const {
        std::lock_guard const lock(mLock);
        return mPending.size();
    }

    // The errors that the next calls to vkWaitForFences return.
    std::deque<VkResult> waitErrors;
    // If not VK_SUCCESS, what every call to the matching entry point returns.
    VkResult statusError = VK_SUCCESS;
    VkResult resetError = VK_SUCCESS;
    VkResult queueIdleError = VK_SUCCESS;

    // The number of calls to vkGetFenceStatus.
    int statusQueries = 0;
    // The number of calls to vkResetFences.
    int resets = 0;
    // The number of calls to vkQueueWaitIdle.
    int queueIdles = 0;

    struct Wait {
        uint32_t fenceCount;
        bool waitAll;
        bool operator==(Wait const& rhs) const {
            return fenceCount == rhs.fenceCount && waitAll == rhs.waitAll;
        }
    };
    // The calls to vkWaitForFences.
    std::vector<Wait> waits;

private:
    enum class FenceState { IDLE, PENDING, SIGNALED };

    void checkAlive(VkFence fence) const {
        EXPECT_EQ(mFences.count(fence), 1u) << "Fence used after it was destroyed";
    }

    void signal(VkFence fence) {
        checkAlive(fence);
        mFences[fence] = FenceState::SIGNALED;
        std::erase(mPending, fence);
    }

    void signalAll() {
        for (VkFence const fence : std::vector<VkFence>(mPending)) {
            signal(fence);
        }
    }

    VkResult reportError(VkResult const error) {
        if (error == VK_ERROR_DEVICE_LOST) {
            signalAll();
        }
        return error;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createFence(VkDevice, VkFenceCreateInfo const*,
            VkAllocationCallbacks const*, VkFence* fence) {
        std::lock_guard const lock(sInstance->mLock);
        *fence = (VkFence) ++sInstance->mLastHandle;
        sInstance->mFences[*fence] = FenceState::IDLE;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyFence(VkDevice, VkFence fence,
            VkAllocationCallbacks const*) {
        std::lock_guard const lock(sInstance->mLock);
        sInstance->checkAlive(fence);
        EXPECT_NE(sInstance->mFences[fence], FenceState::PENDING) << "Destroyed a pending fence";
        sInstance->mFences.erase(fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL resetFences(VkDevice, uint32_t count,
            VkFence const* fences) {
        std::lock_guard const lock(sInstance->mLock);
        sInstance->resets++;
        if (sInstance->resetError != VK_SUCCESS) {
            return sInstance->reportError(sInstance->resetError);
        }
        for (uint32_t i = 0; i < count; ++i) {
            sInstance->checkAlive(fences[i]);
            EXPECT_NE(sInstance->mFences[fences[i]], FenceState::PENDING)
                    << "Reset a pending fence";
            sInstance->mFences[fences[i]] = FenceState::IDLE;
        }
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getFenceStatus(VkDevice, VkFence fence) {
        std::lock_guard const lock(sInstance->mLock);
        sInstance->statusQueries++;
        sInstance->checkAlive(fence);
        if (sInstance->statusError != VK_SUCCESS) {
            return sInstance->reportError(sInstance->statusError);
        }
        return sInstance->mFences[fence] == FenceState::SIGNALED ? VK_SUCCESS : VK_NOT_READY;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice, uint32_t count,
            VkFence const* fences, VkBool32 waitAll, uint64_t) {
        std::lock_guard const lock(sInstance->mLock);
        sInstance->waits.push_back({ count, waitAll == VK_TRUE });
        if (!sInstance->waitErrors.empty()) {
            VkResult const error = sInstance->waitErrors.front();
            sInstance->waitErrors.pop_front();
            return sInstance->reportError(error);
        }
        std::vector<VkFence> const waited(fences, fences + count);
        bool anySignaled = false;
        for (VkFence const fence : waited) {
            sInstance->checkAlive(fence);
            EXPECT_NE(sInstance->mFences[fence], FenceState::IDLE) << "Waiting would never return";
            anySignaled |= sInstance->mFences[fence] == FenceState::SIGNALED;
        }
        if (waitAll) {
            for (VkFence const fence : waited) {
                sInstance->signal(fence);
            }
        } else if (!anySignaled) {
            for (VkFence const fence : sInstance->mPending) {
                if (std::find(waited.begin(), waited.end(), fence) != waited.end()) {
                    sInstance->signal(fence);
                    break;
                }
            }
        }
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queueWaitIdle(VkQueue) {
        std::lock_guard const lock(sInstance->mLock);
        sInstance->queueIdles++;
        if (sInstance->queueIdleError != VK_SUCCESS) {
            return sInstance->reportError(sInstance->queueIdleError);
        }
        sInstance->signalAll();
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue, uint32_t, VkSubmitInfo const*,
            VkFence fence) {
        sInstance->submit(fence);
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createCommandPool(VkDevice,
            VkCommandPoolCreateInfo const*, VkAllocationCallbacks const*, VkCommandPool* pool) {
        std::lock_guard const lock(sInstance->mLock);
        *pool = (VkCommandPool) ++sInstance->mLastHandle;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyCommandPool(VkDevice, VkCommandPool,
            VkAllocationCallbacks const*) {}

    static VKAPI_ATTR VkResult VKAPI_CALL allocateCommandBuffers(VkDevice,
            VkCommandBufferAllocateInfo const* info, VkCommandBuffer* buffers) {
        std::lock_guard const lock(sInstance->mLock);
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
            buffers[i] = reinterpret_cast<VkCommandBuffer>(uintptr_t(++sInstance->mLastHandle));
        }
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL beginCommandBuffer(VkCommandBuffer,
            VkCommandBufferBeginInfo const*) {
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL endCommandBuffer(VkCommandBuffer) {
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createSemaphore(VkDevice, VkSemaphoreCreateInfo const*,
            VkAllocationCallbacks const*, VkSemaphore* semaphore) {
        std::lock_guard const lock(sInstance->mLock);
        *semaphore = (VkSemaphore) ++sInstance->mLastHandle;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroySemaphore(VkDevice, VkSemaphore,
            VkAllocationCallbacks const*) {}

    static inline FakeDevice* sInstance = nullptr;

    mutable std::mutex mLock;
    uint64_t mLastHandle = 100;
    std::map<VkFence, FenceState> mFences;
    // In submission order.
    std::vector<VkFence> mPending;

    ScopedHook<PFN_vkCreateFence> mCreateFence{ bluevk::vkCreateFence, createFence };
    ScopedHook<PFN_vkDestroyFence> mDestroyFence{ bluevk::vkDestroyFence, destroyFence };
    ScopedHook<PFN_vkResetFences> mResetFences{ bluevk::vkResetFences, resetFences };
    ScopedHook<PFN_vkGetFenceStatus> mGetFenceStatus{ bluevk::vkGetFenceStatus, getFenceStatus };
    ScopedHook<PFN_vkWaitForFences> mWaitForFences{ bluevk::vkWaitForFences, waitForFences };
    ScopedHook<PFN_vkQueueSubmit> mQueueSubmit{ bluevk::vkQueueSubmit, queueSubmit };
    ScopedHook<PFN_vkQueueWaitIdle> mQueueWaitIdle{ bluevk::vkQueueWaitIdle, queueWaitIdle };
    ScopedHook<PFN_vkCreateCommandPool> mCreateCommandPool{ bluevk::vkCreateCommandPool,
        createCommandPool };
    ScopedHook<PFN_vkDestroyCommandPool> mDestroyCommandPool{ bluevk::vkDestroyCommandPool,
        destroyCommandPool };
    ScopedHook<PFN_vkAllocateCommandBuffers> mAllocateCommandBuffers{
        bluevk::vkAllocateCommandBuffers, allocateCommandBuffers };
    ScopedHook<PFN_vkBeginCommandBuffer> mBeginCommandBuffer{ bluevk::vkBeginCommandBuffer,
        beginCommandBuffer };
    ScopedHook<PFN_vkEndCommandBuffer> mEndCommandBuffer{ bluevk::vkEndCommandBuffer,
        endCommandBuffer };
    ScopedHook<PFN_vkCreateSemaphore> mCreateSemaphore{ bluevk::vkCreateSemaphore,
        createSemaphore };
    ScopedHook<PFN_vkDestroySemaphore> mDestroySemaphore{ bluevk::vkDestroySemaphore,
        destroySemaphore };
};

class VulkanFencePoolTest : public ::testing::Test {
protected:
    static constexpr uint32_t MIN_POOL_SIZE = 4;

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "VulkanFencePool is a Vulkan backend component");
    }

    std::shared_ptr<VulkanFencePool> makePool() {
        return VulkanFencePool::create(mContext, mFake.device(), MIN_POOL_SIZE);
    }

    std::shared_ptr<VulkanCmdFence> acquireAndSubmit(VulkanFencePool& pool) {
        auto fence = pool.acquireFenceStatus();
        mFake.submit(fence->getVkFence());
        fence->markSubmitted();
        return fence;
    }

    FakeDevice mFake;
    VulkanContext mContext;
};

class VulkanCommandBufferPoolTest : public ::testing::Test {
protected:
    static constexpr int CAPACITY = FVK_MAX_COMMAND_BUFFERS;

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "CommandBufferPool is a Vulkan backend component");
        mPool = std::make_unique<CommandBufferPool>(mContext, mFake.device(), mFake.queue(), 0,
                &mSemaphores, false, mAges, [this] {
                    mPool->wait();
                    mPool->reclaimCompleted();
                });
    }

    void TearDown() override {
        mPool.reset();
        mResources.terminate();
        mSemaphores.terminate();
    }

    std::shared_ptr<VulkanCmdFence> submitOne() {
        auto fence = mPool->getRecording().getFenceStatus();
        EXPECT_TRUE(mPool->flush());
        return fence;
    }

    void submit(int const count) {
        for (int i = 0; i < count; ++i) {
            submitOne();
        }
    }

    // The number of command buffers that are recording or have not been reclaimed yet.
    int getActiveCount(uint64_t const newestAge) const {
        int count = 0;
        for (uint64_t age = 1; age <= newestAge; ++age) {
            count += mAges.getActiveAges().contains(age) ? 1 : 0;
        }
        return count;
    }

    FakeDevice mFake;
    VulkanContext mContext;
    fvkmemory::ResourceManager mResources{ 1024 * 1024, false, false };
    VulkanSemaphoreManager mSemaphores{ mFake.device(), &mResources };
    fvkutils::CommandBufferAgeCounter mAges;
    std::unique_ptr<CommandBufferPool> mPool;
};

} // namespace

TEST_F(VulkanFencePoolTest, RefreshStatusOnlyQueriesPendingFences) {
    auto pool = makePool();
    auto fence = pool->acquireFenceStatus();

    // Not submitted yet.
    fence->refreshStatus(mFake.device());
    EXPECT_EQ(fence->getStatus(), VK_INCOMPLETE);
    EXPECT_EQ(mFake.statusQueries, 0);

    mFake.submit(fence->getVkFence());
    fence->markSubmitted();
    fence->refreshStatus(mFake.device());
    EXPECT_EQ(fence->getStatus(), VK_NOT_READY);
    EXPECT_EQ(mFake.statusQueries, 1);

    mFake.complete(fence->getVkFence());
    fence->refreshStatus(mFake.device());
    EXPECT_EQ(fence->getStatus(), VK_SUCCESS);
    EXPECT_EQ(mFake.statusQueries, 2);

    // The fence is known to have signaled, so it is not queried again.
    fence->refreshStatus(mFake.device());
    fence->refreshStatus(mFake.device());
    EXPECT_EQ(fence->getStatus(), VK_SUCCESS);
    EXPECT_EQ(mFake.statusQueries, 2);

    // This also applies when it is a wait that found out.
    auto waited = acquireAndSubmit(*pool);
    EXPECT_EQ(waited->wait(mFake.device(), UINT64_MAX, FOREVER), FenceStatus::CONDITION_SATISFIED);
    waited->refreshStatus(mFake.device());
    EXPECT_EQ(waited->getStatus(), VK_SUCCESS);
    EXPECT_EQ(mFake.statusQueries, 2);

    pool->terminate();
}

TEST_F(VulkanFencePoolTest, CompletionAndFailureAreFinal) {
    auto pool = makePool();

    auto unsubmitted = pool->acquireFenceStatus();
    unsubmitted->markCompleted();
    EXPECT_EQ(unsubmitted->getStatus(), VK_INCOMPLETE);

    auto failed = pool->acquireFenceStatus();
    failed->fail(VK_ERROR_DEVICE_LOST);
    failed->markCompleted();
    failed->fail(VK_ERROR_UNKNOWN);
    EXPECT_EQ(failed->getStatus(), VK_ERROR_DEVICE_LOST);

    auto completed = acquireAndSubmit(*pool);
    mFake.complete(completed->getVkFence());
    completed->markCompleted();
    completed->fail(VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(completed->getStatus(), VK_SUCCESS);
    EXPECT_EQ(completed->wait(mFake.device(), UINT64_MAX, FOREVER),
            FenceStatus::CONDITION_SATISFIED);

    pool->terminate();
}

TEST_F(VulkanFencePoolTest, OnlyDeviceLossFailsAPendingFence) {
    auto pool = makePool();
    VkResult const otherErrors[] = { VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
        VK_ERROR_UNKNOWN };

    // The command buffer might still be executing after any of these errors, so the fence must
    // stay pending and must be queried again.
    auto fence = acquireAndSubmit(*pool);
    for (VkResult const error : otherErrors) {
        mFake.statusError = error;
        fence->refreshStatus(mFake.device());
        EXPECT_EQ(fence->getStatus(), VK_NOT_READY);
        mFake.statusError = VK_SUCCESS;

        mFake.waitErrors = { error };
        EXPECT_EQ(fence->wait(mFake.device(), UINT64_MAX, FOREVER), FenceStatus::ERROR);
        EXPECT_EQ(fence->getStatus(), VK_NOT_READY);
    }
    EXPECT_EQ(fence->wait(mFake.device(), UINT64_MAX, FOREVER), FenceStatus::CONDITION_SATISFIED);
    EXPECT_EQ(fence->getStatus(), VK_SUCCESS);

    // Losing the device is final.
    auto queried = acquireAndSubmit(*pool);
    mFake.statusError = VK_ERROR_DEVICE_LOST;
    mFake.statusQueries = 0;
    queried->refreshStatus(mFake.device());
    queried->refreshStatus(mFake.device());
    EXPECT_EQ(queried->getStatus(), VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(mFake.statusQueries, 1);
    mFake.statusError = VK_SUCCESS;

    auto waited = acquireAndSubmit(*pool);
    mFake.waitErrors = { VK_ERROR_DEVICE_LOST };
    EXPECT_EQ(waited->wait(mFake.device(), UINT64_MAX, FOREVER), FenceStatus::ERROR);
    EXPECT_EQ(waited->getStatus(), VK_ERROR_DEVICE_LOST);

    pool->terminate();
}

TEST_F(VulkanFencePoolTest, ReleasedFencesAreReused) {
    auto pool = makePool();
    ASSERT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE);
    // Nothing accumulates in the pool between two frames, however many fences are acquired.
    for (int i = 0; i < 1000; ++i) {
        pool->acquireFenceStatus();
    }
    EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE);
    EXPECT_EQ(mFake.resets, 1000);
    pool->terminate();
}

TEST_F(VulkanFencePoolTest, FenceThatFailsToResetIsNotReused) {
    auto pool = makePool();
    auto fence = acquireAndSubmit(*pool);
    VkFence const vkfence = fence->getVkFence();
    ASSERT_EQ(fence->wait(mFake.device(), UINT64_MAX, FOREVER), FenceStatus::CONDITION_SATISFIED);

    mFake.resetError = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    fence.reset();
    mFake.resetError = VK_SUCCESS;
    EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE - 1);

    // The next fences must be ready to be submitted, which the fake device checks.
    {
        std::vector<std::shared_ptr<VulkanCmdFence>> fences;
        for (uint32_t i = 0; i < MIN_POOL_SIZE; ++i) {
            fences.push_back(acquireAndSubmit(*pool));
            EXPECT_NE(fences.back()->getVkFence(), vkfence);
            mFake.complete(fences.back()->getVkFence());
        }
    }

    // The destroyed fence must not count towards the size of the pool, otherwise this would
    // destroy one fence too many.
    for (int i = 0; i < 10; ++i) {
        pool->gc();
    }
    EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE);
    pool->terminate();
}

TEST_F(VulkanFencePoolTest, GcOnlyDestroysExcessFencesThatStayedIdle) {
    auto pool = makePool();
    {
        std::vector<std::shared_ptr<VulkanCmdFence>> fences;
        for (uint32_t i = 0; i < MIN_POOL_SIZE + 3; ++i) {
            fences.push_back(pool->acquireFenceStatus());
        }
    }
    EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE + 3);

    // The excess fences are kept for 3 frames.
    for (int i = 0; i < 3; ++i) {
        pool->gc();
        EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE + 3);
    }
    pool->gc();
    EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE);

    for (int i = 0; i < 10; ++i) {
        pool->gc();
    }
    EXPECT_EQ(mFake.getFenceCount(), MIN_POOL_SIZE);
    pool->terminate();
}

TEST_F(VulkanFencePoolTest, FenceCanOutliveThePool) {
    auto pool = makePool();
    auto fence = acquireAndSubmit(*pool);
    VkFence const vkfence = fence->getVkFence();

    // The fence in use must survive, because it might be waited on.
    pool->terminate();
    pool.reset();
    EXPECT_EQ(mFake.getFenceCount(), 1u);
    EXPECT_EQ(fence->getVkFence(), vkfence);
    EXPECT_EQ(fence->wait(mFake.device(), UINT64_MAX, FOREVER), FenceStatus::CONDITION_SATISFIED);

    // It is then destroyed instead of being returned to the pool.
    fence.reset();
    EXPECT_EQ(mFake.getFenceCount(), 0u);
    EXPECT_EQ(mFake.resets, 0);
}

TEST_F(VulkanFencePoolTest, ConcurrentReleaseAndTerminate) {
    constexpr int ITERATIONS = 200;
    constexpr int THREADS = 4;
    constexpr int FENCES_PER_THREAD = 4;

    for (int i = 0; i < ITERATIONS; ++i) {
        auto pool = makePool();
        std::vector<std::thread> threads;
        for (int t = 0; t < THREADS; ++t) {
            std::vector<std::shared_ptr<VulkanCmdFence>> fences;
            for (int f = 0; f < FENCES_PER_THREAD; ++f) {
                fences.push_back(acquireAndSubmit(*pool));
            }
            threads.emplace_back([this, fences = std::move(fences)]() mutable {
                for (auto& fence : fences) {
                    EXPECT_EQ(fence->wait(mFake.device(), UINT64_MAX, FOREVER),
                            FenceStatus::CONDITION_SATISFIED);
                    fence.reset();
                }
            });
        }
        // The last threads are still releasing their fences at this point.
        pool->terminate();
        pool.reset();
        for (auto& thread : threads) {
            thread.join();
        }
        // Every fence has been destroyed, and exactly once.
        ASSERT_EQ(mFake.getFenceCount(), 0u);
    }
}

TEST_F(VulkanCommandBufferPoolTest, WaitAllDoesNotQueryFences) {
    submit(5);
    mPool->wait();
    mPool->update();
    mPool->reclaimCompleted();
    EXPECT_EQ(mFake.waits, (std::vector<FakeDevice::Wait>{ { 5, true } }));
    EXPECT_EQ(mFake.statusQueries, 0);
    EXPECT_EQ(getActiveCount(5), 0);

    // Everything has been reclaimed, so there is nothing left to wait on.
    mPool->wait();
    EXPECT_EQ(mFake.waits.size(), 1u);
}

TEST_F(VulkanCommandBufferPoolTest, WaitSkipsFencesThatAlreadyCompleted) {
    submit(2);
    auto completed = submitOne();
    ASSERT_EQ(completed->wait(mFake.device(), UINT64_MAX, FOREVER),
            FenceStatus::CONDITION_SATISFIED);
    mFake.waits.clear();

    // A command buffer can already be reclaimed, so there is no need to wait for another one.
    mPool->wait(false);
    EXPECT_TRUE(mFake.waits.empty());

    mPool->wait(true);
    EXPECT_EQ(mFake.waits, (std::vector<FakeDevice::Wait>{ { 2, true } }));
    mPool->reclaimCompleted();
    EXPECT_EQ(getActiveCount(3), 0);
}

TEST_F(VulkanCommandBufferPoolTest, ExhaustionWaitsForASingleCommandBuffer) {
    submit(CAPACITY);
    EXPECT_TRUE(mFake.waits.empty());
    EXPECT_EQ(mFake.getPendingCount(), size_t(CAPACITY));

    // Each new command buffer only needs one of the previous ones to complete.
    constexpr int EXTRA = 3 * CAPACITY;
    for (int i = 0; i < EXTRA; ++i) {
        mPool->getRecording();
        ASSERT_EQ(mFake.waits.size(), size_t(i + 1));
        ASSERT_EQ(mFake.waits.back(), (FakeDevice::Wait{ uint32_t(CAPACITY), false }));
        ASSERT_EQ(mFake.getPendingCount(), size_t(CAPACITY - 1));
        ASSERT_EQ(getActiveCount(CAPACITY + i + 1), CAPACITY);
        ASSERT_TRUE(mPool->flush());
    }
}

TEST_F(VulkanCommandBufferPoolTest, ExhaustionReclaimsEveryCompletedCommandBuffer) {
    std::vector<std::shared_ptr<VulkanCmdFence>> fences;
    for (int i = 0; i < CAPACITY; ++i) {
        fences.push_back(submitOne());
    }
    // Command buffers can complete in any order across queues.
    for (int const i : { 3, 7, CAPACITY - 1 }) {
        mFake.complete(fences[i]->getVkFence());
    }
    mPool->getRecording();
    EXPECT_EQ(mFake.waits.size(), 1u);
    EXPECT_EQ(mFake.getPendingCount(), size_t(CAPACITY - 3));
    EXPECT_EQ(getActiveCount(CAPACITY + 1), CAPACITY - 3 + 1);
}

TEST_F(VulkanCommandBufferPoolTest, ExhaustionMakesProgressWhenQueriesFail) {
    submit(CAPACITY);
    // Waiting for one command buffer works, but there is no way to know which one completed.
    mFake.statusError = VK_ERROR_OUT_OF_HOST_MEMORY;
    mPool->getRecording();
    EXPECT_EQ(mFake.waits,
            (std::vector<FakeDevice::Wait>{ { CAPACITY, false }, { CAPACITY, true } }));
    EXPECT_EQ(mFake.getPendingCount(), 0u);
    EXPECT_EQ(getActiveCount(CAPACITY + 1), 1);
    mFake.statusError = VK_SUCCESS;
}

TEST_F(VulkanCommandBufferPoolTest, WaitRetriesAfterAnError) {
    submit(3);
    mFake.waitErrors = { VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY };
    mPool->wait();
    EXPECT_EQ(mFake.waits.size(), 3u);
    EXPECT_EQ(mFake.queueIdles, 0);
    mPool->reclaimCompleted();
    EXPECT_EQ(getActiveCount(3), 0);
}

TEST_F(VulkanCommandBufferPoolTest, FailedWaitUsesCompletedCommandBuffers) {
    std::vector<std::shared_ptr<VulkanCmdFence>> fences;
    for (int i = 0; i < CAPACITY; ++i) {
        fences.push_back(submitOne());
    }
    mFake.complete(fences[5]->getVkFence());
    mFake.waitErrors.assign(3, VK_ERROR_OUT_OF_HOST_MEMORY);

    // There is one completed command buffer to reclaim, so there is no need to drain the queue.
    mPool->getRecording();
    EXPECT_EQ(mFake.waits.size(), 3u);
    EXPECT_EQ(mFake.queueIdles, 0);
    EXPECT_EQ(mFake.getPendingCount(), size_t(CAPACITY - 1));
    EXPECT_EQ(getActiveCount(CAPACITY + 1), CAPACITY);

    // It is not enough when waiting for all of them.
    mFake.complete(fences[6]->getVkFence());
    mFake.waitErrors.assign(3, VK_ERROR_OUT_OF_HOST_MEMORY);
    mPool->wait();
    EXPECT_EQ(mFake.queueIdles, 1);
    EXPECT_EQ(mFake.getPendingCount(), 0u);
    mPool->reclaimCompleted();
    EXPECT_EQ(getActiveCount(CAPACITY + 1), 1);
}

TEST_F(VulkanCommandBufferPoolTest, FailedWaitNeverReclaimsPendingCommandBuffers) {
    // The fake device reports a failure if a pending fence is reset or destroyed.
    for (VkResult const error : { VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_UNKNOWN }) {
        submit(CAPACITY);
        mFake.waits.clear();
        mFake.queueIdles = 0;
        mFake.waitErrors.assign(3, error);
        mPool->getRecording();
        EXPECT_EQ(mFake.waits.size(), 3u);
        EXPECT_EQ(mFake.queueIdles, 1);
        EXPECT_EQ(mFake.getPendingCount(), 0u);
        mPool->flush();
        mPool->wait();
        mPool->reclaimCompleted();
    }
}

TEST_F(VulkanCommandBufferPoolTest, PanicsWhenThereIsNoWayToWait) {
    submit(CAPACITY);
    mFake.waitErrors.assign(3, VK_ERROR_OUT_OF_HOST_MEMORY);
    mFake.queueIdleError = VK_ERROR_OUT_OF_HOST_MEMORY;
#ifdef __EXCEPTIONS
    EXPECT_THROW(mPool->getRecording(), utils::PostconditionPanic);
#else
    EXPECT_DEATH(mPool->getRecording(), "Unable to wait");
    mFake.waitErrors.clear();
#endif
    // Nothing has been reclaimed.
    EXPECT_EQ(mFake.resets, 0);
    EXPECT_EQ(mFake.getPendingCount(), size_t(CAPACITY));
    EXPECT_EQ(getActiveCount(CAPACITY), CAPACITY);
    mFake.queueIdleError = VK_SUCCESS;
}

TEST_F(VulkanCommandBufferPoolTest, DeviceLossReclaimsEverything) {
#ifndef NDEBUG
    GTEST_SKIP() << "Losing the device during a wait is a fatal assertion in debug builds";
#else
    submit(CAPACITY);
    mFake.waitErrors = { VK_ERROR_DEVICE_LOST };
    mPool->getRecording();
    EXPECT_EQ(mFake.waits.size(), 1u);
    EXPECT_EQ(mFake.queueIdles, 0);
    EXPECT_EQ(getActiveCount(CAPACITY + 1), 1);

    // The device can also be lost during the fallback.
    submit(CAPACITY);
    mFake.waits.clear();
    mFake.waitErrors.assign(3, VK_ERROR_OUT_OF_HOST_MEMORY);
    mFake.queueIdleError = VK_ERROR_DEVICE_LOST;
    mPool->getRecording();
    EXPECT_EQ(mFake.waits.size(), 3u);
    EXPECT_EQ(mFake.queueIdles, 1);
    EXPECT_EQ(getActiveCount(2 * CAPACITY + 1), 1);
    mFake.queueIdleError = VK_SUCCESS;
#endif
}

TEST_F(VulkanCommandBufferPoolTest, ReclaimCompletedDoesNotAgeFences) {
    {
        // Holding on to the fences of reclaimed command buffers forces the pool to allocate more.
        std::vector<std::shared_ptr<VulkanCmdFence>> fences;
        for (int i = 0; i < 10; ++i) {
            fences.push_back(submitOne());
        }
        mPool->wait();
        mPool->reclaimCompleted();
    }
    size_t const fenceCount = mFake.getFenceCount();
    ASSERT_EQ(fenceCount, size_t(CAPACITY + 10));

    for (int i = 0; i < 10; ++i) {
        mPool->reclaimCompleted();
    }
    EXPECT_EQ(mFake.getFenceCount(), fenceCount);

    for (int i = 0; i < 3; ++i) {
        mPool->gc();
    }
    EXPECT_EQ(mFake.getFenceCount(), fenceCount);
    mPool->gc();
    EXPECT_EQ(mFake.getFenceCount(), size_t(CAPACITY));
}

TEST_F(VulkanCommandBufferPoolTest, FenceWaitDuringDestruction) {
    submit(3);
    auto fence = submitOne();
    std::thread waiter([this, fence = std::move(fence)]() mutable {
        EXPECT_EQ(fence->wait(mFake.device(), UINT64_MAX, FOREVER),
                FenceStatus::CONDITION_SATISFIED);
        fence.reset();
    });
    mPool.reset();
    waiter.join();
    EXPECT_EQ(mFake.getFenceCount(), 0u);
}

class VulkanFencePollingTest : public BackendTest {
protected:
    static VKAPI_ATTR VkResult VKAPI_CALL getFenceStatus(VkDevice device, VkFence fence) {
        sStatusQueries++;
        return sGetFenceStatus(device, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice device, uint32_t count,
            VkFence const* fences, VkBool32 waitAll, uint64_t timeout) {
        (waitAll ? sWaitAllCount : sWaitAnyCount)++;
        return sWaitForFences(device, count, fences, waitAll, timeout);
    }

    static inline PFN_vkGetFenceStatus sGetFenceStatus = nullptr;
    static inline PFN_vkWaitForFences sWaitForFences = nullptr;
    static inline std::atomic<int> sStatusQueries = 0;
    static inline std::atomic<int> sWaitAllCount = 0;
    static inline std::atomic<int> sWaitAnyCount = 0;
};

TEST_F(VulkanFencePollingTest, BurstOfFlushesNeverDrainsThePool) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests Vulkan fence polling");

    auto& api = getDriverApi();
    static constexpr uint32_t kData[4] = {};
    auto buffer = addCleanup(api.createBufferObject(sizeof(kData), BufferObjectBinding::UNIFORM,
            BufferUsage::STATIC));
    flushAndWait();

    ScopedHook<PFN_vkGetFenceStatus> const statusHook(bluevk::vkGetFenceStatus, getFenceStatus);
    ScopedHook<PFN_vkWaitForFences> const waitHook(bluevk::vkWaitForFences, waitForFences);
    sGetFenceStatus = statusHook.original();
    sWaitForFences = waitHook.original();
    sStatusQueries = 0;
    sWaitAllCount = 0;
    sWaitAnyCount = 0;

    auto const flushOnce = [&] {
        api.updateBufferObject(buffer, BufferDescriptor(kData, sizeof(kData)), 0);
        api.flush();
        executeCommands();
    };

    // Nothing refreshes the fences outside of a frame, so the pool fills up. It must recover by
    // waiting for a single command buffer.
    for (int i = 0; i < 3 * FVK_MAX_COMMAND_BUFFERS; ++i) {
        flushOnce();
    }
    EXPECT_GE(sWaitAnyCount, 1);
    EXPECT_EQ(sWaitAllCount, 0);

    // finish() waits for every command buffer, so it does not need to query any fence.
    flushAndWait();
    sStatusQueries = 0;
    for (int i = 0; i < 5; ++i) {
        flushOnce();
    }
    flushAndWait();
    EXPECT_EQ(sStatusQueries, 0);
    EXPECT_GE(sWaitAllCount, 1);
}

} // namespace test
