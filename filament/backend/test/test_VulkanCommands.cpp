/*
 * Copyright (C) 2027 The Android Open Source Project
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

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

#include "BackendTest.h"
#include "Skip.h"

#include "noop/NoopDriver.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanReadPixels.h"
#include "vulkan/VulkanSemaphoreManager.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/VulkanSwapChain.h"
#include "vulkan/VulkanTexture.h"

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <utils/FixedCapacityVector.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace test {

using namespace filament::backend;

struct VulkanCommandsTestPeer {
    static VkDevice getDevice(VulkanDriver& driver) noexcept {
        return driver.mPlatform->getDevice();
    }
    static VulkanContext const& getContext(VulkanDriver const& driver) noexcept {
        return driver.mContext;
    }
    static VulkanCommands& getCommands(VulkanDriver& driver) noexcept {
        return driver.mCommands;
    }
    static fvkmemory::ResourceManager& getResourceManager(VulkanDriver& driver) noexcept {
        return driver.mResourceManager;
    }
};

namespace {

template<typename Handle>
Handle makeFakeHandle(uintptr_t id) noexcept {
    if constexpr (std::is_pointer_v<Handle>) {
        return reinterpret_cast<Handle>(id);
    } else {
        return static_cast<Handle>(id);
    }
}

struct RecordedSubmit {
    VkQueue queue = VK_NULL_HANDLE;
    bool isProtected = false;
    std::vector<VkCommandBuffer> cmdBuffers;
    std::vector<VkSemaphore> waitSemaphores;
    std::vector<VkPipelineStageFlags> waitStages;
    std::vector<VkSemaphore> signalSemaphores;
    VkFence fence = VK_NULL_HANDLE;
};

struct RecordedImageBarrier {
    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
    VkPipelineStageFlags srcStage = 0;
    VkPipelineStageFlags dstStage = 0;
    uint32_t memoryBarrierCount = 0;
    uint32_t bufferBarrierCount = 0;
    uint32_t imageBarrierCount = 0;
    VkImage image = VK_NULL_HANDLE;
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkAccessFlags srcAccess = 0;
    VkAccessFlags dstAccess = 0;
    VkImageSubresourceRange range{};
};

struct RecordedBufferBarrier {
    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
    VkPipelineStageFlags srcStage = 0;
    VkPipelineStageFlags dstStage = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkAccessFlags srcAccess = 0;
    VkAccessFlags dstAccess = 0;
};

struct FakeVulkanState {
    std::mutex mutex;
    uintptr_t nextId = 0x1000;
    VkResult nextSubmitResult = VK_SUCCESS;
    VkQueue failQueue = VK_NULL_HANDLE;
    uint32_t waitForFencesCount = 0;
    uint32_t doubleSignalCount = 0;
    std::unordered_set<uint64_t> signaledSemaphores;
    std::unordered_set<uint64_t> signaledFences;
    std::vector<RecordedSubmit> submits;
    std::vector<RecordedImageBarrier> barriers;
    std::unordered_set<VkCommandPool> protectedPools;
    std::unordered_set<VkCommandBuffer> protectedCmdBuffers;

    template<typename Handle>
    Handle alloc() {
        return makeFakeHandle<Handle>(nextId++);
    }

    template<typename Handle>
    static uint64_t handleKey(Handle h) noexcept {
        if constexpr (std::is_pointer_v<Handle>) {
            return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(h));
        } else {
            return static_cast<uint64_t>(h);
        }
    }

    static uint64_t semKey(VkSemaphore s) noexcept { return handleKey(s); }

    static uint64_t fenceKey(VkFence f) noexcept { return handleKey(f); }
};

FakeVulkanState* gState = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateCommandPool(VkDevice,
        VkCommandPoolCreateInfo const* pCreateInfo, VkAllocationCallbacks const*,
        VkCommandPool* pCommandPool) {
    std::lock_guard const lock(gState->mutex);
    *pCommandPool = gState->alloc<VkCommandPool>();
    if ((pCreateInfo->flags & VK_COMMAND_POOL_CREATE_PROTECTED_BIT) != 0) {
        gState->protectedPools.insert(*pCommandPool);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroyCommandPool(VkDevice, VkCommandPool,
        VkAllocationCallbacks const*) {}

VKAPI_ATTR VkResult VKAPI_CALL fakeAllocateCommandBuffers(VkDevice,
        VkCommandBufferAllocateInfo const* pAllocateInfo, VkCommandBuffer* pCommandBuffers) {
    std::lock_guard const lock(gState->mutex);
    bool const isProt = gState->protectedPools.count(pAllocateInfo->commandPool) != 0;
    for (uint32_t i = 0; i < pAllocateInfo->commandBufferCount; ++i) {
        pCommandBuffers[i] = gState->alloc<VkCommandBuffer>();
        if (isProt) {
            gState->protectedCmdBuffers.insert(pCommandBuffers[i]);
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeBeginCommandBuffer(VkCommandBuffer,
        VkCommandBufferBeginInfo const*) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeEndCommandBuffer(VkCommandBuffer) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateFence(VkDevice, VkFenceCreateInfo const*,
        VkAllocationCallbacks const*, VkFence* pFence) {
    std::lock_guard const lock(gState->mutex);
    *pFence = gState->alloc<VkFence>();
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroyFence(VkDevice, VkFence, VkAllocationCallbacks const*) {}

VKAPI_ATTR VkResult VKAPI_CALL fakeResetFences(VkDevice, uint32_t fenceCount,
        VkFence const* pFences) {
    std::lock_guard const lock(gState->mutex);
    for (uint32_t i = 0; i < fenceCount; ++i) {
        gState->signaledFences.erase(FakeVulkanState::fenceKey(pFences[i]));
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeGetFenceStatus(VkDevice, VkFence fence) {
    std::lock_guard const lock(gState->mutex);
    return gState->signaledFences.count(FakeVulkanState::fenceKey(fence)) ? VK_SUCCESS
                                                                          : VK_NOT_READY;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeWaitForFences(VkDevice, uint32_t fenceCount,
        VkFence const* pFences, VkBool32, uint64_t) {
    std::lock_guard const lock(gState->mutex);
    ++gState->waitForFencesCount;
    for (uint32_t i = 0; i < fenceCount; ++i) {
        gState->signaledFences.insert(FakeVulkanState::fenceKey(pFences[i]));
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateSemaphore(VkDevice, VkSemaphoreCreateInfo const*,
        VkAllocationCallbacks const*, VkSemaphore* pSemaphore) {
    std::lock_guard const lock(gState->mutex);
    *pSemaphore = gState->alloc<VkSemaphore>();
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroySemaphore(VkDevice, VkSemaphore sem,
        VkAllocationCallbacks const*) {
    std::lock_guard const lock(gState->mutex);
    gState->signaledSemaphores.erase(FakeVulkanState::semKey(sem));
}

VKAPI_ATTR VkResult VKAPI_CALL fakeQueueSubmit(VkQueue queue, uint32_t submitCount,
        VkSubmitInfo const* pSubmits, VkFence fence) {
    std::lock_guard const lock(gState->mutex);
    if (gState->nextSubmitResult != VK_SUCCESS &&
            (gState->failQueue == VK_NULL_HANDLE || gState->failQueue == queue)) {
        return gState->nextSubmitResult;
    }
    for (uint32_t i = 0; i < submitCount; ++i) {
        RecordedSubmit rec;
        rec.queue = queue;
        rec.fence = fence;
        if (pSubmits[i].pNext) {
            auto const* prot = static_cast<VkProtectedSubmitInfo const*>(pSubmits[i].pNext);
            if (prot->sType == VK_STRUCTURE_TYPE_PROTECTED_SUBMIT_INFO) {
                rec.isProtected = (prot->protectedSubmit == VK_TRUE);
            }
        }
        rec.cmdBuffers.assign(pSubmits[i].pCommandBuffers,
                pSubmits[i].pCommandBuffers + pSubmits[i].commandBufferCount);
        rec.waitSemaphores.assign(pSubmits[i].pWaitSemaphores,
                pSubmits[i].pWaitSemaphores + pSubmits[i].waitSemaphoreCount);
        rec.waitStages.assign(pSubmits[i].pWaitDstStageMask,
                pSubmits[i].pWaitDstStageMask + pSubmits[i].waitSemaphoreCount);
        rec.signalSemaphores.assign(pSubmits[i].pSignalSemaphores,
                pSubmits[i].pSignalSemaphores + pSubmits[i].signalSemaphoreCount);
        for (VkSemaphore ws : rec.waitSemaphores) {
            gState->signaledSemaphores.erase(FakeVulkanState::semKey(ws));
        }
        for (VkSemaphore ss : rec.signalSemaphores) {
            auto const [it, inserted] =
                    gState->signaledSemaphores.insert(FakeVulkanState::semKey(ss));
            if (!inserted) {
                ++gState->doubleSignalCount;
            }
        }
        gState->submits.push_back(std::move(rec));
    }
    if (fence != VK_NULL_HANDLE) {
        gState->signaledFences.insert(FakeVulkanState::fenceKey(fence));
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeCmdPipelineBarrier(VkCommandBuffer commandBuffer,
        VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
        VkDependencyFlags, uint32_t memoryBarrierCount, VkMemoryBarrier const*,
        uint32_t bufferMemoryBarrierCount, VkBufferMemoryBarrier const*,
        uint32_t imageMemoryBarrierCount, VkImageMemoryBarrier const* pImageMemoryBarriers) {
    std::lock_guard const lock(gState->mutex);
    if (imageMemoryBarrierCount == 0) {
        gState->barriers.push_back({
            .cmdBuffer = commandBuffer,
            .srcStage = srcStageMask,
            .dstStage = dstStageMask,
            .memoryBarrierCount = memoryBarrierCount,
            .bufferBarrierCount = bufferMemoryBarrierCount,
            .imageBarrierCount = 0,
        });
        return;
    }
    for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
        auto const& ib = pImageMemoryBarriers[i];
        gState->barriers.push_back({
            .cmdBuffer = commandBuffer,
            .srcStage = srcStageMask,
            .dstStage = dstStageMask,
            .memoryBarrierCount = memoryBarrierCount,
            .bufferBarrierCount = bufferMemoryBarrierCount,
            .imageBarrierCount = imageMemoryBarrierCount,
            .image = ib.image,
            .oldLayout = ib.oldLayout,
            .newLayout = ib.newLayout,
            .srcAccess = ib.srcAccessMask,
            .dstAccess = ib.dstAccessMask,
            .range = ib.subresourceRange,
        });
    }
}

class FakeVulkanPlatform final : public VulkanPlatform {
public:
    Customization customization{};
    bool protectedSwapChain = false;
    VkSemaphore acquireSemaphore = VK_NULL_HANDLE;
    VkImage swapImage = VK_NULL_HANDLE;
    std::vector<VkSemaphore> presentedSemaphores;

    Customization getCustomization() const noexcept override { return customization; }

    SwapChainPtr createSwapChain(void*, uint64_t, VkExtent2D) override {
        return reinterpret_cast<SwapChainPtr>(uintptr_t(0xBEEF));
    }

    SwapChainBundle getSwapChainBundle(SwapChainPtr) override {
        SwapChainBundle bundle;
        bundle.colors = utils::FixedCapacityVector<VkImage>::with_capacity(1);
        bundle.colors.push_back(swapImage);
        bundle.colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
        bundle.extent = { 16, 16 };
        bundle.layerCount = 1;
        bundle.isProtected = protectedSwapChain;
        return bundle;
    }

    VkResult acquire(SwapChainPtr, ImageSyncData* out) override {
        out->imageIndex = 0;
        out->imageReadySemaphore = acquireSemaphore;
        return VK_SUCCESS;
    }

    VkResult present(SwapChainPtr, uint32_t, VkSemaphore finishedDrawing) override {
        presentedSemaphores.push_back(finishedDrawing);
        return VK_SUCCESS;
    }

    bool hasResized(SwapChainPtr) override { return false; }
    bool isProtected(SwapChainPtr) override { return protectedSwapChain; }
    VkResult recreate(SwapChainPtr) override { return VK_SUCCESS; }
    void destroy(SwapChainPtr) override {}
    void terminate() override {}

    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }
    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, { 0, 0 } };
    }
};

class VulkanCommandsUnitTest : public ::testing::Test {
protected:
    static constexpr VkPipelineStageFlags kCrossQueueStages =
            VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "VulkanCommands is a Vulkan backend component");
        mOrigCreateCommandPool = bluevk::vkCreateCommandPool;
        mOrigDestroyCommandPool = bluevk::vkDestroyCommandPool;
        mOrigAllocateCommandBuffers = bluevk::vkAllocateCommandBuffers;
        mOrigBeginCommandBuffer = bluevk::vkBeginCommandBuffer;
        mOrigEndCommandBuffer = bluevk::vkEndCommandBuffer;
        mOrigCreateFence = bluevk::vkCreateFence;
        mOrigDestroyFence = bluevk::vkDestroyFence;
        mOrigResetFences = bluevk::vkResetFences;
        mOrigGetFenceStatus = bluevk::vkGetFenceStatus;
        mOrigWaitForFences = bluevk::vkWaitForFences;
        mOrigCreateSemaphore = bluevk::vkCreateSemaphore;
        mOrigDestroySemaphore = bluevk::vkDestroySemaphore;
        mOrigQueueSubmit = bluevk::vkQueueSubmit;
        mOrigCmdPipelineBarrier = bluevk::vkCmdPipelineBarrier;

        mState = std::make_unique<FakeVulkanState>();
        gState = mState.get();

        bluevk::vkCreateCommandPool = &fakeCreateCommandPool;
        bluevk::vkDestroyCommandPool = &fakeDestroyCommandPool;
        bluevk::vkAllocateCommandBuffers = &fakeAllocateCommandBuffers;
        bluevk::vkBeginCommandBuffer = &fakeBeginCommandBuffer;
        bluevk::vkEndCommandBuffer = &fakeEndCommandBuffer;
        bluevk::vkCreateFence = &fakeCreateFence;
        bluevk::vkDestroyFence = &fakeDestroyFence;
        bluevk::vkResetFences = &fakeResetFences;
        bluevk::vkGetFenceStatus = &fakeGetFenceStatus;
        bluevk::vkWaitForFences = &fakeWaitForFences;
        bluevk::vkCreateSemaphore = &fakeCreateSemaphore;
        bluevk::vkDestroySemaphore = &fakeDestroySemaphore;
        bluevk::vkQueueSubmit = &fakeQueueSubmit;
        bluevk::vkCmdPipelineBarrier = &fakeCmdPipelineBarrier;
        mHooked = true;

        mDevice = makeFakeHandle<VkDevice>(0x100);
        mQueue = makeFakeHandle<VkQueue>(0x200);
        mProtectedQueue = makeFakeHandle<VkQueue>(0x300);
        mResourceManager = std::make_unique<fvkmemory::ResourceManager>(
                FVK_HANDLE_ARENA_SIZE_IN_MB * 1024u * 1024u, false, false);
        mSemaphoreManager =
                std::make_unique<VulkanSemaphoreManager>(mDevice, mResourceManager.get());
        mCommands = std::make_unique<VulkanCommands>(mDevice, mQueue, 0, mProtectedQueue, 1,
                mContext, mSemaphoreManager.get());
    }

    void TearDown() override {
        if (!mHooked) {
            return;
        }
        if (mCommands) {
            mCommands->terminate();
            mCommands.reset();
        }
        if (mResourceManager) {
            mResourceManager->terminate();
            mResourceManager.reset();
        }
        if (mSemaphoreManager) {
            mSemaphoreManager->terminate();
            mSemaphoreManager.reset();
        }
        gState = nullptr;
        bluevk::vkCreateCommandPool = mOrigCreateCommandPool;
        bluevk::vkDestroyCommandPool = mOrigDestroyCommandPool;
        bluevk::vkAllocateCommandBuffers = mOrigAllocateCommandBuffers;
        bluevk::vkBeginCommandBuffer = mOrigBeginCommandBuffer;
        bluevk::vkEndCommandBuffer = mOrigEndCommandBuffer;
        bluevk::vkCreateFence = mOrigCreateFence;
        bluevk::vkDestroyFence = mOrigDestroyFence;
        bluevk::vkResetFences = mOrigResetFences;
        bluevk::vkGetFenceStatus = mOrigGetFenceStatus;
        bluevk::vkWaitForFences = mOrigWaitForFences;
        bluevk::vkCreateSemaphore = mOrigCreateSemaphore;
        bluevk::vkDestroySemaphore = mOrigDestroySemaphore;
        bluevk::vkQueueSubmit = mOrigQueueSubmit;
        bluevk::vkCmdPipelineBarrier = mOrigCmdPipelineBarrier;
    }

    bool mHooked = false;
    std::unique_ptr<FakeVulkanState> mState;
    VulkanContext mContext;
    VkDevice mDevice = VK_NULL_HANDLE;
    VkQueue mQueue = VK_NULL_HANDLE;
    VkQueue mProtectedQueue = VK_NULL_HANDLE;
    std::unique_ptr<fvkmemory::ResourceManager> mResourceManager;
    std::unique_ptr<VulkanSemaphoreManager> mSemaphoreManager;
    std::unique_ptr<VulkanCommands> mCommands;

    PFN_vkCreateCommandPool mOrigCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool mOrigDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers mOrigAllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer mOrigBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer mOrigEndCommandBuffer = nullptr;
    PFN_vkCreateFence mOrigCreateFence = nullptr;
    PFN_vkDestroyFence mOrigDestroyFence = nullptr;
    PFN_vkResetFences mOrigResetFences = nullptr;
    PFN_vkGetFenceStatus mOrigGetFenceStatus = nullptr;
    PFN_vkWaitForFences mOrigWaitForFences = nullptr;
    PFN_vkCreateSemaphore mOrigCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore mOrigDestroySemaphore = nullptr;
    PFN_vkQueueSubmit mOrigQueueSubmit = nullptr;
    PFN_vkCmdPipelineBarrier mOrigCmdPipelineBarrier = nullptr;
};

TEST_F(VulkanCommandsUnitTest, BeforeFirstSubmitFenceIsCompletedWithoutSubmit) {
    EXPECT_FALSE(mCommands->isRecording());
    auto fence = mCommands->getActiveOrMostRecentFenceStatus();
    ASSERT_NE(fence, nullptr);
    EXPECT_EQ(fence->getStatus(), VK_SUCCESS);
    EXPECT_EQ(fence->wait(mDevice, 0, std::chrono::steady_clock::now()),
            FenceStatus::CONDITION_SATISFIED);
    EXPECT_FALSE(mCommands->isRecording());
    EXPECT_FALSE(mCommands->flush());
    EXPECT_TRUE(mState->submits.empty());
}

TEST_F(VulkanCommandsUnitTest, ActiveFencePrecedenceRegularAndProtected) {
    auto regFence = mCommands->get().getFenceStatus();
    EXPECT_TRUE(mCommands->isRecording(false));
    EXPECT_FALSE(mCommands->isRecording(true));
    EXPECT_EQ(mCommands->getActiveOrMostRecentFenceStatus(), regFence);

    auto protFence = mCommands->getProtected().getFenceStatus();
    EXPECT_TRUE(mCommands->isRecording(true));
    EXPECT_EQ(mCommands->getActiveOrMostRecentFenceStatus(), protFence);

    EXPECT_TRUE(mCommands->flush());
    EXPECT_FALSE(mCommands->isRecording());
    EXPECT_EQ(mCommands->getActiveOrMostRecentFenceStatus(), protFence);
}

TEST_F(VulkanCommandsUnitTest, SingleQueueNoSemaphoreChainingAndNoDoubleSignal) {
    // Non-present flush: zero wait and zero signal semaphores.
    (void) mCommands->get();
    EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/false));
    ASSERT_EQ(mState->submits.size(), 1u);
    EXPECT_TRUE(mState->submits[0].waitSemaphores.empty());
    EXPECT_TRUE(mState->submits[0].signalSemaphores.empty());

    // Two consecutive present flushes with acquireFinishedSignal() consumed between them.
    for (int i = 0; i < 2; ++i) {
        (void) mCommands->get();
        EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true));
        auto sem = mCommands->acquireFinishedSignal();
        ASSERT_TRUE(bool(sem));
        // Simulate vkQueuePresentKHR consuming the binary semaphore before recycling.
        mState->signaledSemaphores.erase(FakeVulkanState::semKey(sem->getVkSemaphore()));
        mCommands->gc();
        mResourceManager->gc();
    }
    ASSERT_EQ(mState->submits.size(), 3u);
    for (size_t i = 1; i < 3; ++i) {
        EXPECT_TRUE(mState->submits[i].waitSemaphores.empty()) << i;
        EXPECT_EQ(mState->submits[i].signalSemaphores.size(), 1u) << i;
    }
    EXPECT_EQ(mState->doubleSignalCount, 0u);
}

TEST_F(VulkanCommandsUnitTest, FirstProtectedPoolWaitsForInFlightRegularWork) {
    (void) mCommands->get();
    EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/false));
    uint32_t const waitsBefore = mState->waitForFencesCount;

    // First-ever getProtected() waits once on the already-submitted regular pool because the
    // earlier regular submit did not signal a semaphore while mProtectedPool was absent.
    (void) mCommands->getProtected();
    EXPECT_GT(mState->waitForFencesCount, waitsBefore);
    EXPECT_TRUE(mCommands->flush(false));
}

TEST_F(VulkanCommandsUnitTest, ProtectedPoolSemaphoreRoutingAndSameQueueDrain) {
    VkSemaphore const acqProt = makeFakeHandle<VkSemaphore>(0x9001);
    VkSemaphore const acqReg = makeFakeHandle<VkSemaphore>(0x9002);

    // Lazily initialize the protected pool once. flush(false) never populates the present signal.
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(false));
    EXPECT_FALSE(bool(mCommands->acquireFinishedSignal()));
    ASSERT_EQ(mState->submits.size(), 1u);
    VkSemaphore const initProtChain = mState->submits[0].signalSemaphores[0];
    mState->submits.clear();

    // Inject a protected acquire semaphore; an unprotected-only flush must NOT steal it, and must
    // still wait on the previous protected pool's chaining semaphore at cross-queue stages.
    mCommands->injectDependency(acqProt, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, /*isProtected=*/true);
    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 1u);
    EXPECT_EQ(mState->submits[0].queue, mQueue);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[0].waitSemaphores[0], initProtChain);
    EXPECT_EQ(mState->submits[0].waitStages[0], kCrossQueueStages);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
    VkSemaphore const regSem = mState->submits[0].signalSemaphores[0];

    // Protected present flush consumes acqProt, waits on regSem at cross-queue stages, and signals
    // distinct chain and present semaphores.
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/true));
    ASSERT_EQ(mState->submits.size(), 2u);
    auto const& protSub = mState->submits[1];
    EXPECT_EQ(protSub.queue, mProtectedQueue);
    EXPECT_TRUE(protSub.isProtected);
    ASSERT_EQ(protSub.waitSemaphores.size(), 2u);
    EXPECT_EQ(protSub.waitSemaphores[0], acqProt);
    EXPECT_EQ(protSub.waitSemaphores[1], regSem);
    EXPECT_EQ(protSub.waitStages[1], kCrossQueueStages);
    ASSERT_EQ(protSub.signalSemaphores.size(), 2u);
    EXPECT_NE(protSub.signalSemaphores[0], protSub.signalSemaphores[1]);
    auto protPres = mCommands->acquireFinishedSignal();
    ASSERT_TRUE(bool(protPres));
    EXPECT_EQ(protPres->getVkSemaphore(), protSub.signalSemaphores[1]);

    // Same-queue unconsumed mLastSubmit drains at BOTTOM_OF_PIPE_BIT when protected pool exists.
    mState->submits.clear();
    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
    VkSemaphore const unconsumedReg = mState->submits[0].signalSemaphores[0];

    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 2u);
    ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[1].waitSemaphores[0], unconsumedReg);
    EXPECT_EQ(mState->submits[1].waitStages[0], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);

    // Unprotected acquire semaphore must NOT be stolen by a protected-only flush.
    mState->submits.clear();
    mCommands->injectDependency(acqReg, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, false);
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 1u); // Only cross-queue mLastSubmit.
    EXPECT_NE(mState->submits[0].waitSemaphores[0], acqReg);
    EXPECT_EQ(mState->submits[0].waitStages[0], kCrossQueueStages);

    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 2u);
    ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 2u);
    EXPECT_EQ(mState->submits[1].waitSemaphores[0], acqReg);
    EXPECT_EQ(mState->submits[1].waitStages[1], kCrossQueueStages);
    VkSemaphore const prevRegChain = mState->submits[1].signalSemaphores[0];

    // Both pools recording in the same flush with a protected acquire semaphore.
    mState->submits.clear();
    mCommands->injectDependency(acqProt, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, true);
    (void) mCommands->get();
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/true));
    ASSERT_EQ(mState->submits.size(), 2u);
    EXPECT_EQ(mState->submits[0].queue, mQueue);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[0].waitSemaphores[0], prevRegChain);
    EXPECT_EQ(mState->submits[0].waitStages[0], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[1].queue, mProtectedQueue);
    ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 2u);
    EXPECT_EQ(mState->submits[1].waitSemaphores[0], acqProt);
    EXPECT_EQ(mState->submits[1].waitSemaphores[1], mState->submits[0].signalSemaphores[0]);
    EXPECT_EQ(mState->submits[1].waitStages[1], kCrossQueueStages);
    ASSERT_EQ(mState->submits[1].signalSemaphores.size(), 2u);
    auto finalPres = mCommands->acquireFinishedSignal();
    ASSERT_TRUE(bool(finalPres));
    EXPECT_EQ(finalPres->getVkSemaphore(), mState->submits[1].signalSemaphores[1]);
    EXPECT_EQ(mState->doubleSignalCount, 0u);
}

