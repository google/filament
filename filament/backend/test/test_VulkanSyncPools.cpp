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

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanFencePool.h"
#include "vulkan/VulkanSemaphoreManager.h"

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <stddef.h>
#include <stdint.h>

namespace test {

using namespace filament;
using namespace filament::backend;

struct VulkanSyncPoolsTestPeer {
    static VulkanContext& context(VulkanDriver& driver) noexcept { return driver.mContext; }

    static VulkanPlatform& platform(VulkanDriver& driver) noexcept { return *driver.mPlatform; }

    static VulkanCommands& commands(VulkanDriver& driver) noexcept { return driver.mCommands; }

    static fvkmemory::ResourceManager& resourceManager(VulkanDriver& driver) noexcept {
        return driver.mResourceManager;
    }
};

namespace {

using Peer = VulkanSyncPoolsTestPeer;

constexpr uint32_t SIZE = 64;

// Sizes that the pools start with and are trimmed back to.
constexpr int MIN_FENCES = 4;
constexpr int MIN_SEMAPHORES = 4;
constexpr int STEADY_STATE_COMMAND_BUFFERS = 6;

// The pools are only trimmed after this many frames.
constexpr int FRAMES_BEFORE_TRIM = FVK_MAX_SYNC_OBJECT_AGE;

// Replaces a BlueVK entry point for the lifetime of the object.
template<typename T>
class ScopedHook {
public:
    ScopedHook(T& target, T hook) : mTarget(target), original(target) { target = hook; }
    ~ScopedHook() { mTarget = original; }
    ScopedHook(ScopedHook const&) = delete;
    ScopedHook& operator=(ScopedHook const&) = delete;

private:
    T& mTarget;

public:
    T const original;
};

// Counts the objects that are created and destroyed, and checks that binary semaphores are used
// correctly. An operation on a semaphore is considered to be pending until the backend observes the
// fence that covers it. Everything must be called from a single thread.
class SyncRecorder {
public:
    static SyncRecorder& get() { return *sInstance; }

    int liveFences() const { return createdFences - destroyedFences; }
    int liveSemaphores() const { return createdSemaphores - destroyedSemaphores; }

    // Number of semaphores signaled by the acquisition of an image that nothing has waited on.
    size_t unconsumedAcquires() const { return mAcquireSignals.size(); }

    // Checks that a semaphore can be passed to an operation that signals it, and records it.
    void signal(VkSemaphore semaphore) {
        EXPECT_FALSE(isWaitPending(semaphore)) << "An operation that waits on this is pending.";
        EXPECT_TRUE(mSignaled.insert(semaphore).second) << "This semaphore is already signaled.";
    }

    bool isWaitPending(VkSemaphore semaphore) const {
        auto const contains = [semaphore](std::vector<VkSemaphore> const& waits) {
            return std::find(waits.begin(), waits.end(), semaphore) != waits.end();
        };
        auto const hasValue = [semaphore](auto const& entry) { return entry.second == semaphore; };
        return contains(mUnfencedWaits) ||
                std::any_of(mPendingWaits.begin(), mPendingWaits.end(),
                        [&](auto const& entry) { return contains(entry.second); }) ||
                std::any_of(mPresents.begin(), mPresents.end(), hasValue) ||
                std::any_of(mAcquiredPresents.begin(), mAcquiredPresents.end(), hasValue);
    }

    // Records the acquisition of an image, which signals `semaphore` if it isn't null. The previous
    // presentation of that image is known to have waited on its semaphore once the wait on this one
    // has completed.
    void acquire(void* swapchain, uint32_t index, VkSemaphore semaphore) {
        auto const previous = mPresents.find({ swapchain, index });
        if (semaphore != VK_NULL_HANDLE) {
            signal(semaphore);
            mAcquireSignals.insert(semaphore);
        }
        if (previous != mPresents.end()) {
            if (semaphore != VK_NULL_HANDLE) {
                mAcquiredPresents.emplace(semaphore, previous->second);
            } else {
                mUnfencedWaits.push_back(previous->second);
            }
            mPresents.erase(previous);
        }
    }

    // Records the destruction of the semaphores of the acquired images that nothing waited on.
    void destroyAcquireSemaphores() {
        for (VkSemaphore const semaphore : mAcquireSignals) {
            mSignaled.erase(semaphore);
            resolvePresent(semaphore);
        }
        mAcquireSignals.clear();
    }

    // Records a presentation, which waits on `semaphore`.
    void present(void* swapchain, uint32_t index, VkSemaphore semaphore) {
        mSignaled.erase(semaphore);
        mPresents[{ swapchain, index }] = semaphore;
    }

    // There is no way to tell when the presentations of a destroyed swapchain have completed. The
    // best that can be done is to wait for the next submission.
    void destroySwapChain(void* swapchain) {
        for (auto iter = mPresents.begin(); iter != mPresents.end();) {
            if (iter->first.first == swapchain) {
                mUnfencedWaits.push_back(iter->second);
                iter = mPresents.erase(iter);
            } else {
                ++iter;
            }
        }
    }

    // Without another submission, all that can be done for the last presentations is to wait for
    // the queue to be idle, which the driver does.
    void shutdown() { mUnfencedWaits.clear(); }

    PFN_vkQueueSubmit originalQueueSubmit() const { return mQueueSubmit.original; }

    // While true, the backend sees every submission as still executing.
    bool stalled = false;
    // While true, vkQueueSubmit() fails.
    bool failSubmits = false;
    // While true, vkWaitForFences() fails when it is called for a single fence.
    bool failSingleWaits = false;

    int createdFences = 0;
    int destroyedFences = 0;
    int resetFenceCount = 0;
    int createdSemaphores = 0;
    int destroyedSemaphores = 0;
    int allocatedCommandBuffers = 0;
    int releasedCommandBuffers = 0;
    int trimCount = 0;
    std::vector<VkSemaphore> lastWaits;

private:
    // Declared before the hooks so that they never see a null instance.
    struct Registration {
        explicit Registration(SyncRecorder* recorder) { sInstance = recorder; }
        ~Registration() { sInstance = nullptr; }
    };

