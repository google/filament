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

#include "BackendTest.h"

#include "vulkan/platform/VulkanPlatformSwapChainImpl.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#if !defined(__ANDROID__)

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr size_t MIN_CMD_BUFFER_SIZE = 1 * 1024 * 1024;
constexpr size_t CMD_BUFFER_SIZE = 3 * MIN_CMD_BUFFER_SIZE;
constexpr uint32_t IMAGE_COUNT = 3;

class TestPlatform : public VulkanPlatform {
public:
    bool flushAndWaitOnResize = true;
    bool resized = false;
    int hasResizedCalls = 0;
    // VK_SUCCESS calls the default implementation.
    VkResult nextRecreateResult = VK_SUCCESS;
    int recreateCalls = 0;

    Customization getCustomization() const noexcept override {
        Customization customization;
        customization.flushAndWaitOnWindowResize = flushAndWaitOnResize;
        return customization;
    }

    bool hasResized(SwapChainPtr handle) override {
        ++hasResizedCalls;
        bool const result = VulkanPlatform::hasResized(handle) || resized;
        resized = false;
        return result;
    }

    VkResult recreate(SwapChainPtr handle) override {
        ++recreateCalls;
        VkResult const result = std::exchange(nextRecreateResult, VK_SUCCESS);
        return result == VK_SUCCESS ? VulkanPlatform::recreate(handle) : result;
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { (VkSurfaceKHR) uint64_t(1), VkExtent2D{} };
    }
};

// Replaces the window system functions of BlueVK with an implementation that doesn't need a window,
// and that checks how the swapchains and their semaphores are used. Presenting and acquiring go
// through the real queue, so the semaphores are really signaled and waited on.
class FakeWindowSystem {
public:
    struct Swapchain {
        std::vector<VkImage> images;
        std::vector<VkDeviceMemory> memory;
        // For each image, the sequence number of its last present. 0 if it was never presented.
        std::vector<uint64_t> presents;
        VkExtent2D extent;
        VkSwapchainKHR oldSwapchain;
        uint32_t nextImage = 0;
        uint64_t lastPresent = 0;
        // Sequence number of the last submission that could have used the images.
        uint64_t lastSubmit = 0;
    };

    explicit FakeWindowSystem(VulkanPlatform const& platform)
            : mPhysicalDevice(platform.getPhysicalDevice()),
              mQueue(platform.getGraphicsQueue()) {
        sInstance = this;
        bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR = getCapabilities;
        bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR = getFormats;
        bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR = getPresentModes;
        bluevk::vkDestroySurfaceKHR = destroySurface;
        bluevk::vkCreateSwapchainKHR = createSwapchain;
        bluevk::vkDestroySwapchainKHR = destroySwapchain;
        bluevk::vkGetSwapchainImagesKHR = getImages;
        bluevk::vkAcquireNextImageKHR = acquire;
        bluevk::vkQueuePresentKHR = present;
        bluevk::vkQueueSubmit = queueSubmit;
        bluevk::vkQueueWaitIdle = queueWaitIdle;
        bluevk::vkCreateSemaphore = createSemaphore;
        bluevk::vkDestroySemaphore = destroySemaphore;
        bluevk::vkDestroyImageView = destroyImageView;
        bluevk::vkGetFenceStatus = getFenceStatus;
        bluevk::vkWaitForFences = waitForFences;
    }

    ~FakeWindowSystem() {
        bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR = mGetCapabilities;
        bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR = mGetFormats;
        bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR = mGetPresentModes;
        bluevk::vkDestroySurfaceKHR = mDestroySurface;
        bluevk::vkCreateSwapchainKHR = mCreateSwapchain;
        bluevk::vkDestroySwapchainKHR = mDestroySwapchain;
        bluevk::vkGetSwapchainImagesKHR = mGetImages;
        bluevk::vkAcquireNextImageKHR = mAcquire;
        bluevk::vkQueuePresentKHR = mPresent;
        bluevk::vkQueueSubmit = mQueueSubmit;
        bluevk::vkQueueWaitIdle = mQueueWaitIdle;
        bluevk::vkCreateSemaphore = mCreateSemaphore;
        bluevk::vkDestroySemaphore = mDestroySemaphore;
        bluevk::vkDestroyImageView = mDestroyImageView;
        bluevk::vkGetFenceStatus = mGetFenceStatus;
        bluevk::vkWaitForFences = mWaitForFences;
        sInstance = nullptr;
    }

    // Lets the GPU catch up, without telling the fake window system about it.
    void waitForGpu() { mQueueWaitIdle(mQueue); }