TEST_F(VulkanCommandsUnitTest, ProtectedPoolPostPresentCrossQueueSync) {
    // Initialize protected pool once.
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(false));
    mState->submits.clear();

    // (a) Regular present flush signals 2 distinct semaphores; acquireFinishedSignal() consumes
    // only the present semaphore, so a subsequent protected-only flush still waits on the chain
    // semaphore at cross-queue stages.
    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 2u);
    VkSemaphore const regChain = mState->submits[0].signalSemaphores[0];
    VkSemaphore const regPres = mState->submits[0].signalSemaphores[1];
    EXPECT_NE(regChain, regPres);
    auto presA = mCommands->acquireFinishedSignal();
    ASSERT_TRUE(bool(presA));
    EXPECT_EQ(presA->getVkSemaphore(), regPres);
    mState->signaledSemaphores.erase(FakeVulkanState::semKey(regPres));

    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 2u);
    ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[1].waitSemaphores[0], regChain);
    EXPECT_EQ(mState->submits[1].waitStages[0], kCrossQueueStages);

    // (b) Protected present flush -> acquireFinishedSignal() -> subsequent regular-only flush
    // waits on the protected chain semaphore at cross-queue stages.
    mState->submits.clear();
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/true));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 2u);
    VkSemaphore const protChain = mState->submits[0].signalSemaphores[0];
    VkSemaphore const protPres = mState->submits[0].signalSemaphores[1];
    auto presB = mCommands->acquireFinishedSignal();
    ASSERT_TRUE(bool(presB));
    EXPECT_EQ(presB->getVkSemaphore(), protPres);
    mState->signaledSemaphores.erase(FakeVulkanState::semKey(protPres));

    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 2u);
    ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[1].waitSemaphores[0], protChain);
    EXPECT_EQ(mState->submits[1].waitStages[0], kCrossQueueStages);

    // (c) Regular present flush -> acquireFinishedSignal() -> subsequent regular-only flush drains
    // the regular chain semaphore at BOTTOM_OF_PIPE_BIT.
    mState->submits.clear();
    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 2u);
    VkSemaphore const regChain2 = mState->submits[0].signalSemaphores[0];
    auto presC = mCommands->acquireFinishedSignal();
    ASSERT_TRUE(bool(presC));
    mState->signaledSemaphores.erase(FakeVulkanState::semKey(presC->getVkSemaphore()));

    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 2u);
    ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[1].waitSemaphores[0], regChain2);
    EXPECT_EQ(mState->submits[1].waitStages[0], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    EXPECT_EQ(mState->doubleSignalCount, 0u);
}

