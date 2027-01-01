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

#include <cstdint>
#include <unordered_map>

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
    struct CreatedImage {
        VkImage image = VK_NULL_HANDLE;
        bool isTransient = false;
    };

    virtual void destroy();

    CreatedImage createImage(VkExtent2D extent, VkFormat format, bool isProtected,
            bool isReadable = false);

    VulkanContext const& mContext;
    VkDevice mDevice;
    VkQueue mQueue;

    VulkanPlatform::SwapChainBundle mSwapChainBundle;
    std::unordered_map<VkImage, VkDeviceMemory> mMemory;
};

struct VulkanPlatformSurfaceSwapChain : public VulkanPlatformSwapChainBase {
    VulkanPlatformSurfaceSwapChain(VulkanContext const& context, VkPhysicalDevice physicalDevice,
            VkDevice device, VkQueue queue, VkInstance instance, VkSurfaceKHR surface,
            VkExtent2D fallbackExtent, void* nativeWindow, uint64_t flags,
            uint32_t desiredImageCount = 0);

    ~VulkanPlatformSurfaceSwapChain() override;

    static uint32_t selectSwapChainImageCount(uint32_t requestedImageCount, uint32_t minImageCount,
            uint32_t maxImageCount) noexcept;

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

    VkResult create();

    VkInstance mInstance;
    VkPhysicalDevice mPhysicalDevice;
    // This class takes ownership of the surface.
    VkSurfaceKHR mSurface;
    VkSwapchainKHR mSwapchain = VK_NULL_HANDLE;
    VkExtent2D const mFallbackExtent;
    VkSemaphore mImageReady[IMAGE_READY_SEMAPHORE_COUNT];
    uint32_t mCurrentImageReadyIndex;

    bool const mUsesRGB = false;
    bool const mHasStencil = false;
    bool const mIsProtected = false;
    bool const mIsReadable = false;
    uint32_t const mDesiredImageCount = 0;
    bool mSuboptimal;
    UTILS_UNUSED void* mNativeWindow = nullptr;

    uint32_t mArbitraryFrameId = 0;
    int64_t mPresentationTime = 0;
    mutable bool mSurfaceLost = false;

#ifdef __ANDROID__
    AndroidSwapChainHelper mImpl{};
#endif
};

struct VulkanPlatformHeadlessSwapChain : public VulkanPlatformSwapChainBase {
    static constexpr size_t const HEADLESS_SWAPCHAIN_SIZE = 1;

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