    // The results of the next calls. These are VK_SUCCESS after that.
    std::deque<VkResult> nextAcquireResults;
    VkResult nextPresentResult = VK_SUCCESS;
    VkResult capabilitiesResult = VK_SUCCESS;
    VkResult waitIdleResult = VK_SUCCESS;
    VkExtent2D extent = { 64, 64 };
    // Makes polling a fence report that it isn't signaled.
    bool isGpuBusy = false;
    // Same as above, but only for this many of the last submissions.
    uint64_t gpuLag = 0;
    // Same as above, but only for this queue.
    VkQueue busyQueue = VK_NULL_HANDLE;
    // A handle that stands for the protected queue. Its work is done by the graphics queue.
    VkQueue protectedQueue = VK_NULL_HANDLE;
    bool ignoreDestroySurface = false;
    // Returned when polling the fences that were submitted without any command buffer.
    VkResult emptySubmitFenceResult = VK_SUCCESS;
    // The only format that the surface supports.
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;

    int capabilitiesQueries = 0;
    int formatQueries = 0;
    int presentModeQueries = 0;
    int acquires = 0;
    int waitIdles = 0;
    int protectedWaitIdles = 0;
    int semaphoresCreated = 0;
    int swapchainsCreated = 0;
    int failedSwapchainCreations = 0;
    size_t maxLiveSwapchains = 0;
    int imageViewsDestroyed = 0;
    bool surfaceDestroyed = false;