TEST_F(VulkanCommandsUnitTest, CmdFenceConcurrentWaitWakesOnSubmitAndFail) {
    // Success path: worker waits while fence is VK_INCOMPLETE, wakes once submit() runs.
    auto fence1 = mCommands->get().getFenceStatus();
    std::atomic<FenceStatus> status1{ FenceStatus::TIMEOUT_EXPIRED };
    std::thread waiter1([&] {
        status1.store(fence1->wait(mDevice, UINT64_MAX, std::chrono::steady_clock::time_point::max()),
                std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT_TRUE(mCommands->flush(false));
    waiter1.join();
    EXPECT_EQ(status1.load(std::memory_order_acquire), FenceStatus::CONDITION_SATISFIED);

    // Failure path: worker waits while VK_INCOMPLETE, wakes with ERROR when fail() is called.
    auto fence2 = std::make_shared<VulkanCmdFence>(VK_NULL_HANDLE);
    std::atomic<FenceStatus> status2{ FenceStatus::TIMEOUT_EXPIRED };
    std::thread waiter2([&] {
        status2.store(fence2->wait(mDevice, UINT64_MAX, std::chrono::steady_clock::time_point::max()),
                std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    fence2->fail(VK_ERROR_DEVICE_LOST);
    waiter2.join();
    EXPECT_EQ(status2.load(std::memory_order_acquire), FenceStatus::ERROR);

    // waitForCompletion() ignores cancel() and wakes with ERROR only when fail() runs.
    auto fence3 = std::make_shared<VulkanCmdFence>(VK_NULL_HANDLE);
    std::promise<FenceStatus> status3Promise;
    auto status3Future = status3Promise.get_future();
    std::thread waiter3([&] {
        status3Promise.set_value(fence3->waitForCompletion(mDevice));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    fence3->cancel();
    EXPECT_EQ(status3Future.wait_for(std::chrono::milliseconds(20)), std::future_status::timeout);
    fence3->fail(VK_ERROR_DEVICE_LOST);
    waiter3.join();
    EXPECT_EQ(status3Future.get(), FenceStatus::ERROR);
}

#ifdef NDEBUG
TEST_F(VulkanCommandsUnitTest, SubmitFailureWakesWaiterPreservesDependencyAndReleasesAge) {
    VkSemaphore const acqSem = makeFakeHandle<VkSemaphore>(0x9100);
    mCommands->injectDependency(acqSem, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, false);

    mState->nextSubmitResult = VK_ERROR_DEVICE_LOST;
    auto failedFence = mCommands->get().getFenceStatus();
    std::atomic<FenceStatus> waitStatus{ FenceStatus::TIMEOUT_EXPIRED };
    std::thread waiter([&] {
        waitStatus.store(
                failedFence->wait(mDevice, UINT64_MAX, std::chrono::steady_clock::time_point::max()),
                std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    EXPECT_FALSE(mCommands->flush(true));
    EXPECT_FALSE(mCommands->isRecording());
    waiter.join();
    EXPECT_EQ(waitStatus.load(std::memory_order_acquire), FenceStatus::ERROR);

    // Repeated failures must release their CommandBufferAgeCounter slots past MAX_ACTIVE.
    for (int i = 0; i < 120; ++i) {
        (void) mCommands->get();
        EXPECT_FALSE(mCommands->flush(false));
    }

    // Once submissions succeed again, the preserved acquire semaphore is still consumed.
    mState->nextSubmitResult = VK_SUCCESS;
    (void) mCommands->get();
    EXPECT_TRUE(mCommands->flush(true));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[0].waitSemaphores[0], acqSem);
    ASSERT_TRUE(bool(mCommands->acquireFinishedSignal()));
}

TEST_F(VulkanCommandsUnitTest, PartialSubmitFailureInTwoPoolFlush) {
    auto resetCommands = [&] {
        mCommands->terminate();
        mCommands = std::make_unique<VulkanCommands>(mDevice, mQueue, 0, mProtectedQueue, 1,
                mContext, mSemaphoreManager.get());
        mState->nextSubmitResult = VK_SUCCESS;
        mState->failQueue = VK_NULL_HANDLE;
        mState->signaledSemaphores.clear();
        (void) mCommands->getProtected();
        ASSERT_TRUE(mCommands->flush(false));
        mState->submits.clear();
    };

    VkSemaphore const acqProt = makeFakeHandle<VkSemaphore>(0x9201);
    VkSemaphore const acqReg = makeFakeHandle<VkSemaphore>(0x9202);

    // 1. presentIsProtected=true, regular OK + protected FAIL.
    resetCommands();
    mCommands->injectDependency(acqProt, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, true);
    mState->nextSubmitResult = VK_ERROR_DEVICE_LOST;
    mState->failQueue = mProtectedQueue;
    (void) mCommands->get();
    (void) mCommands->getProtected();
    EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/true));
    ASSERT_EQ(mState->submits.size(), 1u);
    EXPECT_EQ(mState->submits[0].queue, mQueue);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
    VkSemaphore const regChain1 = mState->submits[0].signalSemaphores[0];
    EXPECT_FALSE(bool(mCommands->acquireFinishedSignal()));

    mState->nextSubmitResult = VK_SUCCESS;
    mState->failQueue = VK_NULL_HANDLE;
    mState->submits.clear();
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 2u);
    EXPECT_EQ(mState->submits[0].waitSemaphores[0], acqProt);
    EXPECT_EQ(mState->submits[0].waitSemaphores[1], regChain1);
    EXPECT_EQ(mState->submits[0].waitStages[1], kCrossQueueStages);

    // Verify VulkanSwapChain::present() skips presenting when the protected submit fails.
    {
        resetCommands();
        VkPhysicalDeviceLimits const limits{};
        VulkanStagePool stagePool(VK_NULL_HANDLE, mResourceManager.get(), mCommands.get(),
                VK_NULL_HANDLE, &limits);
        Driver* rawDriver = NoopDriver::create();
        int fakeWindow = 0;
        FakeVulkanPlatform platform;
        platform.protectedSwapChain = true;
        platform.swapImage = makeFakeHandle<VkImage>(0x7201);
        platform.acquireSemaphore = acqProt;

        auto sc = fvkmemory::resource_ptr<VulkanSwapChain>::construct(mResourceManager.get(),
                &platform, mContext, mResourceManager.get(), VK_NULL_HANDLE, mCommands.get(),
                stagePool, &fakeWindow, 0);
        ASSERT_TRUE(sc->acquire().first);
        (void) mCommands->get();
        mState->nextSubmitResult = VK_ERROR_DEVICE_LOST;
        mState->failQueue = mProtectedQueue;
        sc->present(static_cast<DriverBase&>(*rawDriver));
        EXPECT_TRUE(platform.presentedSemaphores.empty());
        mState->nextSubmitResult = VK_SUCCESS;
        mState->failQueue = VK_NULL_HANDLE;
        sc = {};
        mResourceManager->drain();
        stagePool.terminate();
        delete rawDriver;
    }

    // 2. presentIsProtected=false, regular FAIL + protected OK.
    resetCommands();
    mCommands->injectDependency(acqReg, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, false);
    mState->nextSubmitResult = VK_ERROR_DEVICE_LOST;
    mState->failQueue = mQueue;
    (void) mCommands->get();
    (void) mCommands->getProtected();
    EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/false));
    ASSERT_EQ(mState->submits.size(), 1u);
    EXPECT_EQ(mState->submits[0].queue, mProtectedQueue);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
    VkSemaphore const protChain2 = mState->submits[0].signalSemaphores[0];
    EXPECT_FALSE(bool(mCommands->acquireFinishedSignal()));

    mState->nextSubmitResult = VK_SUCCESS;
    mState->failQueue = VK_NULL_HANDLE;
    mState->submits.clear();
    (void) mCommands->get();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 2u);
    EXPECT_EQ(mState->submits[0].waitSemaphores[0], acqReg);
    EXPECT_EQ(mState->submits[0].waitSemaphores[1], protChain2);

    // 3. presentIsProtected=true, regular FAIL + protected OK: protected submit must NOT signal an
    //    unconsumed present semaphore when the earlier regular pool failed.
    resetCommands();
    mCommands->injectDependency(acqProt, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, true);
    mState->nextSubmitResult = VK_ERROR_DEVICE_LOST;
    mState->failQueue = mQueue;
    (void) mCommands->get();
    (void) mCommands->getProtected();
    EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/true));
    ASSERT_EQ(mState->submits.size(), 1u);
    EXPECT_EQ(mState->submits[0].queue, mProtectedQueue);
    EXPECT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
    EXPECT_FALSE(bool(mCommands->acquireFinishedSignal()));

    // 4. presentIsProtected=false, regular OK + protected FAIL: regular present semaphore is valid.
    resetCommands();
    mCommands->injectDependency(acqReg, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, false);
    mState->nextSubmitResult = VK_ERROR_DEVICE_LOST;
    mState->failQueue = mProtectedQueue;
    (void) mCommands->get();
    (void) mCommands->getProtected();
    EXPECT_TRUE(mCommands->flush(/*needPresentSemaphore=*/true, /*presentIsProtected=*/false));
    ASSERT_EQ(mState->submits.size(), 1u);
    EXPECT_EQ(mState->submits[0].queue, mQueue);
    ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 2u);
    VkSemaphore const regChain4 = mState->submits[0].signalSemaphores[0];
    VkSemaphore const regPres4 = mState->submits[0].signalSemaphores[1];
    auto pres4 = mCommands->acquireFinishedSignal();
    ASSERT_TRUE(bool(pres4));
    EXPECT_EQ(pres4->getVkSemaphore(), regPres4);

    mState->nextSubmitResult = VK_SUCCESS;
    mState->failQueue = VK_NULL_HANDLE;
    mState->submits.clear();
    (void) mCommands->getProtected();
    ASSERT_TRUE(mCommands->flush(false));
    ASSERT_EQ(mState->submits.size(), 1u);
    ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 1u);
    EXPECT_EQ(mState->submits[0].waitSemaphores[0], regChain4);
    EXPECT_EQ(mState->submits[0].waitStages[0], kCrossQueueStages);
    EXPECT_EQ(mState->doubleSignalCount, 0u);
}
#endif // NDEBUG