    // The next fence covers the presentation of the image whose acquisition signaled `semaphore`.
    void resolvePresent(VkSemaphore semaphore) {
        auto const iter = mAcquiredPresents.find(semaphore);
        if (iter != mAcquiredPresents.end()) {
            mUnfencedWaits.push_back(iter->second);
            mAcquiredPresents.erase(iter);
        }
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createFence(VkDevice device,
            VkFenceCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkFence* fence) {
        sInstance->createdFences++;
        return sInstance->mCreateFence.original(device, info, allocator, fence);
    }

    static VKAPI_ATTR void VKAPI_CALL destroyFence(VkDevice device, VkFence fence,
            VkAllocationCallbacks const* allocator) {
        sInstance->destroyedFences++;
        sInstance->mDestroyFence.original(device, fence, allocator);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL resetFences(VkDevice device, uint32_t count,
            VkFence const* fences) {
        sInstance->resetFenceCount += int(count);
        return sInstance->mResetFences.original(device, count, fences);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getFenceStatus(VkDevice device, VkFence fence) {
        if (sInstance->stalled) {
            return VK_NOT_READY;
        }
        VkResult const result = sInstance->mGetFenceStatus.original(device, fence);
        if (result == VK_SUCCESS) {
            sInstance->mPendingWaits.erase(fence);
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice device, uint32_t count,
            VkFence const* fences, VkBool32 waitAll, uint64_t timeout) {
        if (sInstance->failSingleWaits && count == 1) {
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        VkResult const result =
                sInstance->mWaitForFences.original(device, count, fences, waitAll, timeout);
        if (result == VK_SUCCESS && waitAll) {
            for (uint32_t i = 0; i < count; ++i) {
                sInstance->mPendingWaits.erase(fences[i]);
            }
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createSemaphore(VkDevice device,
            VkSemaphoreCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkSemaphore* semaphore) {
        sInstance->createdSemaphores++;
        return sInstance->mCreateSemaphore.original(device, info, allocator, semaphore);
    }

    static VKAPI_ATTR void VKAPI_CALL destroySemaphore(VkDevice device, VkSemaphore semaphore,
            VkAllocationCallbacks const* allocator) {
        EXPECT_FALSE(sInstance->isWaitPending(semaphore));
        EXPECT_EQ(sInstance->mAcquireSignals.count(semaphore), 0u)
                << "Nothing waited on the semaphore of an acquired image.";
        sInstance->mSignaled.erase(semaphore);
        sInstance->destroyedSemaphores++;
        sInstance->mDestroySemaphore.original(device, semaphore, allocator);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL allocateCommandBuffers(VkDevice device,
            VkCommandBufferAllocateInfo const* info, VkCommandBuffer* buffers) {
        sInstance->allocatedCommandBuffers += int(info->commandBufferCount);
        return sInstance->mAllocateCommandBuffers.original(device, info, buffers);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL resetCommandBuffer(VkCommandBuffer buffer,
            VkCommandBufferResetFlags flags) {
        if (flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT) {
            sInstance->releasedCommandBuffers++;
        }
        return sInstance->mResetCommandBuffer.original(buffer, flags);
    }

    static VKAPI_ATTR void VKAPI_CALL trimCommandPool(VkDevice device, VkCommandPool pool,
            VkCommandPoolTrimFlags flags) {
        sInstance->trimCount++;
        sInstance->mTrimCommandPool.original(device, pool, flags);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue queue, uint32_t count,
            VkSubmitInfo const* submits, VkFence fence) {
        if (sInstance->failSubmits) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        SyncRecorder& self = *sInstance;
        self.lastWaits.clear();
        for (uint32_t i = 0; i < count; ++i) {
            VkSubmitInfo const& submit = submits[i];
            for (uint32_t w = 0; w < submit.waitSemaphoreCount; ++w) {
                VkSemaphore const semaphore = submit.pWaitSemaphores[w];
                EXPECT_EQ(self.mSignaled.erase(semaphore), 1u) << "This would never complete.";
                self.mAcquireSignals.erase(semaphore);
                self.mUnfencedWaits.push_back(semaphore);
                self.resolvePresent(semaphore);
                self.lastWaits.push_back(semaphore);
            }
            for (uint32_t s = 0; s < submit.signalSemaphoreCount; ++s) {
                self.signal(submit.pSignalSemaphores[s]);
            }
        }
        if (fence != VK_NULL_HANDLE) {
            // A fence also covers the submissions that came before it.
            self.mPendingWaits[fence] = std::exchange(self.mUnfencedWaits, {});
        }
        return sInstance->mQueueSubmit.original(queue, count, submits, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queuePresent(VkQueue queue,
            VkPresentInfoKHR const* info) {
        EXPECT_EQ(info->waitSemaphoreCount, 1u);
        EXPECT_EQ(info->swapchainCount, 1u);
        sInstance->present(toKey(info->pSwapchains[0]), info->pImageIndices[0],
                info->pWaitSemaphores[0]);
        return sInstance->mQueuePresent.original(queue, info);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL acquireNextImage(VkDevice device,
            VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence,
            uint32_t* index) {
        VkResult const result = sInstance->mAcquireNextImage.original(device, swapchain, timeout,
                semaphore, fence, index);
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
            sInstance->acquire(toKey(swapchain), *index, semaphore);
        }
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL destroySwapchain(VkDevice device, VkSwapchainKHR swapchain,
            VkAllocationCallbacks const* allocator) {
        sInstance->destroySwapChain(toKey(swapchain));
        sInstance->mDestroySwapchain.original(device, swapchain, allocator);
    }

    static void* toKey(VkSwapchainKHR swapchain) { return (void*) (uintptr_t) swapchain; }

    static inline SyncRecorder* sInstance = nullptr;

    // Semaphores that are signaled, or that will be by an operation that was already submitted.
    std::set<VkSemaphore> mSignaled;
    // The ones that were signaled by the acquisition of an image.
    std::set<VkSemaphore> mAcquireSignals;
    // The semaphores that each fence covers.
    std::map<VkFence, std::vector<VkSemaphore>> mPendingWaits;
    // The semaphores that were waited on since the last submission with a fence.
    std::vector<VkSemaphore> mUnfencedWaits;
    // The semaphores that the last presentation of each image waits on.
    std::map<std::pair<void*, uint32_t>, VkSemaphore> mPresents;
    // Same as above for the images that were acquired again, by the semaphore this signals.
    std::map<VkSemaphore, VkSemaphore> mAcquiredPresents;

    Registration mRegistration{ this };
    ScopedHook<PFN_vkCreateFence> mCreateFence{ bluevk::vkCreateFence, createFence };
    ScopedHook<PFN_vkDestroyFence> mDestroyFence{ bluevk::vkDestroyFence, destroyFence };
    ScopedHook<PFN_vkResetFences> mResetFences{ bluevk::vkResetFences, resetFences };
    ScopedHook<PFN_vkGetFenceStatus> mGetFenceStatus{ bluevk::vkGetFenceStatus, getFenceStatus };
    ScopedHook<PFN_vkWaitForFences> mWaitForFences{ bluevk::vkWaitForFences, waitForFences };
    ScopedHook<PFN_vkCreateSemaphore> mCreateSemaphore{
        bluevk::vkCreateSemaphore, createSemaphore };
    ScopedHook<PFN_vkDestroySemaphore> mDestroySemaphore{
        bluevk::vkDestroySemaphore, destroySemaphore };
    ScopedHook<PFN_vkAllocateCommandBuffers> mAllocateCommandBuffers{
        bluevk::vkAllocateCommandBuffers, allocateCommandBuffers };
    ScopedHook<PFN_vkResetCommandBuffer> mResetCommandBuffer{
        bluevk::vkResetCommandBuffer, resetCommandBuffer };
    ScopedHook<PFN_vkTrimCommandPool> mTrimCommandPool{
        bluevk::vkTrimCommandPool, trimCommandPool };
    ScopedHook<PFN_vkQueueSubmit> mQueueSubmit{ bluevk::vkQueueSubmit, queueSubmit };
    ScopedHook<PFN_vkQueuePresentKHR> mQueuePresent{ bluevk::vkQueuePresentKHR, queuePresent };
    ScopedHook<PFN_vkAcquireNextImageKHR> mAcquireNextImage{
        bluevk::vkAcquireNextImageKHR, acquireNextImage };
    ScopedHook<PFN_vkDestroySwapchainKHR> mDestroySwapchain{
        bluevk::vkDestroySwapchainKHR, destroySwapchain };
};

// Submits work that does nothing except for signaling and waiting on semaphores.
VkSubmitInfo makeSubmit(VkSemaphore const* wait, VkSemaphore const* signal) {
    static VkPipelineStageFlags const stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    return {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = wait ? 1u : 0u,
        .pWaitSemaphores = wait,
        .pWaitDstStageMask = &stage,
        .signalSemaphoreCount = signal ? 1u : 0u,
        .pSignalSemaphores = signal,
    };
}

// Emulates the operations of a presentation engine. These use the original entry points because
// SyncRecorder does not treat them like submissions.
void signalAcquire(VkQueue queue, void* swapchain, uint32_t index, VkSemaphore semaphore) {
    SyncRecorder::get().acquire(swapchain, index, semaphore);
    if (semaphore != VK_NULL_HANDLE) {
        VkSubmitInfo const info = makeSubmit(nullptr, &semaphore);
        EXPECT_EQ(SyncRecorder::get().originalQueueSubmit()(queue, 1, &info, VK_NULL_HANDLE),
                VK_SUCCESS);
    }
}

void waitForPresent(VkQueue queue, void* swapchain, uint32_t index, VkSemaphore semaphore) {
    SyncRecorder::get().present(swapchain, index, semaphore);
    VkSubmitInfo const info = makeSubmit(&semaphore, nullptr);
    EXPECT_EQ(SyncRecorder::get().originalQueueSubmit()(queue, 1, &info, VK_NULL_HANDLE),
            VK_SUCCESS);
}

class VulkanSyncPoolsTest : public BackendTest {
protected:
    void SetUp() override {
        if (sBackend != Backend::VULKAN) {
            GTEST_SKIP() << "This test requires the Vulkan backend.";
        }
    }

    VulkanDriver& getVulkanDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    // Command buffers that are independent from the ones of the driver.
    class Pools {
    public:
        explicit Pools(VulkanDriver& driver)
                : mPlatform(Peer::platform(driver)),
                  mResourceManager(Peer::resourceManager(driver)),
                  semaphores(mPlatform.getDevice(), &mResourceManager),
                  commands(mPlatform.getDevice(), mPlatform.getGraphicsQueue(),
                          mPlatform.getGraphicsQueueFamilyIndex(), VK_NULL_HANDLE, 0,
                          Peer::context(driver), &semaphores) {}

        ~Pools() {
            commands.terminate();
            mResourceManager.gc();
            semaphores.terminate();
        }

        void submit(int count) {
            for (int i = 0; i < count; ++i) {
                commands.get();
                EXPECT_TRUE(commands.flush());
            }
        }

        // Reclaims the command buffers in flight, which must be able to complete.
        void waitAndReclaim() {
            commands.wait();
            commands.gc();
            mResourceManager.gc();
        }

        // Ages the pools the same way as the driver does at the end of a frame.
        void endFrame() {
            commands.gc();
            mResourceManager.gc();
            commands.trim();
            semaphores.gc();
        }

        // Emulates the acquisition of a swapchain image.
        VkSemaphore injectAcquire() {
            auto const semaphore = commands.acquireSemaphore();
            VkSemaphore const handle = semaphore->getVkSemaphore();
            signalAcquire(mPlatform.getGraphicsQueue(), this, 0, handle);
            commands.injectDependency(handle, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            commands.retainSemaphore(semaphore);
            return handle;
        }

        void gcResources() { mResourceManager.gc(); }

    private:
        VulkanPlatform& mPlatform;
        fvkmemory::ResourceManager& mResourceManager;

    public:
        VulkanSemaphoreManager semaphores;
        VulkanCommands commands;
    };
};

TEST_F(VulkanSyncPoolsTest, AllocatesOnDemand) {
    SyncRecorder recorder;
    {
        Pools pools(getVulkanDriver());
        EXPECT_EQ(recorder.createdFences, MIN_FENCES);
        EXPECT_EQ(recorder.createdSemaphores, MIN_SEMAPHORES);
        EXPECT_EQ(recorder.allocatedCommandBuffers, 0);

        // Reclaiming as many command buffers as there are fences does not create another fence.
        recorder.stalled = true;
        pools.submit(MIN_FENCES);
        EXPECT_EQ(recorder.allocatedCommandBuffers, MIN_FENCES);
        recorder.stalled = false;
        pools.waitAndReclaim();
        EXPECT_EQ(recorder.createdFences, MIN_FENCES);
        EXPECT_EQ(recorder.createdSemaphores, MIN_SEMAPHORES);

        // Reclaimed command buffers are used again.
        for (int i = 0; i < 2 * FRAMES_BEFORE_TRIM; ++i) {
            pools.submit(2);
            pools.waitAndReclaim();
            pools.endFrame();
        }
        EXPECT_EQ(recorder.allocatedCommandBuffers, MIN_FENCES);
        EXPECT_EQ(recorder.createdFences, MIN_FENCES);
        EXPECT_EQ(recorder.createdSemaphores, MIN_SEMAPHORES);
        EXPECT_EQ(recorder.releasedCommandBuffers, 0);
        EXPECT_EQ(recorder.trimCount, 0);
    }
    EXPECT_EQ(recorder.liveFences(), 0);
    EXPECT_EQ(recorder.liveSemaphores(), 0);
}

TEST_F(VulkanSyncPoolsTest, BurstIsTrimmed) {
    SyncRecorder recorder;
    Pools pools(getVulkanDriver());

    recorder.stalled = true;
    pools.submit(FVK_MAX_COMMAND_BUFFERS);
    EXPECT_EQ(recorder.allocatedCommandBuffers, FVK_MAX_COMMAND_BUFFERS);
    EXPECT_EQ(recorder.createdFences, FVK_MAX_COMMAND_BUFFERS);
    EXPECT_EQ(recorder.createdSemaphores, FVK_MAX_COMMAND_BUFFERS);

    // Every slot is in use, so the next command buffer waits for one instead of allocating.
    recorder.stalled = false;
    pools.submit(1);
    EXPECT_EQ(recorder.allocatedCommandBuffers, FVK_MAX_COMMAND_BUFFERS);
    pools.waitAndReclaim();

    int const createdFences = recorder.createdFences;
    int const createdSemaphores = recorder.createdSemaphores;
    for (int i = 0; i < FRAMES_BEFORE_TRIM; ++i) {
        pools.endFrame();
    }
    EXPECT_EQ(recorder.liveFences(), createdFences);
    EXPECT_EQ(recorder.liveSemaphores(), createdSemaphores);
    EXPECT_EQ(recorder.releasedCommandBuffers, 0);
    EXPECT_EQ(recorder.trimCount, 0);

    pools.endFrame();
    EXPECT_EQ(recorder.liveFences(), MIN_FENCES);
    EXPECT_EQ(recorder.liveSemaphores(), MIN_SEMAPHORES);
    EXPECT_EQ(recorder.releasedCommandBuffers,
            FVK_MAX_COMMAND_BUFFERS - STEADY_STATE_COMMAND_BUFFERS);
    EXPECT_EQ(recorder.trimCount, 1);

    // There is nothing left to trim.
    for (int i = 0; i < 2 * FRAMES_BEFORE_TRIM; ++i) {
        pools.submit(1);
        pools.waitAndReclaim();
        pools.endFrame();
    }
    EXPECT_EQ(recorder.createdFences, createdFences);
    EXPECT_EQ(recorder.createdSemaphores, createdSemaphores);
    EXPECT_EQ(recorder.trimCount, 1);

    // The command buffers can be recorded again after their memory was released.
    recorder.stalled = true;
    pools.submit(FVK_MAX_COMMAND_BUFFERS);
    recorder.stalled = false;
    pools.waitAndReclaim();
    EXPECT_EQ(recorder.allocatedCommandBuffers, FVK_MAX_COMMAND_BUFFERS);
}

TEST_F(VulkanSyncPoolsTest, RecurringBurstIsNotTrimmed) {
    SyncRecorder recorder;
    Pools pools(getVulkanDriver());

    constexpr int BURST = 2 * STEADY_STATE_COMMAND_BUFFERS;
    for (int i = 0; i < 4 * FRAMES_BEFORE_TRIM; ++i) {
        recorder.stalled = true;
        pools.submit(BURST);
        recorder.stalled = false;
        pools.waitAndReclaim();
        pools.endFrame();
    }
    EXPECT_EQ(recorder.allocatedCommandBuffers, BURST);
    EXPECT_EQ(recorder.liveFences(), recorder.createdFences);
    EXPECT_EQ(recorder.liveSemaphores(), recorder.createdSemaphores);
    EXPECT_EQ(recorder.releasedCommandBuffers, 0);
}

TEST_F(VulkanSyncPoolsTest, TrimSkipsCommandBuffersInUse) {
    SyncRecorder recorder;
    Pools pools(getVulkanDriver());

    recorder.stalled = true;
    pools.submit(STEADY_STATE_COMMAND_BUFFERS + 1);
    pools.commands.get();
    for (int i = 0; i < 2 * FRAMES_BEFORE_TRIM; ++i) {
        pools.endFrame();
    }
    pools.commands.evictAll();
    EXPECT_EQ(recorder.releasedCommandBuffers, 0);

    recorder.stalled = false;
    EXPECT_TRUE(pools.commands.flush());
    pools.waitAndReclaim();
    pools.commands.evictAll();
    EXPECT_EQ(recorder.releasedCommandBuffers, STEADY_STATE_COMMAND_BUFFERS + 2);
}

TEST_F(VulkanSyncPoolsTest, SkipFrame) {
    constexpr int BURST = 20;
    DriverApi& api = getDriverApi();
    VulkanCommands& commands = Peer::commands(getVulkanDriver());
    flushAndWait();

    // The driver created the initial fences and semaphores before the recorder, so they have to be
    // added to the number of live objects.
    SyncRecorder recorder;
    auto const burst = [&] {
        recorder.stalled = true;
        for (int i = 0; i < BURST; ++i) {
            commands.get();
            EXPECT_TRUE(commands.flush());
        }
        recorder.stalled = false;
        flushAndWait();
    };

    burst();
    for (int i = 0; i < 3 * FRAMES_BEFORE_TRIM; ++i) {
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        executeCommands();
    }
    EXPECT_EQ(recorder.destroyedFences, 0);
    EXPECT_EQ(recorder.destroyedSemaphores, 0);
    EXPECT_EQ(recorder.releasedCommandBuffers, 0);
    EXPECT_EQ(recorder.trimCount, 0);

    // The fence and the semaphore of the last submission are still referenced.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    EXPECT_EQ(MIN_FENCES + recorder.liveFences(), 1);
    EXPECT_EQ(MIN_SEMAPHORES + recorder.liveSemaphores(), 1);
    EXPECT_GE(recorder.releasedCommandBuffers, BURST);
    EXPECT_EQ(recorder.trimCount, 1);

    // Without flags, the pools age like they do in any other frame.
    burst();
    int const liveFences = recorder.liveFences();
    int const liveSemaphores = recorder.liveSemaphores();
    EXPECT_GE(MIN_FENCES + liveFences, BURST);
    EXPECT_GE(MIN_SEMAPHORES + liveSemaphores, BURST);
    for (int i = 0; i < FRAMES_BEFORE_TRIM; ++i) {
        api.skipFrame(SkipFrameFlags::NONE);
        executeCommands();
    }
    EXPECT_EQ(recorder.liveFences(), liveFences);
    EXPECT_EQ(recorder.liveSemaphores(), liveSemaphores);
    api.skipFrame(SkipFrameFlags::NONE);
    executeCommands();
    EXPECT_EQ(MIN_FENCES + recorder.liveFences(), MIN_FENCES);
    EXPECT_EQ(MIN_SEMAPHORES + recorder.liveSemaphores(), MIN_SEMAPHORES);
    EXPECT_EQ(recorder.trimCount, 2);
}

TEST_F(VulkanSyncPoolsTest, ResetWithoutSubmit) {
    VulkanDriver& driver = getVulkanDriver();
    VulkanPlatform& platform = Peer::platform(driver);
    VkDevice const device = platform.getDevice();

    SyncRecorder recorder;
    VulkanSemaphoreManager semaphores(device, &Peer::resourceManager(driver));
    VulkanFencePool fences(Peer::context(driver), device, 1);
    VkCommandPoolCreateInfo const info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = platform.getGraphicsQueueFamilyIndex(),
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    ASSERT_EQ(bluevk::vkCreateCommandPool(device, &info, VKALLOC, &pool), VK_SUCCESS);
    {
        VulkanCommandBuffer commands(Peer::context(driver), fences, device,
                platform.getGraphicsQueue(), pool, &semaphores, false);
        for (int i = 0; i < 10; ++i) {
            commands.begin(i + 1);
            EXPECT_EQ(commands.getStatus(), VK_INCOMPLETE);
            EXPECT_EQ(bluevk::vkEndCommandBuffer(commands.buffer()), VK_SUCCESS);
            commands.reset();
        }
        EXPECT_EQ(recorder.createdFences, 1);
        EXPECT_EQ(recorder.createdSemaphores, MIN_SEMAPHORES);
        // The fence was never signaled.
        EXPECT_EQ(recorder.resetFenceCount, 0);

        commands.begin(11);
        std::shared_ptr<VulkanCmdFence> const status = commands.getFenceStatus();
        EXPECT_TRUE(commands.submit());
        EXPECT_EQ(bluevk::vkQueueWaitIdle(platform.getGraphicsQueue()), VK_SUCCESS);
        commands.refreshStatus(device);
        EXPECT_EQ(commands.getStatus(), VK_SUCCESS);

        // The fence is only recycled once it is no longer referenced.
        commands.reset();
        EXPECT_EQ(recorder.resetFenceCount, 0);
        commands.begin(12);
        EXPECT_NE(commands.getVkFence(), status->getVkFence());
        EXPECT_EQ(recorder.createdFences, 2);
    }
    EXPECT_EQ(recorder.resetFenceCount, 1);

    Peer::resourceManager(driver).gc();
    semaphores.terminate();
    fences.terminate();
    bluevk::vkDestroyCommandPool(device, pool, VKALLOC);
    EXPECT_EQ(recorder.liveFences(), 0);
    EXPECT_EQ(recorder.liveSemaphores(), 0);
}

TEST_F(VulkanSyncPoolsTest, InjectedSemaphoreIsHeldUntilCompletion) {
    SyncRecorder recorder;
    Pools pools(getVulkanDriver());

    std::set<VkSemaphore> semaphores;
    recorder.stalled = true;
    for (int i = 0; i < 10; ++i) {
        EXPECT_TRUE(semaphores.insert(pools.injectAcquire()).second);
        pools.submit(1);
        pools.endFrame();
    }

    recorder.stalled = false;
    pools.waitAndReclaim();
    int const created = recorder.createdSemaphores;
    EXPECT_TRUE(pools.commands.acquireSemaphore());
    EXPECT_EQ(recorder.createdSemaphores, created);
}

TEST_F(VulkanSyncPoolsTest, WaitsOnEveryInjectedSemaphore) {
    SyncRecorder recorder;
    Pools pools(getVulkanDriver());
    pools.submit(1);

    std::vector<VkSemaphore> semaphores;
    for (int i = 0; i < 4; ++i) {
        semaphores.push_back(pools.injectAcquire());
    }
    EXPECT_TRUE(pools.commands.hasInjectedDependencies());
    pools.submit(1);
    EXPECT_FALSE(pools.commands.hasInjectedDependencies());
    // The submission also waits on the previous one.
    EXPECT_EQ(recorder.lastWaits.size(), semaphores.size() + 1);
    for (VkSemaphore const semaphore : semaphores) {
        EXPECT_EQ(std::count(recorder.lastWaits.begin(), recorder.lastWaits.end(), semaphore), 1);
    }
    pools.waitAndReclaim();
    EXPECT_EQ(recorder.destroyedSemaphores, 0);
}

TEST_F(VulkanSyncPoolsTest, WaitsOnInjectedSemaphoresWithoutCommands) {
    SyncRecorder recorder;
    {
        Pools pools(getVulkanDriver());
        EXPECT_FALSE(pools.commands.flushWithDependencies());
        EXPECT_EQ(recorder.allocatedCommandBuffers, 0);

        pools.injectAcquire();
        EXPECT_FALSE(pools.commands.flush());
        EXPECT_EQ(recorder.unconsumedAcquires(), 1u);
        EXPECT_TRUE(pools.commands.flushWithDependencies());
        EXPECT_EQ(recorder.unconsumedAcquires(), 0u);

        // This one is waited on by terminate().
        pools.injectAcquire();
    }
    EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
    EXPECT_EQ(recorder.liveSemaphores(), 0);
}

TEST_F(VulkanSyncPoolsTest, FailedSubmit) {
#ifdef NDEBUG
    SyncRecorder recorder;
    Pools pools(getVulkanDriver());

    VkSemaphore const handle = pools.injectAcquire();
    recorder.failSubmits = true;
    // More failures than there can be command buffers in flight.
    for (int i = 0; i < 3 * FVK_MAX_COMMAND_BUFFERS; ++i) {
        pools.commands.get();
        EXPECT_FALSE(pools.commands.flush());
    }
    recorder.failSubmits = false;
    pools.gcResources();
    EXPECT_TRUE(pools.commands.getAgeCounter().getActiveAges().empty());

    // The next submission still waits on the semaphore, so it must not have been recycled.
    // This takes every idle semaphore out of the pool.
    std::vector<fvkmemory::resource_ptr<VulkanSemaphore>> semaphores;
    int const count = recorder.liveSemaphores();
    for (int i = 0; i < count; ++i) {
        semaphores.push_back(pools.commands.acquireSemaphore());
        EXPECT_NE(semaphores.back()->getVkSemaphore(), handle);
    }
    semaphores.clear();
    pools.submit(1);
    EXPECT_EQ(std::count(recorder.lastWaits.begin(), recorder.lastWaits.end(), handle), 1);
    pools.waitAndReclaim();
#else
    GTEST_SKIP() << "Failed submissions assert in debug builds.";
#endif
}

// Other threads can wait on a fence, and be the last to release it, while the backend thread
// reclaims the command buffer and trims the pools.
TEST_F(VulkanSyncPoolsTest, FenceWaitFromOtherThread) {
    using namespace std::chrono_literals;
    DriverApi& api = getDriverApi();
    for (int i = 0; i < 50; ++i) {
        FenceHandle const fence = api.createFence();
        executeCommands();
        std::vector<std::thread> threads;
        std::vector<FenceStatus> results(3, FenceStatus::ERROR);
        for (FenceStatus& result : results) {
            threads.emplace_back([this, fence, &result] {
                result = getDriver().fenceWait(fence, std::chrono::nanoseconds(10s).count());
            });
        }
        for (int j = 0; j < 5; ++j) {
            api.tick();
            api.skipFrame(j % 2 ? SkipFrameFlags::EVICT_CACHES : SkipFrameFlags::NONE);
            executeCommands();
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        for (FenceStatus const result : results) {
            EXPECT_EQ(result, FenceStatus::CONDITION_SATISFIED);
        }
        api.destroyFence(fence);
    }
    flushAndWait();
}

// ------------------------------------------------------------------------------------------------

// Renders to a swapchain of a platform that the test provides.
class VulkanAcquireSemaphoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (BackendTest::sBackend != Backend::VULKAN) {
            GTEST_SKIP() << "This test requires the Vulkan backend.";
        }
    }

    class Renderer {
    public:
        explicit Renderer(VulkanPlatform& platform, bool acquireInMakeCurrent = false)
                : mDriver(platform.createDriver(nullptr, getConfig(acquireInMakeCurrent))),
                  mApi(*mDriver, mQueue.getCircularBuffer()),
                  mRenderTarget(mApi.createDefaultRenderTarget()) {
            execute();
        }

        ~Renderer() {
            for (auto swapChain : mSwapChains) {
                mApi.destroySwapChain(swapChain);
            }
            mApi.destroyRenderTarget(mRenderTarget);
            // The swapchains are destroyed here.
            mApi.skipFrame(SkipFrameFlags::NONE);
            mApi.finish();
            execute();
            mDriver->purge();
            recorder.shutdown();
            mDriver->terminate();
            delete mDriver;
            // The driver created its initial semaphores before the recorder.
            EXPECT_EQ(recorder.liveSemaphores(), -MIN_SEMAPHORES);
            EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
        }

        void createSwapChain() {
            // The platforms of these tests do not use the window.
            mSwapChains.push_back(mApi.createSwapChain(this, 0));
            execute();
        }

        void destroySwapChain(size_t index) {
            mApi.destroySwapChain(mSwapChains[index]);
            mSwapChains.erase(mSwapChains.begin() + ptrdiff_t(index));
            mApi.skipFrame(SkipFrameFlags::NONE);
            execute();
        }

        void makeCurrent(size_t index) {
            mApi.makeCurrent(mSwapChains[index], mSwapChains[index]);
            execute();
        }

        void commit(size_t index = 0) {
            mApi.commit(mSwapChains[index]);
            execute();
        }

        void renderFrame(size_t index = 0) {
            renderPass(index);
            FenceHandle fence;
            if (cancelsFences) {
                fence = mApi.createFence();
            }
            mApi.commit(mSwapChains[index]);
            mApi.endFrame(0);
            execute();
            if (cancelsFences) {
                mDriver->fenceCancel(fence);
                mApi.destroyFence(fence);
            }
        }

        // Records a frame without presenting it.
        void renderPass(size_t index = 0) {
            RenderPassParams params = {};
            params.flags.clear = TargetBufferFlags::COLOR;
            params.flags.discardStart = TargetBufferFlags::ALL;
            params.viewport = { 0, 0, SIZE, SIZE };
            mApi.tick();
            mApi.beginFrame(0, 0, 0);
            mApi.makeCurrent(mSwapChains[index], mSwapChains[index]);
            mApi.beginRenderPass(mRenderTarget, params);
            mApi.endRenderPass();
            execute();
        }

        void flush() {
            mApi.flush();
            execute();
        }

        void finish() {
            mApi.finish();
            execute();
        }

    private:
        static Platform::DriverConfig getConfig(bool acquireInMakeCurrent) {
            static utils::FeatureFlagManager featureFlags;
            featureFlags.features.backend.vulkan.enable_acquire_swapchain_in_make_current =
                    acquireInMakeCurrent;
            Platform::DriverConfig config;
            config.featureFlagManager = &featureFlags;
            return config;
        }

        void execute() {
            mQueue.flush();
            for (auto& item : mQueue.waitForCommands()) {
                if (item.begin) {
                    mApi.execute(item.begin);
                    mQueue.releaseBuffer(item);
                }
            }
        }

        Driver* const mDriver;

    public:
        // Creating the driver loads the entry points again, so this must be created after it. This
        // is destroyed last in order to also cover the destruction of the driver.
        SyncRecorder recorder;
        // Cancels a fence that shares the status of the submission of each frame.
        bool cancelsFences = false;

    private:
        CommandBufferQueue mQueue{ 1024 * 1024, 3 * 1024 * 1024, /*paused=*/false };
        CommandStream mApi;
        Handle<HwRenderTarget> mRenderTarget;
        std::vector<Handle<HwSwapChain>> mSwapChains;
    };
};

// Emulates a presentation engine on top of offscreen images, which works on every device.
class OffscreenPlatform : public VulkanPlatform {
public:
    enum class Mode {
        // Signals the semaphore that the backend provides.
        BACKEND_SEMAPHORE,
        // Ignores the semaphore that the backend provides, and signals one of its own.
        OWN_SEMAPHORE,
        // Ignores the semaphore that the backend provides. The images are always ready.
        NO_SEMAPHORE,
        // Waits on the semaphore that the backend provides, and returns one of its own.
        CHAINED_SEMAPHORE,
    };

    explicit OffscreenPlatform(Mode mode) : mMode(mode) {}

    // Every semaphore that the backend provided to acquire().
    std::vector<VkSemaphore> provided;
    // Every semaphore that was passed to present().
    std::vector<VkSemaphore> presented;
    // Results for the next calls to acquire(), which succeed when this is empty.
    std::vector<VkResult> results;
    int recreateCount = 0;
    bool failsRecreate = false;
    bool flushAndWaitOnWindowResize = true;

    Customization getCustomization() const noexcept override {
        Customization customization;
        // The images do not belong to a VkSwapchainKHR.
        customization.transitionSwapChainImageLayoutForPresent = false;
        customization.flushAndWaitOnWindowResize = flushAndWaitOnWindowResize;
        return customization;
    }

    SwapChainPtr createSwapChain(void*, uint64_t flags, VkExtent2D) override {
        return VulkanPlatform::createSwapChain(nullptr, flags, { SIZE, SIZE });
    }

    VkResult recreate(SwapChainPtr handle) override {
        EXPECT_EQ(SyncRecorder::get().unconsumedAcquires(), 0u);
        SyncRecorder::get().destroySwapChain(handle);
        recreateCount++;
        return failsRecreate ? VK_ERROR_INITIALIZATION_FAILED : VK_SUCCESS;
    }

    VkResult acquire(SwapChainPtr handle, ImageSyncData* data) override {
        provided.push_back(data->backendSemaphore);
        VkResult result = VK_SUCCESS;
        if (!results.empty()) {
            result = results.back();
            results.pop_back();
        }
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            return result;
        }
        VulkanPlatform::acquire(handle, data);
        VkQueue const queue = getGraphicsQueue();
        VkSemaphore const backendSemaphore = data->backendSemaphore;
        switch (mMode) {
            case Mode::BACKEND_SEMAPHORE:
                data->imageReadySemaphore = backendSemaphore;
                break;
            case Mode::OWN_SEMAPHORE:
                data->imageReadySemaphore = createSemaphore();
                break;
            case Mode::NO_SEMAPHORE:
                break;
            case Mode::CHAINED_SEMAPHORE:
                data->imageReadySemaphore = createSemaphore();
                if (backendSemaphore != VK_NULL_HANDLE) {
                    signalAcquire(queue, handle, data->imageIndex, backendSemaphore);
                    VkSubmitInfo const info =
                            makeSubmit(&backendSemaphore, &data->imageReadySemaphore);
                    EXPECT_EQ(bluevk::vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE), VK_SUCCESS);
                    return result;
                }
                break;
        }
        signalAcquire(queue, handle, data->imageIndex, data->imageReadySemaphore);
        return result;
    }

    VkResult present(SwapChainPtr handle, uint32_t index, VkSemaphore finishedDrawing) override {
        presented.push_back(finishedDrawing);
        waitForPresent(getGraphicsQueue(), handle, index, finishedDrawing);
        return VK_SUCCESS;
    }

    void destroy(SwapChainPtr handle) override {
        if (SyncRecorder::get().failSubmits) {
            SyncRecorder::get().destroyAcquireSemaphores();
        }
        EXPECT_EQ(SyncRecorder::get().unconsumedAcquires(), 0u);
        SyncRecorder::get().destroySwapChain(handle);
        VulkanPlatform::destroy(handle);
    }

    void terminate() override {
        for (VkSemaphore const semaphore : mSemaphores) {
            bluevk::vkDestroySemaphore(getDevice(), semaphore, VKALLOC);
        }
        VulkanPlatform::terminate();
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

private:
    VkSemaphore createSemaphore() {
        VkSemaphoreCreateInfo const info = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkSemaphore semaphore = VK_NULL_HANDLE;
        EXPECT_EQ(bluevk::vkCreateSemaphore(getDevice(), &info, VKALLOC, &semaphore), VK_SUCCESS);
        mSemaphores.push_back(semaphore);
        return semaphore;
    }

    Mode const mMode;
    std::vector<VkSemaphore> mSemaphores;
};

using Mode = OffscreenPlatform::Mode;

TEST_F(VulkanAcquireSemaphoreTest, IsNotReusedWhileInFlight) {
    OffscreenPlatform platform(Mode::BACKEND_SEMAPHORE);
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    EXPECT_EQ(recorder.createdSemaphores, 0);

    constexpr size_t FRAMES = 12;
    recorder.stalled = true;
    for (size_t i = 0; i < FRAMES; ++i) {
        renderer.renderFrame();
    }
    // SyncRecorder checks that none of these is reused too early.
    EXPECT_EQ(platform.provided.size(), FRAMES);
    EXPECT_EQ(std::set<VkSemaphore>(platform.provided.begin(), platform.provided.end()).size(),
            FRAMES);

    recorder.stalled = false;
    renderer.finish();
    int created = 0;
    for (int i = 0; i < 4 * FRAMES_BEFORE_TRIM; ++i) {
        // The number of semaphores must not depend on whether the GPU is done by the end of the
        // frame.
        recorder.stalled = true;
        renderer.renderFrame();
        recorder.stalled = false;
        renderer.finish();
        if (i == 2 * FRAMES_BEFORE_TRIM) {
            created = recorder.createdSemaphores;
        }
    }
    // The semaphores from the stall were destroyed, and the remaining ones are reused.
    EXPECT_EQ(recorder.createdSemaphores, created);
    EXPECT_LE(recorder.liveSemaphores(), int(FRAMES) / 2);
}

// The images are acquired again before the previous presentation is known to have completed.
TEST_F(VulkanAcquireSemaphoreTest, PresentSemaphoreIsNotReusedWhileInFlight) {
    OffscreenPlatform platform(Mode::BACKEND_SEMAPHORE);
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    renderer.renderFrame();
    renderer.finish();

    recorder.stalled = true;
    for (int i = 0; i < 10; ++i) {
        renderer.renderFrame();
    }
    ASSERT_EQ(platform.presented.size(), 11u);
    EXPECT_EQ(std::count(platform.presented.begin(), platform.presented.end(),
                      platform.presented[0]),
            1);
    EXPECT_EQ(std::count(platform.provided.begin(), platform.provided.end(),
                      platform.presented[0]),
            0);
    recorder.stalled = false;
}

TEST_F(VulkanAcquireSemaphoreTest, FailedAcquire) {
    OffscreenPlatform platform(Mode::BACKEND_SEMAPHORE);
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();

    // A failed acquire leaves the semaphore unsignaled, so that it can be provided again.
    platform.results = { VK_ERROR_OUT_OF_DATE_KHR };
    renderer.renderFrame();
    EXPECT_EQ(platform.recreateCount, 1);
    ASSERT_EQ(platform.provided.size(), 2u);
    EXPECT_EQ(platform.provided[0], platform.provided[1]);

    platform.results = { VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_OUT_OF_DATE_KHR };
    renderer.renderFrame();
    for (int i = 0; i < 10; ++i) {
        renderer.renderFrame();
    }
    renderer.finish();
    EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
}

// Recreating the swapchain is tried again if it failed, as this is what gives the image back.
TEST_F(VulkanAcquireSemaphoreTest, FailedRecreate) {
    OffscreenPlatform platform(Mode::BACKEND_SEMAPHORE);
    Renderer renderer(platform);
    renderer.createSwapChain();

    platform.results = { VK_SUBOPTIMAL_KHR };
    platform.failsRecreate = true;
    renderer.renderFrame();
    renderer.renderFrame();
    EXPECT_EQ(platform.recreateCount, 2);
    EXPECT_EQ(platform.provided.size(), 1u);
    EXPECT_TRUE(platform.presented.empty());

    platform.failsRecreate = false;
    renderer.renderFrame();
    renderer.renderFrame();
    EXPECT_EQ(platform.recreateCount, 3);
    EXPECT_EQ(platform.presented.size(), 2u);
}

// Making another swapchain current abandons the image that was acquired for the first one, without
// ever rendering to it.
TEST_F(VulkanAcquireSemaphoreTest, SwitchSwapChainWithoutRendering) {
    OffscreenPlatform platform(Mode::BACKEND_SEMAPHORE);
    Renderer renderer(platform, true);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    renderer.createSwapChain();

    recorder.stalled = true;
    for (int i = 0; i < 5; ++i) {
        renderer.makeCurrent(0);
        EXPECT_EQ(recorder.unconsumedAcquires(), 1u);
        renderer.renderFrame(1);
        EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
        renderer.renderFrame(0);
    }
    recorder.stalled = false;

    // finish() waits on the semaphore even though there is nothing to submit.
    renderer.makeCurrent(0);
    EXPECT_EQ(recorder.unconsumedAcquires(), 1u);
    renderer.finish();
    EXPECT_EQ(recorder.unconsumedAcquires(), 0u);

    // So does the destruction of the swapchain, which is checked by ~Renderer().
    renderer.renderFrame(0);
    renderer.makeCurrent(1);
    EXPECT_EQ(recorder.unconsumedAcquires(), 1u);
}

// The image that was acquired must be waited for even if there is nothing to submit otherwise.
TEST_F(VulkanAcquireSemaphoreTest, PresentWithoutRendering) {
    OffscreenPlatform platform(Mode::BACKEND_SEMAPHORE);
    Renderer renderer(platform, true);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    renderer.createSwapChain();

    // This leaves a signal that is unrelated to the image that is presented.
    renderer.renderPass(1);
    renderer.flush();
    renderer.makeCurrent(0);
    EXPECT_EQ(recorder.unconsumedAcquires(), 1u);
    renderer.commit(0);
    EXPECT_EQ(platform.presented.size(), 1u);
    EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
}

class VulkanAcquireSemaphorePlatformTest : public VulkanAcquireSemaphoreTest,
                                           public ::testing::WithParamInterface<Mode> {
protected:
    void testSuboptimalAcquire(bool flushAndWaitOnWindowResize) {
        OffscreenPlatform platform(GetParam());
        platform.flushAndWaitOnWindowResize = flushAndWaitOnWindowResize;
        Renderer renderer(platform);
        SyncRecorder& recorder = renderer.recorder;
        renderer.createSwapChain();
        renderer.renderFrame();
        renderer.renderFrame();
        recorder.stalled = true;
        renderer.renderFrame();

        platform.results = { VK_SUBOPTIMAL_KHR };
        renderer.renderFrame();
        EXPECT_EQ(platform.recreateCount, 1);
        EXPECT_EQ(recorder.unconsumedAcquires(), 0u);

        // There is no third attempt, so the next submission waits on the semaphore.
        platform.results = { VK_SUBOPTIMAL_KHR, VK_SUBOPTIMAL_KHR };
        renderer.renderFrame();
        EXPECT_EQ(platform.recreateCount, 2);
        EXPECT_EQ(recorder.unconsumedAcquires(), GetParam() == Mode::NO_SEMAPHORE ? 0u : 1u);
        for (int i = 0; i < 10; ++i) {
            renderer.renderFrame();
            EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
            // The image that was abandoned is given back by recreating the swapchain once.
            EXPECT_EQ(platform.recreateCount, 3);
        }
        recorder.stalled = false;

        platform.results = { VK_SUBOPTIMAL_KHR, VK_SUBOPTIMAL_KHR };
        renderer.renderFrame();
        renderer.finish();
        EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
    }
};

// A suboptimal acquire signals the semaphore, but the image is abandoned.
TEST_P(VulkanAcquireSemaphorePlatformTest, SuboptimalAcquire) { testSuboptimalAcquire(true); }

TEST_P(VulkanAcquireSemaphorePlatformTest, SuboptimalAcquireWithoutFlush) {
    testSuboptimalAcquire(false);
}

// The very first acquire is the only one that provides a semaphore to a platform that ignores it.
TEST_P(VulkanAcquireSemaphorePlatformTest, FirstAcquireIsSuboptimal) {
    OffscreenPlatform platform(GetParam());
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    platform.results = { VK_SUBOPTIMAL_KHR };
    recorder.stalled = true;
    for (int i = 0; i < 10; ++i) {
        renderer.renderFrame();
    }
    recorder.stalled = false;
    renderer.finish();
    EXPECT_EQ(recorder.unconsumedAcquires(), 0u);
    ASSERT_EQ(platform.provided.size(), 11u);
    bool const isUsed = GetParam() == Mode::BACKEND_SEMAPHORE;
    EXPECT_NE(platform.provided[0], VkSemaphore(VK_NULL_HANDLE));
    EXPECT_EQ(platform.provided[1] != VK_NULL_HANDLE, isUsed);
}

// Platforms that predate the semaphore provided by the backend keep on working.
TEST_P(VulkanAcquireSemaphorePlatformTest, StopsProvidingUnusedSemaphores) {
    OffscreenPlatform platform(GetParam());
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();

    constexpr int FRAMES = 10;
    recorder.stalled = true;
    for (int i = 0; i < FRAMES; ++i) {
        renderer.renderFrame();
    }
    recorder.stalled = false;
    renderer.finish();

    ASSERT_EQ(platform.provided.size(), size_t(FRAMES));
    bool const isUsed = GetParam() == Mode::BACKEND_SEMAPHORE;
    EXPECT_NE(platform.provided[0], VkSemaphore(VK_NULL_HANDLE));
    for (int i = 1; i < FRAMES; ++i) {
        EXPECT_EQ(platform.provided[i] != VK_NULL_HANDLE, isUsed);
    }
}

TEST_P(VulkanAcquireSemaphorePlatformTest, FailedSubmit) {
#ifdef NDEBUG
    OffscreenPlatform platform(GetParam());
    Renderer renderer(platform, true);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    renderer.createSwapChain();
    renderer.renderFrame(0);
    size_t presentCount = platform.presented.size();
    bool const hasSemaphore = GetParam() != Mode::NO_SEMAPHORE;

    // The swapchain is not recreated as long as nothing waited on the semaphore.
    platform.results = { VK_SUBOPTIMAL_KHR };
    recorder.failSubmits = true;
    renderer.renderFrame(0);
    EXPECT_EQ(platform.recreateCount, hasSemaphore ? 0 : 1);
    EXPECT_EQ(platform.presented.size(), presentCount);
    recorder.failSubmits = false;
    renderer.renderFrame(0);
    EXPECT_EQ(platform.recreateCount, 1);
    EXPECT_EQ(platform.presented.size(), ++presentCount);

    // The semaphore can also be the one of another swapchain. An error is only reported once here,
    // but the swapchain still has to be recreated.
    renderer.makeCurrent(1);
    platform.results = { VK_ERROR_OUT_OF_DATE_KHR };
    recorder.failSubmits = true;
    renderer.renderFrame(0);
    EXPECT_EQ(platform.recreateCount, hasSemaphore ? 1 : 2);
    recorder.failSubmits = false;
    renderer.renderFrame(0);
    EXPECT_EQ(platform.recreateCount, 2);
    EXPECT_EQ(platform.presented.size(), ++presentCount);

    // The image is not presented if only the first of its submissions succeeded.
    renderer.renderPass(0);
    renderer.flush();
    renderer.renderPass(0);
    recorder.failSubmits = true;
    renderer.commit(0);
    EXPECT_EQ(platform.presented.size(), presentCount);
    recorder.failSubmits = false;
    renderer.renderFrame(0);
    EXPECT_EQ(platform.presented.size(), ++presentCount);

    // A destroyed swapchain leaves nothing behind for later submissions to wait on.
    if (GetParam() == Mode::OWN_SEMAPHORE || GetParam() == Mode::CHAINED_SEMAPHORE) {
        renderer.makeCurrent(0);
        EXPECT_EQ(recorder.unconsumedAcquires(), 1u);
        recorder.failSubmits = true;
        renderer.destroySwapChain(0);
        recorder.failSubmits = false;
        renderer.renderFrame(0);
        EXPECT_EQ(platform.presented.size(), ++presentCount);
    }
#else
    GTEST_SKIP() << "Failed submissions assert in debug builds.";
#endif
}

INSTANTIATE_TEST_SUITE_P(Modes, VulkanAcquireSemaphorePlatformTest,
        ::testing::Values(Mode::BACKEND_SEMAPHORE, Mode::OWN_SEMAPHORE, Mode::NO_SEMAPHORE,
                Mode::CHAINED_SEMAPHORE));

// Creates a real VkSwapchainKHR for a surface that is not displayed.
class HeadlessSurfacePlatform : public VulkanPlatform {
public:
    explicit HeadlessSurfacePlatform(bool forwardsSyncData)
            : mForwardsSyncData(forwardsSyncData) {}

    static bool isSupported() {
        uint32_t count = 0;
        if (!bluevk::initialize()) {
            return false;
        }
        bluevk::vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> extensions(count);
        bluevk::vkEnumerateInstanceExtensionProperties(nullptr, &count, extensions.data());
        return std::any_of(extensions.begin(), extensions.end(), [](auto const& extension) {
            return std::string(extension.extensionName) == VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME;
        });
    }

    VkResult acquire(SwapChainPtr handle, ImageSyncData* data) override {
        acquireCount++;
        if (mForwardsSyncData) {
            return VulkanPlatform::acquire(handle, data);
        }
        ImageSyncData local;
        VkResult const result = VulkanPlatform::acquire(handle, &local);
        data->imageIndex = local.imageIndex;
        data->imageReadySemaphore = local.imageReadySemaphore;
        return result;
    }

    bool hasResized(SwapChainPtr) override { return std::exchange(resize, false); }

    bool resize = false;
    int acquireCount = 0;

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override {
        return { VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME };
    }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance instance, uint64_t) const noexcept override {
        VkHeadlessSurfaceCreateInfoEXT const info = {
            .sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT,
        };
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        EXPECT_EQ(bluevk::vkCreateHeadlessSurfaceEXT(instance, &info, VKALLOC, &surface),
                VK_SUCCESS);
        return { surface, VkExtent2D{ SIZE, SIZE } };
    }

private:
    bool const mForwardsSyncData;
};

TEST_F(VulkanAcquireSemaphoreTest, HeadlessSurface) {
    if (!HeadlessSurfacePlatform::isSupported()) {
        GTEST_SKIP() << "This test requires VK_EXT_headless_surface.";
    }
    HeadlessSurfacePlatform platform(true);
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    EXPECT_EQ(recorder.createdSemaphores, 0);

    for (int i = 0; i < 3 * FRAMES_BEFORE_TRIM; ++i) {
        // The backend does not see any frame complete for a while.
        recorder.stalled = i >= 5 && i < 12;
        // Recreate the swapchain with and without frames in flight.
        platform.resize = i == 13 || i == 20;
        renderer.renderFrame();
    }
    renderer.finish();
    // The semaphores that were created during the stall have been destroyed.
    EXPECT_GT(recorder.createdSemaphores, 0);
    EXPECT_LE(recorder.liveSemaphores(), FVK_MAX_COMMAND_BUFFERS / 4);
}

// The platform uses its semaphores in turn, so the backend must not have too many frames in flight.
TEST_F(VulkanAcquireSemaphoreTest, HeadlessSurfaceWithoutBackendSemaphoreStalled) {
    if (!HeadlessSurfacePlatform::isSupported()) {
        GTEST_SKIP() << "This test requires VK_EXT_headless_surface.";
    }
    for (bool const cancelsFences : { false, true }) {
        HeadlessSurfacePlatform platform(false);
        Renderer renderer(platform);
        renderer.cancelsFences = cancelsFences;
        renderer.createSwapChain();

        renderer.recorder.stalled = true;
        for (int i = 0; i < 3 * FVK_MAX_COMMAND_BUFFERS; ++i) {
            renderer.renderFrame();
        }
        renderer.recorder.stalled = false;
        renderer.finish();
    }
}

// If the backend can't tell whether a semaphore of the platform can be used again, then it must not
// acquire an image.
TEST_F(VulkanAcquireSemaphoreTest, HeadlessSurfaceWithoutBackendSemaphoreFailedWait) {
    if (!HeadlessSurfacePlatform::isSupported()) {
        GTEST_SKIP() << "This test requires VK_EXT_headless_surface.";
    }
    HeadlessSurfacePlatform platform(false);
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();

    recorder.stalled = true;
    recorder.failSingleWaits = true;
    for (int i = 0; i < 3 * FVK_MAX_COMMAND_BUFFERS; ++i) {
        renderer.renderFrame();
    }
    int const acquireCount = platform.acquireCount;
    EXPECT_GT(acquireCount, 0);
    EXPECT_LT(acquireCount, FVK_MAX_COMMAND_BUFFERS);

    // Every frame acquires an image again once waiting works.
    recorder.failSingleWaits = false;
    for (int i = 0; i < FVK_MAX_COMMAND_BUFFERS; ++i) {
        renderer.renderFrame();
    }
    EXPECT_EQ(platform.acquireCount, acquireCount + FVK_MAX_COMMAND_BUFFERS);
    recorder.stalled = false;
    renderer.finish();
}

TEST_F(VulkanAcquireSemaphoreTest, HeadlessSurfaceWithoutBackendSemaphore) {
    if (!HeadlessSurfacePlatform::isSupported()) {
        GTEST_SKIP() << "This test requires VK_EXT_headless_surface.";
    }
    HeadlessSurfacePlatform platform(false);
    Renderer renderer(platform);
    SyncRecorder& recorder = renderer.recorder;
    renderer.createSwapChain();
    EXPECT_EQ(recorder.createdSemaphores, 0);

    // The platform creates one semaphore per frame, until it can use the oldest one again.
    for (int i = 0; i < 2 * FVK_MAX_COMMAND_BUFFERS; ++i) {
        renderer.renderFrame();
        renderer.finish();
        int const expected = std::min(i + 1, FVK_MAX_COMMAND_BUFFERS);
        EXPECT_GE(recorder.liveSemaphores(), expected - MIN_SEMAPHORES);
        EXPECT_LE(recorder.createdSemaphores, expected + MIN_SEMAPHORES);
    }
    platform.resize = true;
    renderer.renderFrame();
    renderer.finish();
    EXPECT_LE(recorder.liveSemaphores(), MIN_SEMAPHORES);
}

} // namespace
} // namespace test