    std::map<VkSwapchainKHR, Swapchain> swapchains;
    VkSwapchainKHR current = VK_NULL_HANDLE;
    std::vector<VkSemaphore> acquireSemaphores;

private:
    static VKAPI_ATTR VkResult VKAPI_CALL getCapabilities(VkPhysicalDevice, VkSurfaceKHR,
            VkSurfaceCapabilitiesKHR* caps) {
        sInstance->capabilitiesQueries++;
        *caps = {
            .minImageCount = IMAGE_COUNT - 1,
            .maxImageCount = IMAGE_COUNT,
            .currentExtent = sInstance->extent,
            .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        };
        return sInstance->capabilitiesResult;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getFormats(VkPhysicalDevice, VkSurfaceKHR,
            uint32_t* count, VkSurfaceFormatKHR* formats) {
        *count = 1;
        if (formats) {
            sInstance->formatQueries++;
            formats[0] = { sInstance->format, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
        }
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getPresentModes(VkPhysicalDevice, VkSurfaceKHR,
            uint32_t* count, VkPresentModeKHR* modes) {
        *count = 1;
        if (modes) {
            sInstance->presentModeQueries++;
            modes[0] = VK_PRESENT_MODE_FIFO_KHR;
        }
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroySurface(VkInstance, VkSurfaceKHR,
            VkAllocationCallbacks const*) {
        if (sInstance->ignoreDestroySurface) {
            return;
        }
        EXPECT_TRUE(sInstance->swapchains.empty()) << "A swapchain outlives its surface";
        sInstance->surfaceDestroyed = true;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createSwapchain(VkDevice device,
            VkSwapchainCreateInfoKHR const* info, VkAllocationCallbacks const*,
            VkSwapchainKHR* outSwapchain) {
        FakeWindowSystem& self = *sInstance;
        EXPECT_EQ(info->oldSwapchain, self.current);
        if (info->imageFormat != self.format) {
            // The old swapchain is retired even when this fails.
            self.current = VK_NULL_HANDLE;
            self.failedSwapchainCreations++;
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        Swapchain swapchain{
            .presents = std::vector<uint64_t>(IMAGE_COUNT, 0),
            .extent = info->imageExtent,
            .oldSwapchain = info->oldSwapchain,
        };
        VkPhysicalDeviceMemoryProperties memoryProperties;
        bluevk::vkGetPhysicalDeviceMemoryProperties(self.mPhysicalDevice, &memoryProperties);
        for (uint32_t i = 0; i < IMAGE_COUNT; ++i) {
            VkImageCreateInfo const imageInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                .imageType = VK_IMAGE_TYPE_2D,
                .format = info->imageFormat,
                .extent = { info->imageExtent.width, info->imageExtent.height, 1 },
                .mipLevels = 1,
                .arrayLayers = 1,
                .samples = VK_SAMPLE_COUNT_1_BIT,
                .tiling = VK_IMAGE_TILING_OPTIMAL,
                .usage = info->imageUsage,
            };
            VkImage image = VK_NULL_HANDLE;
            EXPECT_EQ(bluevk::vkCreateImage(device, &imageInfo, nullptr, &image), VK_SUCCESS);
            VkMemoryRequirements requirements;
            bluevk::vkGetImageMemoryRequirements(device, image, &requirements);
            VkMemoryAllocateInfo const allocateInfo{
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = requirements.size,
                .memoryTypeIndex = VulkanContext::selectMemoryType(memoryProperties,
                        requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
            };
            VkDeviceMemory memory = VK_NULL_HANDLE;
            EXPECT_EQ(bluevk::vkAllocateMemory(device, &allocateInfo, nullptr, &memory),
                    VK_SUCCESS);
            EXPECT_EQ(bluevk::vkBindImageMemory(device, image, memory, 0), VK_SUCCESS);
            swapchain.images.push_back(image);
            swapchain.memory.push_back(memory);
        }

        self.current = (VkSwapchainKHR) uint64_t(++self.swapchainsCreated);
        self.swapchains[self.current] = swapchain;
        self.maxLiveSwapchains = std::max(self.maxLiveSwapchains, self.swapchains.size());
        *outSwapchain = self.current;
        return VK_SUCCESS;
    }

    static VKAPI_ATTR void VKAPI_CALL destroySwapchain(VkDevice device, VkSwapchainKHR handle,
            VkAllocationCallbacks const*) {
        FakeWindowSystem& self = *sInstance;
        auto const pos = self.swapchains.find(handle);
        ASSERT_NE(pos, self.swapchains.end());
        Swapchain const& swapchain = pos->second;
        EXPECT_LE(swapchain.lastPresent, self.mCompletedPresent)
                << "The presentation engine still uses this swapchain";
        EXPECT_LE(swapchain.lastSubmit, self.mCompletedSubmit)
                << "The GPU still uses this swapchain";
        for (size_t i = 0; i < swapchain.images.size(); ++i) {
            bluevk::vkDestroyImage(device, swapchain.images[i], nullptr);
            bluevk::vkFreeMemory(device, swapchain.memory[i], nullptr);
        }
        self.swapchains.erase(pos);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getImages(VkDevice, VkSwapchainKHR handle,
            uint32_t* count, VkImage* images) {
        Swapchain const& swapchain = sInstance->swapchains.at(handle);
        *count = uint32_t(swapchain.images.size());
        if (images) {
            std::copy(swapchain.images.begin(), swapchain.images.end(), images);
        }
        return VK_SUCCESS;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL acquire(VkDevice, VkSwapchainKHR handle, uint64_t,
            VkSemaphore semaphore, VkFence, uint32_t* index) {
        FakeWindowSystem& self = *sInstance;
        EXPECT_EQ(handle, self.current);
        EXPECT_EQ(self.mSignaled.count(semaphore), 0u) << "The semaphore is already signaled";
        self.acquires++;
        self.acquireSemaphores.push_back(semaphore);

        VkResult result = VK_SUCCESS;
        if (!self.nextAcquireResults.empty()) {
            result = self.nextAcquireResults.front();
            self.nextAcquireResults.pop_front();
        }
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            return result;
        }

        Swapchain& swapchain = self.swapchains.at(handle);
        *index = swapchain.nextImage;
        swapchain.nextImage = (swapchain.nextImage + 1) % IMAGE_COUNT;
        // Once the semaphore is signaled, the last present of this image and all the ones before it
        // are done. But this can only be observed by waiting on the semaphore.
        self.mAcquiredPresents[semaphore] = swapchain.presents[*index];

        VkSubmitInfo const submitInfo{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &semaphore,
        };
        EXPECT_EQ(self.mQueueSubmit(self.mQueue, 1, &submitInfo, VK_NULL_HANDLE), VK_SUCCESS);
        self.mSignaled.insert(semaphore);
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue queue, VkPresentInfoKHR const* info) {
        FakeWindowSystem& self = *sInstance;
        EXPECT_EQ(info->pSwapchains[0], self.current);
        Swapchain& swapchain = self.swapchains.at(info->pSwapchains[0]);
        uint64_t const present = ++self.mLastPresent;
        swapchain.presents[info->pImageIndices[0]] = present;
        swapchain.lastPresent = present;
        swapchain.lastSubmit = self.mLastSubmit;
        self.mPresentWaits[info->pWaitSemaphores[0]] = present;

        VkPipelineStageFlags const stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo const submitInfo{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = info->pWaitSemaphores,
            .pWaitDstStageMask = &stage,
        };
        EXPECT_EQ(self.mQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE), VK_SUCCESS);
        return std::exchange(self.nextPresentResult, VK_SUCCESS);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queueSubmit(VkQueue queue, uint32_t count,
            VkSubmitInfo const* submits, VkFence fence) {
        FakeWindowSystem& self = *sInstance;
        self.mLastSubmit++;
        if (fence != VK_NULL_HANDLE) {
            self.mSubmits[fence] = { self.mLastSubmit, queue, count == 0 };
        }
        for (uint32_t i = 0; i < count; ++i) {
            for (uint32_t j = 0; j < submits[i].waitSemaphoreCount; ++j) {
                VkSemaphore const semaphore = submits[i].pWaitSemaphores[j];
                self.mSignaled.erase(semaphore);
                if (auto const pos = self.mAcquiredPresents.find(semaphore);
                        pos != self.mAcquiredPresents.end()) {
                    self.mObservedPresents[self.mLastSubmit] = pos->second;
                    self.mAcquiredPresents.erase(pos);
                }
            }
            for (uint32_t j = 0; j < submits[i].signalSemaphoreCount; ++j) {
                auto const pos = self.mPresentWaits.find(submits[i].pSignalSemaphores[j]);
                EXPECT_TRUE(pos == self.mPresentWaits.end() ||
                        pos->second <= self.mCompletedPresent)
                        << "The presentation engine still waits on this semaphore";
            }
        }
        return self.mQueueSubmit(self.mQueue, count, submits, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queueWaitIdle(VkQueue queue) {
        if (queue == sInstance->protectedQueue) {
            sInstance->protectedWaitIdles++;
            return VK_SUCCESS;
        }
        sInstance->waitIdles++;
        if (sInstance->waitIdleResult != VK_SUCCESS) {
            return sInstance->waitIdleResult;
        }
        sInstance->completeSubmits(sInstance->mLastSubmit);
        // This isn't guaranteed by Vulkan, but there is no better way without extensions.
        sInstance->mCompletedPresent = sInstance->mLastPresent;
        return sInstance->mQueueWaitIdle(queue);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createSemaphore(VkDevice device,
            VkSemaphoreCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkSemaphore* semaphore) {
        sInstance->semaphoresCreated++;
        return sInstance->mCreateSemaphore(device, info, allocator, semaphore);
    }

    static VKAPI_ATTR void VKAPI_CALL destroySemaphore(VkDevice device, VkSemaphore semaphore,
            VkAllocationCallbacks const* allocator) {
        sInstance->mSignaled.erase(semaphore);
        sInstance->mDestroySemaphore(device, semaphore, allocator);
    }

    static VKAPI_ATTR void VKAPI_CALL destroyImageView(VkDevice device, VkImageView view,
            VkAllocationCallbacks const* allocator) {
        sInstance->imageViewsDestroyed++;
        sInstance->mDestroyImageView(device, view, allocator);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getFenceStatus(VkDevice device, VkFence fence) {
        FakeWindowSystem& self = *sInstance;
        Submit const& submit = self.mSubmits[fence];
        if (self.isGpuBusy || submit.submit + self.gpuLag > self.mLastSubmit ||
                (submit.queue && submit.queue == self.busyQueue)) {
            return VK_NOT_READY;
        }
        if (submit.isEmpty && self.emptySubmitFenceResult != VK_SUCCESS) {
            return self.emptySubmitFenceResult;
        }
        VkResult const result = self.mGetFenceStatus(device, fence);
        if (result == VK_SUCCESS) {
            self.completeSubmits(submit.submit);
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL waitForFences(VkDevice device, uint32_t count,
            VkFence const* fences, VkBool32 waitAll, uint64_t timeout) {
        FakeWindowSystem& self = *sInstance;
        VkResult const result = self.mWaitForFences(device, count, fences, waitAll, timeout);
        for (uint32_t i = 0; i < count && result == VK_SUCCESS; ++i) {
            self.completeSubmits(self.mSubmits[fences[i]].submit);
        }
        return result;
    }

    // Everything up to this submission is done.
    void completeSubmits(uint64_t submit) {
        mCompletedSubmit = std::max(mCompletedSubmit, submit);
        for (auto const& [observer, present] : mObservedPresents) {
            if (observer <= mCompletedSubmit) {
                mCompletedPresent = std::max(mCompletedPresent, present);
            }
        }
    }

    struct Submit {
        uint64_t submit = 0;
        VkQueue queue = VK_NULL_HANDLE;
        bool isEmpty = false;
    };

    static FakeWindowSystem* sInstance;

    VkPhysicalDevice const mPhysicalDevice;
    VkQueue const mQueue;

    // Semaphores signaled by an acquire, that no submission has waited on yet.
    std::set<VkSemaphore> mSignaled;
    // The last present to wait on a semaphore.
    std::map<VkSemaphore, uint64_t> mPresentWaits;
    // The last submission of a fence.
    std::map<VkFence, Submit> mSubmits;
    // The present that is done once the semaphore of an acquire is signaled.
    std::map<VkSemaphore, uint64_t> mAcquiredPresents;
    // The present that is done once a submission is.
    std::map<uint64_t, uint64_t> mObservedPresents;
    uint64_t mLastPresent = 0;
    uint64_t mCompletedPresent = 0;
    uint64_t mLastSubmit = 0;
    uint64_t mCompletedSubmit = 0;

    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR const mGetCapabilities =
            bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR const mGetFormats =
            bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR const mGetPresentModes =
            bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR;
    PFN_vkDestroySurfaceKHR const mDestroySurface = bluevk::vkDestroySurfaceKHR;
    PFN_vkCreateSwapchainKHR const mCreateSwapchain = bluevk::vkCreateSwapchainKHR;
    PFN_vkDestroySwapchainKHR const mDestroySwapchain = bluevk::vkDestroySwapchainKHR;
    PFN_vkGetSwapchainImagesKHR const mGetImages = bluevk::vkGetSwapchainImagesKHR;
    PFN_vkAcquireNextImageKHR const mAcquire = bluevk::vkAcquireNextImageKHR;
    PFN_vkQueuePresentKHR const mPresent = bluevk::vkQueuePresentKHR;
    PFN_vkQueueSubmit const mQueueSubmit = bluevk::vkQueueSubmit;
    PFN_vkQueueWaitIdle const mQueueWaitIdle = bluevk::vkQueueWaitIdle;
    PFN_vkCreateSemaphore const mCreateSemaphore = bluevk::vkCreateSemaphore;
    PFN_vkDestroySemaphore const mDestroySemaphore = bluevk::vkDestroySemaphore;
    PFN_vkDestroyImageView const mDestroyImageView = bluevk::vkDestroyImageView;
    PFN_vkGetFenceStatus const mGetFenceStatus = bluevk::vkGetFenceStatus;
    PFN_vkWaitForFences const mWaitForFences = bluevk::vkWaitForFences;
};

FakeWindowSystem* FakeWindowSystem::sInstance = nullptr;

PFN_vkCreateImage sCreateImage = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL createUnprotectedImage(VkDevice device,
        VkImageCreateInfo const* info, VkAllocationCallbacks const* allocator, VkImage* image) {
    VkImageCreateInfo unprotectedInfo = *info;
    unprotectedInfo.flags &= ~VK_IMAGE_CREATE_PROTECTED_BIT;
    return sCreateImage(device, &unprotectedInfo, allocator, image);
}

// Changes a value, such as a function of BlueVK, until the end of the scope.
template<typename T>
class ScopedOverride {
public:
    ScopedOverride(T& target, T value) : mTarget(target), mPrevious(std::exchange(target, value)) {}
    ~ScopedOverride() { mTarget = mPrevious; }

    ScopedOverride(ScopedOverride const&) = delete;
    ScopedOverride& operator=(ScopedOverride const&) = delete;

private:
    T& mTarget;
    T const mPrevious;
};

// The parameter is Customization::flushAndWaitOnWindowResize.
class VulkanSwapChainTest : public ::testing::TestWithParam<bool> {
protected:
    void SetUp() override {
        if (BackendTest::sBackend != Backend::VULKAN) {
            GTEST_SKIP() << "This test requires the Vulkan backend.";
        }
        mPlatform.flushAndWaitOnResize = GetParam();
        mDriver = mPlatform.createDriver(nullptr, {});
        ASSERT_NE(mDriver, nullptr);
        mApi.emplace(*mDriver, mQueue.getCircularBuffer());
        mWindowSystem.emplace(mPlatform);
        // Any non-null pointer works, because TestPlatform ignores it.
        mSwapChain = mApi->createSwapChain(&mPlatform, 0);
        mRenderTarget = mApi->createDefaultRenderTarget();
        execute();
    }

    void TearDown() override {
        if (!mDriver) {
            return;
        }
        mWindowSystem->isGpuBusy = false;
        mWindowSystem->waitIdleResult = VK_SUCCESS;
        mApi->destroyRenderTarget(mRenderTarget);
        mApi->destroySwapChain(mSwapChain);
        mApi->finish();
        // This destroys the swapchain.
        mApi->endFrame(0);
        execute();
        mDriver->purge();
        EXPECT_TRUE(mWindowSystem->swapchains.empty());
        EXPECT_TRUE(mWindowSystem->surfaceDestroyed);
        // This must be before terminating, which changes the functions of BlueVK.
        mWindowSystem.reset();
        mDriver->terminate();
        mApi.reset();
        delete mDriver;
    }

    void execute() {
        mQueue.flush();
        for (auto& item : mQueue.waitForCommands()) {
            if (item.begin) {
                mApi->execute(item.begin);
                mQueue.releaseBuffer(item);
            }
        }
    }

    void renderFrame() {
        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR | TargetBufferFlags::DEPTH;
        params.flags.discardStart = TargetBufferFlags::ALL;
        params.viewport = { 0, 0, mWindowSystem->extent.width, mWindowSystem->extent.height };

        mApi->tick();
        mApi->beginFrame(0, 0, 0);
        mApi->makeCurrent(mSwapChain, mSwapChain);
        mApi->beginRenderPass(mRenderTarget, params);
        mApi->endRenderPass();
        mApi->commit(mSwapChain);
        mApi->endFrame(0);
        execute();
        mDriver->purge();
        mWindowSystem->waitForGpu();
    }

    FakeWindowSystem::Swapchain const& currentSwapchain() const {
        return mWindowSystem->swapchains.at(mWindowSystem->current);
    }

    TestPlatform mPlatform;
    Driver* mDriver = nullptr;
    CommandBufferQueue mQueue{ MIN_CMD_BUFFER_SIZE, CMD_BUFFER_SIZE, /*paused=*/false };
    std::optional<CommandStream> mApi;
    std::optional<FakeWindowSystem> mWindowSystem;
    Handle<HwSwapChain> mSwapChain;
    Handle<HwRenderTarget> mRenderTarget;
};

} // anonymous namespace

struct VulkanContextTestPeer {
    // Makes the context support protected memory. The memory doesn't need to be protected, because
    // the test doesn't create protected images.
    static void initialize(VulkanContext& context, VkPhysicalDevice physicalDevice) {
        bluevk::vkGetPhysicalDeviceMemoryProperties(physicalDevice, &context.mMemoryProperties);
        for (VkMemoryType& type: context.mMemoryProperties.memoryTypes) {
            type.propertyFlags |= VK_MEMORY_PROPERTY_PROTECTED_BIT;
        }
        context.mProtectedMemorySupported = true;
        context.mDepthStencilFormats = { VK_FORMAT_D32_SFLOAT };
    }
};

// Querying the surface can be a round trip to the window server, so it must not happen every frame.
TEST_P(VulkanSwapChainTest, FramesDoNotQueryTheSurface) {
    EXPECT_EQ(mWindowSystem->capabilitiesQueries, 1);
    for (int i = 0; i < 5; ++i) {
        renderFrame();
    }
    EXPECT_EQ(mWindowSystem->capabilitiesQueries, 1);
    EXPECT_EQ(mWindowSystem->acquires, 5);
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 1);
    EXPECT_EQ(mPlatform.hasResizedCalls, 5);
}

TEST_P(VulkanSwapChainTest, OutOfDatePresentRecreatesBeforeTheNextAcquire) {
    mWindowSystem->nextPresentResult = VK_ERROR_OUT_OF_DATE_KHR;
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 1);

    VkSwapchainKHR const oldSwapchain = mWindowSystem->current;
    int const semaphoresCreated = mWindowSystem->semaphoresCreated;
    mWindowSystem->extent = { 96, 32 };
    renderFrame();

    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
    EXPECT_EQ(mWindowSystem->acquires, 2);
    EXPECT_EQ(currentSwapchain().oldSwapchain, oldSwapchain);
    EXPECT_EQ(currentSwapchain().extent.width, 96u);
    EXPECT_EQ(currentSwapchain().extent.height, 32u);

    // Recreating is cheap: no wait, and the semaphores and the surface format are reused. The frame
    // itself can still create a semaphore or two.
    EXPECT_EQ(mWindowSystem->waitIdles, 0);
    EXPECT_LE(mWindowSystem->semaphoresCreated, semaphoresCreated + 2);
    EXPECT_EQ(mWindowSystem->formatQueries, 1);
    EXPECT_EQ(mWindowSystem->presentModeQueries, 1);

    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
}

// Android reports this after every present for as long as the device is rotated.
TEST_P(VulkanSwapChainTest, SuboptimalPresentDoesNotRecreate) {
    mWindowSystem->nextPresentResult = VK_SUBOPTIMAL_KHR;
    renderFrame();
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 1);
}

TEST_P(VulkanSwapChainTest, OutOfDateAcquireReusesTheSemaphore) {
    renderFrame();
    mWindowSystem->nextAcquireResults = { VK_ERROR_OUT_OF_DATE_KHR };
    renderFrame();

    auto const& semaphores = mWindowSystem->acquireSemaphores;
    ASSERT_EQ(semaphores.size(), 3u);
    EXPECT_NE(semaphores[0], semaphores[1]);
    EXPECT_EQ(semaphores[1], semaphores[2]);
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
    EXPECT_EQ(currentSwapchain().lastPresent, 2u);
}

// A suboptimal acquire signals its semaphore, but recreating the swapchain means that nothing waits
// on it. FakeWindowSystem checks that the semaphore isn't used by a later acquire.
TEST_P(VulkanSwapChainTest, SuboptimalAcquireReplacesTheSemaphore) {
    mWindowSystem->nextAcquireResults = { VK_SUBOPTIMAL_KHR };
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
    EXPECT_EQ(currentSwapchain().lastPresent, 1u);

    // Go through all the semaphores.
    for (uint32_t i = 0; i < FVK_MAX_COMMAND_BUFFERS + 1; ++i) {
        renderFrame();
    }
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
}

// Images returned with VK_SUBOPTIMAL_KHR can be presented, so the frame must not be skipped.
TEST_P(VulkanSwapChainTest, SuboptimalAcquireAfterRecreationIsPresented) {
    mWindowSystem->nextAcquireResults = { VK_SUBOPTIMAL_KHR, VK_SUBOPTIMAL_KHR };
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
    EXPECT_EQ(currentSwapchain().lastPresent, 1u);
}

TEST_P(VulkanSwapChainTest, PlatformCanReportAResize) {
    renderFrame();
    mPlatform.resized = true;
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
    EXPECT_EQ(mWindowSystem->acquires, 2);
}

TEST_P(VulkanSwapChainTest, RetiredSwapchainIsDestroyedOnceReplacedOnScreen) {
    renderFrame();
    mPlatform.resized = true;
    renderFrame();

    // The presentation engine is only known to be done with the old swapchain once an image of the
    // new one is available for the second time.
    for (uint32_t i = 1; i < IMAGE_COUNT + 1; ++i) {
        EXPECT_EQ(mWindowSystem->swapchains.size(), 2u) << "frame " << i;
        renderFrame();
    }
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchains.size(), 1u);
    EXPECT_EQ(mWindowSystem->waitIdles, 0);
}

TEST_P(VulkanSwapChainTest, RetiredSwapchainIsNotDestroyedWhileTheGpuIsBusy) {
    renderFrame();
    mPlatform.resized = true;
    mWindowSystem->isGpuBusy = true;
    for (uint32_t i = 0; i < IMAGE_COUNT * 3; ++i) {
        renderFrame();
    }
    EXPECT_EQ(mWindowSystem->swapchains.size(), 2u);
    if (!GetParam()) {
        // The command buffers that render to the old color and depth images might still be running.
        EXPECT_EQ(mWindowSystem->imageViewsDestroyed, 0);
    }

    mWindowSystem->isGpuBusy = false;
    renderFrame();
    renderFrame();
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchains.size(), 1u);
    EXPECT_GT(mWindowSystem->imageViewsDestroyed, 0);
}

// When acquiring an image, the presentation engine can still be using it and the semaphores of the
// previous presents. FakeWindowSystem checks that these are not used for something else.
TEST_P(VulkanSwapChainTest, PresentSemaphoresAreNotRecycledTooEarly) {
    mWindowSystem->gpuLag = 4;
    for (int i = 0; i < 40; ++i) {
        mPlatform.resized = i % 10 == 9;
        renderFrame();
    }
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 5);
}

TEST_P(VulkanSwapChainTest, SpacedResizesNeverWaitForTheQueue) {
    for (int i = 0; i < 30; ++i) {
        mPlatform.resized = true;
        for (uint32_t j = 0; j < IMAGE_COUNT + 2; ++j) {
            renderFrame();
        }
        EXPECT_EQ(mWindowSystem->swapchains.size(), 1u);
    }
    EXPECT_EQ(mWindowSystem->waitIdles, 0);
}

// FakeWindowSystem checks that nothing is destroyed or reused too early.
TEST_P(VulkanSwapChainTest, ContinuousResizeBoundsTheRetiredSwapchains) {
    constexpr int FRAME_COUNT = 100;
    int const semaphoresCreated = mWindowSystem->semaphoresCreated;
    for (int i = 0; i < FRAME_COUNT; ++i) {
        mWindowSystem->extent = { 32 + uint32_t(i % 7), 32 + uint32_t(i % 5) };
        switch (i % 3) {
            case 0: mPlatform.resized = true; break;
            case 1: mWindowSystem->nextAcquireResults = { VK_ERROR_OUT_OF_DATE_KHR }; break;
            case 2: mWindowSystem->nextAcquireResults = { VK_SUBOPTIMAL_KHR }; break;
        }
        renderFrame();
        EXPECT_EQ(currentSwapchain().extent.width, mWindowSystem->extent.width);
        EXPECT_NE(currentSwapchain().lastPresent, 0u);
    }
    EXPECT_EQ(mWindowSystem->swapchainsCreated, FRAME_COUNT + 1);
    // The semaphores are also bounded.
    EXPECT_LE(mWindowSystem->semaphoresCreated - semaphoresCreated, FRAME_COUNT);
    // The current swapchain and the two that it replaced.
    EXPECT_LE(mWindowSystem->maxLiveSwapchains, 3u);

    for (uint32_t i = 0; i < IMAGE_COUNT + 1; ++i) {
        renderFrame();
    }
    EXPECT_EQ(mWindowSystem->swapchains.size(), 1u);
}

// An error doesn't mean that the GPU is done.
TEST_P(VulkanSwapChainTest, FenceErrorKeepsTheRetiredSwapchain) {
    for (VkResult const error: { VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_DEVICE_LOST }) {
        mPlatform.resized = true;
        mWindowSystem->emptySubmitFenceResult = error;
        for (uint32_t i = 0; i < IMAGE_COUNT * 3; ++i) {
            renderFrame();
        }
        EXPECT_EQ(mWindowSystem->swapchains.size(), 2u);

        mWindowSystem->emptySubmitFenceResult = VK_SUCCESS;
        renderFrame();
        EXPECT_EQ(mWindowSystem->swapchains.size(), 1u);
    }
}

TEST_P(VulkanSwapChainTest, WaitErrorKeepsTheRetiredSwapchains) {
    mWindowSystem->waitIdleResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    for (int i = 0; i < 5; ++i) {
        mPlatform.resized = true;
        renderFrame();
    }
    EXPECT_GT(mWindowSystem->waitIdles, 0);
    EXPECT_EQ(mWindowSystem->swapchains.size(), 6u);
}

TEST_P(VulkanSwapChainTest, SurfaceFormatChangesWhenRecreating) {
    renderFrame();
    mWindowSystem->format = VK_FORMAT_B8G8R8A8_UNORM;
    mPlatform.resized = true;
    renderFrame();
    EXPECT_EQ(mWindowSystem->failedSwapchainCreations, 1);
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 2);
    EXPECT_EQ(mWindowSystem->formatQueries, 2);
    EXPECT_NE(currentSwapchain().lastPresent, 0u);
}

// The failure must not be a reason to recreate on every frame after that.
TEST_P(VulkanSwapChainTest, OutOfDatePresentRecreatesOnlyOnce) {
    mWindowSystem->nextPresentResult = VK_ERROR_OUT_OF_DATE_KHR;
    renderFrame();
    mPlatform.nextRecreateResult = VK_ERROR_INITIALIZATION_FAILED;
    renderFrame();
    EXPECT_EQ(mPlatform.recreateCalls, 1);
    renderFrame();
    renderFrame();
    EXPECT_EQ(mPlatform.recreateCalls, 1);
}

TEST_P(VulkanSwapChainTest, FailedAcquireDoesNotRecreateAgain) {
    mWindowSystem->nextPresentResult = VK_ERROR_OUT_OF_DATE_KHR;
    renderFrame();
    mWindowSystem->nextAcquireResults = { VK_TIMEOUT, VK_TIMEOUT };
    renderFrame();
    EXPECT_EQ(mPlatform.recreateCalls, 1);
    renderFrame();
    EXPECT_EQ(mPlatform.recreateCalls, 1);
    EXPECT_EQ(currentSwapchain().lastPresent, 2u);
}

TEST_P(VulkanSwapChainTest, SurfaceLostWhileRecreating) {
    renderFrame();
    mPlatform.resized = true;
    mWindowSystem->capabilitiesResult = VK_ERROR_SURFACE_LOST_KHR;
    renderFrame();
    renderFrame();
    EXPECT_EQ(mWindowSystem->swapchainsCreated, 1);
    EXPECT_EQ(mWindowSystem->acquires, 1);
}

// The platform renders to protected swapchains with another queue, so both queues must be done.
TEST_P(VulkanSwapChainTest, ProtectedSwapchainWaitsForBothQueues) {
    VkDevice const device = mPlatform.getDevice();
    VkQueue const queue = mPlatform.getGraphicsQueue();
    VkQueue const protectedQueue = (VkQueue) &mPlatform;
    sCreateImage = bluevk::vkCreateImage;
    ScopedOverride<PFN_vkCreateImage> const createImage(
            bluevk::vkCreateImage, createUnprotectedImage);

    ScopedOverride const fakeProtectedQueue(mWindowSystem->protectedQueue, protectedQueue);
    // The fixture already has a surface and a swapchain.
    ScopedOverride<VkSwapchainKHR> const current(mWindowSystem->current, VK_NULL_HANDLE);
    ScopedOverride const ignoreDestroySurface(mWindowSystem->ignoreDestroySurface, true);

    VkSemaphoreCreateInfo const semaphoreInfo{ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    std::vector<VkSemaphore> finished;
    {
        VulkanContext context;
        VulkanContextTestPeer::initialize(context, mPlatform.getPhysicalDevice());
        VulkanPlatformSurfaceSwapChain swapchain(context, mPlatform.getPhysicalDevice(), device,
                queue, protectedQueue, mPlatform.getInstance(), (VkSurfaceKHR) uint64_t(2), {},
                nullptr, SWAP_CHAIN_CONFIG_PROTECTED_CONTENT);

        auto renderFrame = [&]() {
            VulkanPlatform::ImageSyncData sync;
            ASSERT_EQ(swapchain.acquire(&sync), VK_SUCCESS);
            bluevk::vkCreateSemaphore(device, &semaphoreInfo, nullptr, &finished.emplace_back());
            VkPipelineStageFlags const stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            VkSubmitInfo const submitInfo{
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .waitSemaphoreCount = 1,
                .pWaitSemaphores = &sync.imageReadySemaphore,
                .pWaitDstStageMask = &stage,
                .signalSemaphoreCount = 1,
                .pSignalSemaphores = &finished.back(),
            };
            bluevk::vkQueueSubmit(protectedQueue, 1, &submitInfo, VK_NULL_HANDLE);
            ASSERT_EQ(swapchain.present(sync.imageIndex, finished.back()), VK_SUCCESS);
            mWindowSystem->waitForGpu();
        };

        size_t const swapchainCount = mWindowSystem->swapchains.size();
        for (VkQueue const busyQueue: { queue, protectedQueue }) {
            renderFrame();
            ASSERT_EQ(swapchain.recreate(), VK_SUCCESS);
            mWindowSystem->busyQueue = busyQueue;
            for (uint32_t i = 0; i < IMAGE_COUNT * 2; ++i) {
                renderFrame();
            }
            EXPECT_EQ(mWindowSystem->swapchains.size(), swapchainCount + 1);
            mWindowSystem->busyQueue = VK_NULL_HANDLE;
            renderFrame();
            EXPECT_EQ(mWindowSystem->swapchains.size(), swapchainCount);
        }

        int const waitIdles = mWindowSystem->waitIdles;
        int const protectedWaitIdles = mWindowSystem->protectedWaitIdles;
        for (int i = 0; i < 3; ++i) {
            ASSERT_EQ(swapchain.recreate(), VK_SUCCESS);
        }
        EXPECT_EQ(mWindowSystem->waitIdles, waitIdles + 1);
        EXPECT_EQ(mWindowSystem->protectedWaitIdles, protectedWaitIdles + 1);
    }
    for (VkSemaphore const semaphore: finished) {
        bluevk::vkDestroySemaphore(device, semaphore, nullptr);
    }
}

INSTANTIATE_TEST_SUITE_P(FlushAndWaitOnResize, VulkanSwapChainTest,
        ::testing::Values(true, false));

} // namespace test

#endif // !defined(__ANDROID__)