TEST_F(VulkanCommandsUnitTest, SwapChainProtectedPresentAndNoTransitionEmptyFrame) {
    VkPhysicalDeviceLimits const limits{};
    VulkanStagePool stagePool(VK_NULL_HANDLE, mResourceManager.get(), mCommands.get(),
            VK_NULL_HANDLE, &limits);
    Driver* rawDriver = NoopDriver::create();
    auto& driverBase = static_cast<DriverBase&>(*rawDriver);
    int fakeWindow = 0;

    // 1. Protected swapchain: PRESENT transition is recorded on the protected command buffer, and
    //    imageReadySemaphore is waited on by the protected queue even when mPool is recording.
    {
        FakeVulkanPlatform platform;
        platform.protectedSwapChain = true;
        platform.swapImage = makeFakeHandle<VkImage>(0x7001);
        platform.acquireSemaphore = makeFakeHandle<VkSemaphore>(0x7101);

        auto sc = fvkmemory::resource_ptr<VulkanSwapChain>::construct(mResourceManager.get(),
                &platform, mContext, mResourceManager.get(), VK_NULL_HANDLE, mCommands.get(),
                stagePool, &fakeWindow, 0);

        auto const [acquired, changed] = sc->acquire();
        ASSERT_TRUE(acquired);
        EXPECT_FALSE(changed);

        // Start recording on the regular pool (e.g. offscreen uploads).
        (void) mCommands->get();
        mState->submits.clear();
        mState->barriers.clear();

        sc->present(driverBase);

        ASSERT_EQ(mState->submits.size(), 2u);
        EXPECT_EQ(mState->submits[0].queue, mQueue);
        EXPECT_TRUE(mState->submits[0].waitSemaphores.empty());
        EXPECT_EQ(mState->submits[1].queue, mProtectedQueue);
        ASSERT_EQ(mState->submits[1].waitSemaphores.size(), 2u);
        EXPECT_EQ(mState->submits[1].waitSemaphores[0], platform.acquireSemaphore);
        ASSERT_EQ(mState->submits[1].signalSemaphores.size(), 2u);
        EXPECT_NE(mState->submits[1].signalSemaphores[0], mState->submits[1].signalSemaphores[1]);
        ASSERT_EQ(platform.presentedSemaphores.size(), 1u);
        EXPECT_EQ(platform.presentedSemaphores[0], mState->submits[1].signalSemaphores[1]);

        ASSERT_EQ(mState->barriers.size(), 1u);
        EXPECT_EQ(mState->barriers[0].newLayout, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        EXPECT_EQ(mState->barriers[0].cmdBuffer, mState->submits[1].cmdBuffers[0]);

        sc = {};
        mResourceManager->drain();
    }

    // 2. transitionSwapChainImageLayoutForPresent = false on empty frame AND after mid-frame flush.
    {
        // Recreate VulkanCommands so mProtectedPool is absent (common single-queue path).
        mCommands->terminate();
        mCommands = std::make_unique<VulkanCommands>(mDevice, mQueue, 0, VK_NULL_HANDLE, 0,
                mContext, mSemaphoreManager.get());

        FakeVulkanPlatform platform;
        platform.customization.transitionSwapChainImageLayoutForPresent = false;
        platform.protectedSwapChain = false;
        platform.swapImage = makeFakeHandle<VkImage>(0x7002);
        platform.acquireSemaphore = makeFakeHandle<VkSemaphore>(0x7102);

        auto sc = fvkmemory::resource_ptr<VulkanSwapChain>::construct(mResourceManager.get(),
                &platform, mContext, mResourceManager.get(), VK_NULL_HANDLE, mCommands.get(),
                stagePool, &fakeWindow, 0);

        // Empty frame: nothing recorded before present().
        mState->submits.clear();
        ASSERT_TRUE(sc->acquire().first);
        sc->present(driverBase);
        ASSERT_EQ(mState->submits.size(), 1u);
        ASSERT_EQ(mState->submits[0].waitSemaphores.size(), 1u);
        EXPECT_EQ(mState->submits[0].waitSemaphores[0], platform.acquireSemaphore);
        ASSERT_EQ(mState->submits[0].signalSemaphores.size(), 1u);
        ASSERT_EQ(platform.presentedSemaphores.size(), 1u);
        EXPECT_EQ(platform.presentedSemaphores[0], mState->submits[0].signalSemaphores[0]);

        // Mid-frame flush(false) consumes acquireSemaphore and does not signal; present() still
        // submits to produce a finishedDrawing semaphore.
        mState->submits.clear();
        platform.presentedSemaphores.clear();
        ASSERT_TRUE(sc->acquire().first);
        (void) mCommands->get();
        EXPECT_TRUE(mCommands->flush(false));
        ASSERT_EQ(mState->submits.size(), 1u);
        EXPECT_EQ(mState->submits[0].waitSemaphores.size(), 1u);
        EXPECT_TRUE(mState->submits[0].signalSemaphores.empty());

        sc->present(driverBase);
        ASSERT_EQ(mState->submits.size(), 2u);
        EXPECT_TRUE(mState->submits[1].waitSemaphores.empty());
        ASSERT_EQ(mState->submits[1].signalSemaphores.size(), 1u);
        ASSERT_EQ(platform.presentedSemaphores.size(), 1u);
        EXPECT_EQ(platform.presentedSemaphores[0], mState->submits[1].signalSemaphores[0]);

        sc = {};
        mResourceManager->drain();
    }

    stagePool.terminate();
    delete rawDriver;
}

struct ReadPixelsBarrierProbe {
    inline static std::mutex sMutex;
    inline static PFN_vkCmdPipelineBarrier sOrig = nullptr;
    inline static std::vector<RecordedImageBarrier> sBarriers;
    inline static std::vector<RecordedBufferBarrier> sBufferBarriers;

    static void clear() {
        std::lock_guard const lock(sMutex);
        sBarriers.clear();
        sBufferBarriers.clear();
    }

    static VKAPI_ATTR void VKAPI_CALL hook(VkCommandBuffer cb, VkPipelineStageFlags src,
            VkPipelineStageFlags dst, VkDependencyFlags flags, uint32_t mbc,
            VkMemoryBarrier const* mb, uint32_t bbc, VkBufferMemoryBarrier const* bb,
            uint32_t ibc, VkImageMemoryBarrier const* ib) {
        PFN_vkCmdPipelineBarrier orig = nullptr;
        {
            std::lock_guard const lock(sMutex);
            orig = sOrig;
            for (uint32_t i = 0; i < bbc; ++i) {
                sBufferBarriers.push_back({
                    .cmdBuffer = cb,
                    .srcStage = src,
                    .dstStage = dst,
                    .buffer = bb[i].buffer,
                    .srcAccess = bb[i].srcAccessMask,
                    .dstAccess = bb[i].dstAccessMask,
                });
            }
            if (ibc == 0) {
                sBarriers.push_back({
                    .cmdBuffer = cb,
                    .srcStage = src,
                    .dstStage = dst,
                    .memoryBarrierCount = mbc,
                    .bufferBarrierCount = bbc,
                    .imageBarrierCount = 0,
                });
            } else {
                for (uint32_t i = 0; i < ibc; ++i) {
                    sBarriers.push_back({
                        .cmdBuffer = cb,
                        .srcStage = src,
                        .dstStage = dst,
                        .memoryBarrierCount = mbc,
                        .bufferBarrierCount = bbc,
                        .imageBarrierCount = ibc,
                        .image = ib[i].image,
                        .oldLayout = ib[i].oldLayout,
                        .newLayout = ib[i].newLayout,
                        .srcAccess = ib[i].srcAccessMask,
                        .dstAccess = ib[i].dstAccessMask,
                        .range = ib[i].subresourceRange,
                    });
                }
            }
        }
        orig(cb, src, dst, flags, mbc, mb, bbc, bb, ibc, ib);
    }
};

class ImmediateCallbackHandler final : public CallbackHandler {
public:
    void post(void* user, Callback callback) override { callback(user); }
};

TEST_F(BackendTest, VulkanReadPixelsTransferSrcAndUndefinedRestore) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific readPixels barrier verification");
    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    constexpr uint32_t kSize = 8;
    constexpr size_t kBytes = size_t(kSize) * kSize * 4;

    Handle<HwTexture> const texHandle = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    flushAndWait();

    auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(
            &VulkanCommandsTestPeer::getResourceManager(vkDriver), texHandle);
    VkImageSubresourceRange const range{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    using Probe = ReadPixelsBarrierProbe;

    // Case 1: Texture tracked as UNDEFINED (e.g. a newly acquired swapchain image or after a
    // failed submit) restores to getDefaultLayout() (never UNDEFINED).
    tex->setLayout(range, VulkanLayout::UNDEFINED);
    ASSERT_EQ(tex->getLayout(0, 0), VulkanLayout::UNDEFINED);
    std::vector<uint8_t> buf1(kBytes);
    std::atomic<bool> done1{ false };
    Probe::sBarriers.clear();
    Probe::sOrig = bluevk::vkCmdPipelineBarrier;
    bluevk::vkCmdPipelineBarrier = &Probe::hook;

    api.readTexture(texHandle, 0, 0, 0, 0, kSize, kSize,
            PixelBufferDescriptor(buf1.data(), buf1.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* u) {
                        static_cast<std::atomic<bool>*>(u)->store(true, std::memory_order_release);
                    },
                    &done1));
    executeCommands();
    bluevk::vkCmdPipelineBarrier = Probe::sOrig;

    // Delay submission slightly so TaskHandler waits while the command buffer is VK_INCOMPLETE.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    flushAndWait();
    EXPECT_TRUE(done1.load(std::memory_order_acquire));
    ASSERT_GE(Probe::sBarriers.size(), 2u);
    auto const& post1 = Probe::sBarriers.back();
    EXPECT_EQ(post1.bufferBarrierCount, 1u);
    EXPECT_EQ(post1.imageBarrierCount, 1u);
    EXPECT_EQ(post1.newLayout, fvkutils::getVkLayout(tex->getDefaultLayout()));
    EXPECT_NE(post1.newLayout, VK_IMAGE_LAYOUT_UNDEFINED);

    // Case 2: Texture already in TRANSFER_SRC uses narrowed barrier (no ALL_COMMANDS_BIT) and
    // omits the redundant image barrier post-copy.
    {
        VulkanCommandBuffer& cb = VulkanCommandsTestPeer::getCommands(vkDriver).get();
        tex->transitionLayout(&cb, range, VulkanLayout::TRANSFER_SRC);
        VulkanCommandsTestPeer::getCommands(vkDriver).flush(false);
        VulkanCommandsTestPeer::getCommands(vkDriver).wait();
    }
    std::vector<uint8_t> buf2(kBytes);
    std::atomic<bool> done2{ false };
    Probe::sBarriers.clear();
    Probe::sOrig = bluevk::vkCmdPipelineBarrier;
    bluevk::vkCmdPipelineBarrier = &Probe::hook;

    api.readTexture(texHandle, 0, 0, 0, 0, kSize, kSize,
            PixelBufferDescriptor(buf2.data(), buf2.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* u) {
                        static_cast<std::atomic<bool>*>(u)->store(true, std::memory_order_release);
                    },
                    &done2));
    executeCommands();
    bluevk::vkCmdPipelineBarrier = Probe::sOrig;
    flushAndWait();
    EXPECT_TRUE(done2.load(std::memory_order_acquire));
    ASSERT_EQ(Probe::sBarriers.size(), 2u);
    EXPECT_EQ(Probe::sBarriers[0].srcStage & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u);
    EXPECT_EQ(Probe::sBarriers[0].srcStage,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    EXPECT_EQ(Probe::sBarriers[0].dstStage, VK_PIPELINE_STAGE_TRANSFER_BIT);
    EXPECT_EQ(Probe::sBarriers[0].memoryBarrierCount, 0u);
    EXPECT_EQ(Probe::sBarriers[0].imageBarrierCount, 1u);
    EXPECT_EQ(Probe::sBarriers[0].oldLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    EXPECT_EQ(Probe::sBarriers[0].newLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    EXPECT_EQ(Probe::sBarriers[1].bufferBarrierCount, 1u);
    EXPECT_EQ(Probe::sBarriers[1].imageBarrierCount, 0u);
    EXPECT_EQ(Probe::sBarriers[1].dstStage, VK_PIPELINE_STAGE_HOST_BIT);
}

TEST_F(BackendTest, VulkanReadPixelsSurvivesFenceCancel) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific readPixels fence-cancel verification");
    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    constexpr uint32_t kSize = 8;
    constexpr size_t kBytes = size_t(kSize) * kSize * 4;

    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    Handle<HwTexture> const texHandle = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    Handle<HwRenderTarget> const rtHandle = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR, kSize, kSize, 1, 0, {{ texHandle }}, {}, {}));

    RenderPassParams params = getClearColorDepthRenderPass({ 0.0, 1.0, 0.0, 1.0 });
    params.flags.clear = TargetBufferFlags::COLOR;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport = { 0, 0, kSize, kSize };

    ImmediateCallbackHandler handler;
    std::vector<uint8_t> pixels(kBytes, 0);
    std::promise<void> completedPromise;
    auto completedFuture = completedPromise.get_future();

    api.beginFrame(0, 0, 0);
    api.beginRenderPass(rtHandle, params);
    api.endRenderPass();
    api.readPixels(rtHandle, 0, 0, kSize, kSize,
            PixelBufferDescriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE, &handler,
                    [](void*, size_t, void* user) {
                        static_cast<std::promise<void>*>(user)->set_value();
                    },
                    &completedPromise));
    auto const fence = api.createFence();
    executeCommands();

    // Command buffer is still recording (VK_INCOMPLETE). Cancelling the DriverApi fence that
    // shares VulkanCmdFence must report ERROR on the fence without aborting or retiring the
    // readback early.
    api.fenceCancel(fence);
    EXPECT_EQ(api.getFenceStatus(fence), FenceStatus::ERROR);
    EXPECT_TRUE(VulkanCommandsTestPeer::getCommands(vkDriver).isRecording());
    EXPECT_EQ(completedFuture.wait_for(std::chrono::milliseconds(100)),
            std::future_status::timeout);

    api.commit(swapChain);
    api.endFrame(0);
    api.destroyFence(fence);
    flushAndWait();

    EXPECT_EQ(completedFuture.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    for (size_t i = 0; i < kBytes; i += 4) {
        ASSERT_EQ(pixels[i + 0], 0u) << "pixel " << (i / 4);
        ASSERT_EQ(pixels[i + 1], 255u) << "pixel " << (i / 4);
        ASSERT_EQ(pixels[i + 2], 0u) << "pixel " << (i / 4);
        ASSERT_EQ(pixels[i + 3], 255u) << "pixel " << (i / 4);
    }
}

