/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANSWAPCHAIN_IMPL_H
#define TNT_FILAMENT_BACKEND_VULKANSWAPCHAIN_IMPL_H

#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanConstants.h"

#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#ifdef __ANDROID__
#include "AndroidSwapChainHelper.h"
#include "AndroidNativeWindow.h"
#endif

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

using namespace bluevk;

namespace filament::backend {

static constexpr uint32_t const VULKAN_UNDEFINED_EXTENT = 0xFFFFFFFF;

struct VulkanPlatformSwapChainBase : public Platform::SwapChain {
    VulkanPlatformSwapChainBase(VulkanContext const& context, VkDevice device, VkQueue queue);

    inline VulkanPlatform::SwapChainBundle getSwapChainBundle() const {
        return mSwapChainBundle;
    }

    virtual ~VulkanPlatformSwapChainBase();

    virtual VkResult acquire(VulkanPlatform::ImageSyncData* outImageSyncData) = 0;

    virtual VkResult present(uint32_t index, VkSemaphore finished) = 0;

    virtual VkResult recreate() = 0;

    virtual bool hasResized() const = 0;

    virtual bool isProtected() const = 0;

    virtual bool queryCompositorTiming(CompositorTiming* outCompositorTiming) const;

    virtual bool setPresentFrameId(uint64_t frameId) const;

    virtual void setPresentationTime(int64_t presentationTime) noexcept;

    virtual bool queryFrameTimestamps(uint64_t frameId, FrameTimestamps* outFrameTimestamps) const;

    virtual int setFrameRate(float frameRate,
            Platform::FrameRateCompatibility compatibility,
            Platform::ChangeFrameRateStrategy strategy) const;


protected:
    virtual void destroy();

    VkImage createImage(VkExtent2D extent, VkFormat format, bool isProtected);

    // Destroys an image returned by createImage(), and its memory.
    void destroyImage(VkImage image);

    VulkanContext const& mContext;
    VkDevice mDevice;
    VkQueue mQueue;

    VulkanPlatform::SwapChainBundle mSwapChainBundle;
    std::unordered_map<VkImage, VkDeviceMemory> mMemory;
};

struct VulkanPlatformSurfaceSwapChain : public VulkanPlatformSwapChainBase {
    VulkanPlatformSurfaceSwapChain(VulkanContext const& context, VkPhysicalDevice physicalDevice,
            VkDevice device, VkQueue queue, VkQueue protectedQueue, VkInstance instance,
            VkSurfaceKHR surface, VkExtent2D fallbackExtent, void* nativeWindow, uint64_t flags);

    ~VulkanPlatformSurfaceSwapChain() override;

    virtual VkResult acquire(VulkanPlatform::ImageSyncData* outImageSyncData) override;

    virtual VkResult present(uint32_t index, VkSemaphore finished) override;

    virtual VkResult recreate() override;

    virtual bool hasResized() const override;

    virtual bool isProtected() const override;

    int setFrameRate(float frameRate,
            Platform::FrameRateCompatibility compatibility,
            Platform::ChangeFrameRateStrategy strategy) const override;


protected:
    virtual void destroy() override;

    bool queryCompositorTiming(CompositorTiming* outCompositorTiming) const override;

    bool setPresentFrameId(uint64_t frameId) const override;

    void setPresentationTime(int64_t presentationTime) noexcept override;

    bool queryFrameTimestamps(uint64_t frameId, FrameTimestamps* outFrameTimestamps) const override;

private:
    static constexpr int IMAGE_READY_SEMAPHORE_COUNT = FVK_MAX_COMMAND_BUFFERS;
    static constexpr size_t MAX_RETIRED_SWAPCHAIN_COUNT = 2;

    // A swapchain that was replaced by recreate(). The GPU and the presentation engine might still
    // be using these, so they can't be destroyed right away.
    struct RetiredSwapchain {
        VkSwapchainKHR swapchain;
        VkImage depth;
        // Semaphore of an image that was acquired but never used. Can be null.
        VkSemaphore imageReady;
        // When these are signaled, everything here can be destroyed. Null until submitted.
        VkFence fence;
        // Only used if there is a protected queue.
        VkFence protectedFence;
    };

    VkResult create();

    // Sets mSurfaceFormat. Returns false if the surface is lost.
    bool selectSurfaceFormat();

    VkSemaphore createSemaphore() const;

    // Moves the current swapchain to mRetiredSwapchains.
    void retire();

    // Returns a fence that signals when all the previous submissions to the queue are done. Returns
    // null if the fence can't be submitted.
    VkFence submitFence(VkQueue queue) const;

    // Returns false on failure, in which case the queues might not be idle.
    bool waitForQueues() const;

    // Destroys the retired swapchains that are not in use anymore.
    void gcRetiredSwapchains();

    void destroyRetiredSwapchain(RetiredSwapchain const& retired);

    VkInstance mInstance;
    VkPhysicalDevice mPhysicalDevice;
    // This class takes ownership of the surface.
    VkSurfaceKHR mSurface;
    VkSwapchainKHR mSwapchain = VK_NULL_HANDLE;
    // The queue that renders to the swapchain if it is protected, null otherwise. Presenting always
    // uses mQueue.
    VkQueue const mProtectedQueue;
    VkExtent2D const mFallbackExtent;
    VkSemaphore mImageReady[IMAGE_READY_SEMAPHORE_COUNT] = {};
    uint32_t mCurrentImageReadyIndex = 0;
    // Whether an image was acquired and not presented yet.
    bool mImageAcquired = false;

    // Selected by the first call to create(), and again if the surface doesn't support it anymore.
    VkSurfaceFormatKHR mSurfaceFormat = {};

    std::vector<RetiredSwapchain> mRetiredSwapchains;
    // Number of images presented by mSwapchain.
    size_t mPresentCount = 0;

    bool const mUsesRGB = false;
    bool const mHasStencil = false;
    bool const mIsProtected = false;
    bool mSuboptimal = false;
    UTILS_UNUSED void* mNativeWindow = nullptr;

    uint32_t mArbitraryFrameId = 0;
    int64_t mPresentationTime = 0;
    mutable bool mSurfaceLost = false;

#ifdef __ANDROID__
    AndroidSwapChainHelper mImpl{};
#endif
};

struct VulkanPlatformHeadlessSwapChain : public VulkanPlatformSwapChainBase {
    static constexpr size_t const HEADLESS_SWAPCHAIN_SIZE = 2;

    VulkanPlatformHeadlessSwapChain(VulkanContext const& context, VkDevice device, VkQueue queue,
            VkExtent2D extent, uint64_t flags);

    ~VulkanPlatformHeadlessSwapChain() override;

    virtual VkResult acquire(VulkanPlatform::ImageSyncData* outImageSyncData) override;

    virtual VkResult present(uint32_t index, VkSemaphore finished) override;

    virtual VkResult recreate() override {
        PANIC_PRECONDITION("Should not be called");
        return VK_ERROR_UNKNOWN;
    }

    virtual bool hasResized() const override { return false; }

    virtual bool isProtected() const override { return false; }

    int setFrameRate(float frameRate,
            Platform::FrameRateCompatibility compatibility,
            Platform::ChangeFrameRateStrategy strategy) const override;

protected:
    virtual void destroy() override;

private:
    uint32_t mCurrentIndex;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANSWAPCHAIN_IMPL_H