TEST_F(BackendTest, VulkanBufferProxyCrossSubmitWarBarrier) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific buffer WAR barrier verification");
    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto& commands = VulkanCommandsTestPeer::getCommands(vkDriver);
    auto& rm = VulkanCommandsTestPeer::getResourceManager(vkDriver);
    using Probe = ReadPixelsBarrierProbe;

    uint32_t const data[4] = { 1, 2, 3, 4 };
    auto hasPreCopyWar = [](VkBuffer buf, VkPipelineStageFlags expectedSrcStage,
                                 VkAccessFlags expectedSrcAccess) {
        std::lock_guard const lock(Probe::sMutex);
        for (auto const& b : Probe::sBufferBarriers) {
            if (b.buffer == buf && (b.dstStage & VK_PIPELINE_STAGE_TRANSFER_BIT) != 0 &&
                    (b.srcStage & expectedSrcStage) == expectedSrcStage &&
                    (b.srcAccess & expectedSrcAccess) == expectedSrcAccess) {
                return true;
            }
        }
        return false;
    };
    auto hasAnyPreCopyBarrier = [](VkBuffer buf) {
        std::lock_guard const lock(Probe::sMutex);
        for (auto const& b : Probe::sBufferBarriers) {
            if (b.buffer == buf && b.dstStage == VK_PIPELINE_STAGE_TRANSFER_BIT) {
                return true;
            }
        }
        return false;
    };
    auto hasPostCopyBarrier = [](VkBuffer buf, VkPipelineStageFlags expectedDstStage,
                                      VkAccessFlags expectedDstAccess) {
        std::lock_guard const lock(Probe::sMutex);
        for (auto const& b : Probe::sBufferBarriers) {
            if (b.buffer == buf && b.srcStage == VK_PIPELINE_STAGE_TRANSFER_BIT &&
                    (b.dstStage & expectedDstStage) == expectedDstStage &&
                    (b.dstAccess & expectedDstAccess) == expectedDstAccess) {
                return true;
            }
        }
        return false;
    };

    struct Case {
        BufferObjectBinding binding;
        VkPipelineStageFlags srcStage;
        VkAccessFlags srcAccess;
        VkPipelineStageFlags postDstStage;
        VkAccessFlags postDstAccess;
        char const* name;
    };
    Case const cases[] = {
        {
            BufferObjectBinding::UNIFORM,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_UNIFORM_READ_BIT,
            "UNIFORM",
        },
        {
            BufferObjectBinding::VERTEX,
            VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
            VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT,
            VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
            VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT,
            "VERTEX",
        },
        {
            BufferObjectBinding::SHADER_STORAGE,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            "SHADER_STORAGE",
        },
    };

    for (auto const& c : cases) {
        SCOPED_TRACE(c.name);
        auto const handle = addCleanup(api.createBufferObject(64, c.binding, BufferUsage::STATIC));
        flushAndWait();
        auto bo = fvkmemory::resource_ptr<VulkanBufferObject>::cast(&rm, handle);
        auto& cb = commands.get();
        bo->referencedBy(cb, commands.getAgeCounter());
        uint64_t const firstAge = cb.age();
        ASSERT_TRUE(commands.flush(false));

        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        VulkanCommandBuffer* next = bo->loadFromCpu(commands, data, 0, sizeof(data));
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        ASSERT_NE(next, nullptr);
        EXPECT_NE(next->age(), firstAge);
        EXPECT_TRUE(hasPreCopyWar(bo->getVkBuffer(), c.srcStage, c.srcAccess));
        EXPECT_TRUE(hasPostCopyBarrier(bo->getVkBuffer(), c.postDstStage, c.postDstAccess));

        // After completing and reclaiming in-flight ages, no pre-copy WAR barrier is emitted.
        ASSERT_TRUE(commands.flush(false));
        commands.wait();
        commands.gc();
        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        (void) bo->loadFromCpu(commands, data, 0, sizeof(data));
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        EXPECT_FALSE(hasAnyPreCopyBarrier(bo->getVkBuffer()));
        (void) commands.flush(false);
        flushAndWait();
    }

    // INDEX buffer.
    {
        SCOPED_TRACE("INDEX");
        auto const handle = addCleanup(api.createIndexBuffer(
                ElementType::UINT, 16, BufferUsage::STATIC));
        flushAndWait();
        auto ib = fvkmemory::resource_ptr<VulkanIndexBuffer>::cast(&rm, handle);
        auto& cb = commands.get();
        ib->referencedBy(cb, commands.getAgeCounter());
        ASSERT_TRUE(commands.flush(false));

        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        VulkanCommandBuffer* next = ib->loadFromCpu(commands, data, 0, sizeof(data));
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        ASSERT_NE(next, nullptr);
        EXPECT_TRUE(hasPreCopyWar(ib->getVkBuffer(), VK_PIPELINE_STAGE_VERTEX_INPUT_BIT,
                VK_ACCESS_INDEX_READ_BIT));

        ASSERT_TRUE(commands.flush(false));
        commands.wait();
        commands.gc();
        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        (void) ib->loadFromCpu(commands, data, 0, sizeof(data));
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        EXPECT_FALSE(hasAnyPreCopyBarrier(ib->getVkBuffer()));
        (void) commands.flush(false);
        flushAndWait();
    }
}

TEST_F(BackendTest, VulkanRenderTargetSameLayoutAttachmentBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific attachment barrier verification");
    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto& commands = VulkanCommandsTestPeer::getCommands(vkDriver);
    auto& rm = VulkanCommandsTestPeer::getResourceManager(vkDriver);
    using Probe = ReadPixelsBarrierProbe;
    constexpr uint32_t kSize = 16;

    auto findSameLayout = [](VkImage img, VkImageLayout layout, VkPipelineStageFlags stage,
                                  uint32_t baseLayer = 0, uint32_t minLayerCount = 1) {
        std::lock_guard const lock(Probe::sMutex);
        for (auto const& b : Probe::sBarriers) {
            if (b.imageBarrierCount > 0 && b.image == img && b.oldLayout == layout &&
                    b.newLayout == layout && (b.srcStage & stage) == stage &&
                    (b.dstStage & stage) == stage &&
                    b.range.baseArrayLayer <= baseLayer &&
                    b.range.baseArrayLayer + b.range.layerCount >= baseLayer + minLayerCount) {
                return true;
            }
        }
        return false;
    };

    // (a) Headless swapchain + defaultRt across 2 frames.
    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
    Handle<HwRenderTarget> const defaultRt = addCleanup(api.createDefaultRenderTarget());
    api.makeCurrent(swapChain, swapChain);

    RenderPassParams passParams = getClearColorDepthRenderPass({ 0.2, 0.3, 0.4, 1.0 }, 1.0);
    passParams.flags.clear = TargetBufferFlags::COLOR | TargetBufferFlags::DEPTH;
    passParams.flags.discardStart = TargetBufferFlags::ALL;
    passParams.flags.discardEnd = TargetBufferFlags::NONE;
    passParams.viewport = { 0, 0, kSize, kSize };

    // Frame 1.
    api.beginFrame(0, 0, 0);
    api.beginRenderPass(defaultRt, passParams);
    api.endRenderPass();
    api.commit(swapChain);
    api.endFrame(1);
    flushAndWait();

    auto sc = fvkmemory::resource_ptr<VulkanSwapChain>::cast(&rm, swapChain);
    VkImage const scColor = sc->getCurrentColor()->getVkImage();
    auto const scDepthTex = sc->getDepth();

    // Frame 2: color and depth remain in attachment layouts and must emit same-layout barriers.
    Probe::clear();
    Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
    api.beginFrame(1, 0, 0);
    api.beginRenderPass(defaultRt, passParams);
    api.endRenderPass();
    executeCommands();
    bluevk::vkCmdPipelineBarrier = Probe::sOrig;
    api.commit(swapChain);
    api.endFrame(2);
    flushAndWait();

    EXPECT_TRUE(findSameLayout(scColor, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT));
    if (scDepthTex) {
        constexpr VkPipelineStageFlags kDepthStages =
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        EXPECT_TRUE(findSameLayout(scDepthTex->getVkImage(),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, kDepthStages));
    }

    // (b) Offscreen 4x MSAA RT backed by 1x sampleable color texture (creating MSAA sidecar).
    {
        Handle<HwTexture> const colorTexH = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
        Handle<HwRenderTarget> const msaaRt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR, kSize, kSize, 4, 1, {{ colorTexH }}, {}, {}));
        flushAndWait();
        auto colorTex = fvkmemory::resource_ptr<VulkanTexture>::cast(&rm, colorTexH);

        RenderPassParams msaaParams{};
        msaaParams.flags.clear = TargetBufferFlags::COLOR;
        msaaParams.flags.discardStart = TargetBufferFlags::ALL;
        msaaParams.flags.discardEnd = TargetBufferFlags::NONE;
        msaaParams.viewport = { 0, 0, kSize, kSize };

        // Pass 1.
        api.beginRenderPass(msaaRt, msaaParams);
        api.endRenderPass();
        api.flush();
        executeCommands();

        // Pass 2: MSAA color sidecar (distinct VkImage from 1x colorTex) gets same-layout barrier.
        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        api.beginRenderPass(msaaRt, msaaParams);
        api.endRenderPass();
        executeCommands();
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        flushAndWait();

        bool foundSidecar = false;
        {
            std::lock_guard const lock(Probe::sMutex);
            for (auto const& b : Probe::sBarriers) {
                if (b.imageBarrierCount > 0 && b.image != colorTex->getVkImage() &&
                        b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                        b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                        (b.srcStage & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) != 0 &&
                        (b.dstStage & VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) != 0) {
                    foundSidecar = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(foundSidecar);
    }

    // (c) Offscreen DEPTH32F RT explicitly in DEPTH_STENCIL_ATTACHMENT.
    {
        Handle<HwTexture> const depthH = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH32F, 1, kSize, kSize, 1, TextureUsage::DEPTH_ATTACHMENT));
        Handle<HwRenderTarget> const depthRtH = addCleanup(api.createRenderTarget(
                TargetBufferFlags::DEPTH, kSize, kSize, 1, 1, {}, { depthH }, {}));
        flushAndWait();
        auto depthTex = fvkmemory::resource_ptr<VulkanTexture>::cast(&rm, depthH);
        auto depthRt = fvkmemory::resource_ptr<VulkanRenderTarget>::cast(&rm, depthRtH);
        VkImageSubresourceRange const range{
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        depthTex->setLayout(range, VulkanLayout::DEPTH_STENCIL_ATTACHMENT);

        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        auto& cb = commands.get();
        depthRt->emitBarriersBeginRenderPass(cb);
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        ASSERT_TRUE(commands.flush(false));
        flushAndWait();

        constexpr VkPipelineStageFlags kDepthStages =
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        EXPECT_TRUE(findSameLayout(depthTex->getVkImage(),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, kDepthStages));

        // Also cover layerCount=0 (non-multiview single-layer DriverApi callers).
        Handle<HwRenderTarget> const depthRtZeroH = addCleanup(api.createRenderTarget(
                TargetBufferFlags::DEPTH, kSize, kSize, 1, 0, {}, { depthH }, {}));
        flushAndWait();
        auto depthRtZero = fvkmemory::resource_ptr<VulkanRenderTarget>::cast(&rm, depthRtZeroH);
        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        auto& cbZero = commands.get();
        depthRtZero->emitBarriersBeginRenderPass(cbZero);
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        ASSERT_TRUE(commands.flush(false));
        flushAndWait();
        EXPECT_TRUE(findSameLayout(depthTex->getVkImage(),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, kDepthStages, 0, 1));

        // Sampleable color RT with layerCount=0 must emit layerCount=1 on both begin and end-pass
        // barriers (never layerCount=0 on the COLOR_ATTACHMENT -> SHADER_READ_ONLY transition).
        Handle<HwTexture> const sampleColorH = addCleanup(api.createTexture(
                SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
        Handle<HwRenderTarget> const sampleRtZeroH = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0, kSize, kSize, 1, 0, {{ sampleColorH }}, {}, {}));
        flushAndWait();
        auto sampleColor = fvkmemory::resource_ptr<VulkanTexture>::cast(&rm, sampleColorH);
        RenderPassParams colorZeroParams{};
        colorZeroParams.flags.clear = TargetBufferFlags::COLOR0;
        colorZeroParams.viewport = { 0, 0, kSize, kSize };
        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        api.beginRenderPass(sampleRtZeroH, colorZeroParams);
        api.endRenderPass();
        flushAndWait();
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        bool foundEndTransition = false;
        {
            std::lock_guard const lock(Probe::sMutex);
            for (auto const& b : Probe::sBarriers) {
                if (b.imageBarrierCount > 0 && b.image == sampleColor->getVkImage()) {
                    EXPECT_EQ(b.range.layerCount, 1u)
                            << "layouts " << b.oldLayout << " -> " << b.newLayout;
                    if (b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                            b.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                        foundEndTransition = true;
                    }
                }
            }
        }
        EXPECT_TRUE(foundEndTransition);
    }

    // (d) 2-layer DEPTH32F array with mixed layouts: layer 0 in DEPTH_STENCIL_ATTACHMENT and
    //     layer 1 in UNDEFINED; also verifies single-slice layer 1 lookup (no swapped args).
    {
        Handle<HwTexture> const depthArrH = addCleanup(api.createTexture(
                SamplerType::SAMPLER_2D_ARRAY, 1, TextureFormat::DEPTH32F, 1, kSize, kSize, 2,
                TextureUsage::DEPTH_ATTACHMENT));
        Handle<HwRenderTarget> const arrRtH = addCleanup(api.createRenderTarget(
                TargetBufferFlags::DEPTH, kSize, kSize, 1, 2, {}, { depthArrH, 0, 0 }, {}));
        flushAndWait();
        auto depthArr = fvkmemory::resource_ptr<VulkanTexture>::cast(&rm, depthArrH);
        auto arrRt = fvkmemory::resource_ptr<VulkanRenderTarget>::cast(&rm, arrRtH);
        VkImageSubresourceRange const layer0{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        VkImageSubresourceRange const layer1{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 1, 1 };
        depthArr->setLayout(layer0, VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
        depthArr->setLayout(layer1, VulkanLayout::UNDEFINED);

        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        auto& cb = commands.get();
        arrRt->emitBarriersBeginRenderPass(cb);
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        ASSERT_TRUE(commands.flush(false));
        flushAndWait();

        constexpr VkPipelineStageFlags kDepthStages =
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        EXPECT_TRUE(findSameLayout(depthArr->getVkImage(),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, kDepthStages, 0, 1));

        bool foundLayer1Transition = false;
        {
            std::lock_guard const lock(Probe::sMutex);
            for (auto const& b : Probe::sBarriers) {
                if (b.imageBarrierCount > 0 && b.image == depthArr->getVkImage() &&
                        b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                        b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                        b.range.baseArrayLayer == 1 && b.range.layerCount == 1) {
                    foundLayer1Transition = true;
                    break;
                }
            }
        }
        EXPECT_TRUE(foundLayer1Transition);

        // Single-slice RT targeting layer 1 (baseArrayLayer=1, baseMipLevel=0) while layer 0 is in
        // DEPTH_SAMPLER and layer 1 is in DEPTH_STENCIL_ATTACHMENT (catches swapped (level, layer)).
        depthArr->setLayout(layer0, VulkanLayout::DEPTH_SAMPLER);
        depthArr->setLayout(layer1, VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
        Handle<HwRenderTarget> const layer1RtH = addCleanup(api.createRenderTarget(
                TargetBufferFlags::DEPTH, kSize, kSize, 1, 1, {}, { depthArrH, 0, 1 }, {}));
        flushAndWait();
        auto layer1Rt = fvkmemory::resource_ptr<VulkanRenderTarget>::cast(&rm, layer1RtH);
        Probe::clear();
        Probe::sOrig = std::exchange(bluevk::vkCmdPipelineBarrier, &Probe::hook);
        auto& cb2 = commands.get();
        layer1Rt->emitBarriersBeginRenderPass(cb2);
        bluevk::vkCmdPipelineBarrier = Probe::sOrig;
        ASSERT_TRUE(commands.flush(false));
        flushAndWait();
        EXPECT_TRUE(findSameLayout(depthArr->getVkImage(),
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, kDepthStages, 1, 1));
    }
}

} // namespace
} // namespace test

#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN
