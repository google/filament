/*
 * Copyright (C) 2021 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANSWAPCHAIN_H
#define TNT_FILAMENT_BACKEND_VULKANSWAPCHAIN_H

#include "DriverBase.h"
#include "VulkanConstants.h"
#include "VulkanContext.h"
#include "VulkanTexture.h"

#include "vulkan/memory/Resource.h"

#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <utils/FixedCapacityVector.h>

#include <deque>
#include <memory>

using namespace bluevk;

namespace filament::backend {

class VulkanCommands;
struct VulkanCmdFence;
struct VulkanFramebuffer;
struct VulkanSemaphore;

// A wrapper around the platform implementation of swapchain.
struct VulkanSwapChain : public HwSwapChain, fvkmemory::Resource {
    VulkanSwapChain(VulkanPlatform* platform, VulkanContext const& context,
            fvkmemory::ResourceManager* resourceManager, VmaAllocator allocator,
            VulkanCommands* commands, VulkanStagePool& stagePool, void* nativeWindow,
            uint64_t flags, VkExtent2D extent = {0, 0});

    ~VulkanSwapChain();

    void present(DriverBase& driver);

    // Acquire a new image from the swapchain. Returns a pair:
    //   1. whether an acquire is successful.
    //   2. whether the backing images have changed (due to resize or other factors).
    std::pair<bool, bool> acquire();

    fvkmemory::resource_ptr<VulkanTexture> getCurrentColor() const noexcept {
        uint32_t const imageIndex = mCurrentSwapIndex;
        FILAMENT_CHECK_PRECONDITION(
            imageIndex != VulkanPlatform::ImageSyncData::INVALID_IMAGE_INDEX);
        return mColors[imageIndex];
    }

    inline fvkmemory::resource_ptr<VulkanTexture> getDepth() const noexcept {
        return mDepth;
    }

    inline bool isFirstRenderPass() const noexcept {
        return mIsFirstRenderPass;
    }

    inline void markFirstRenderPass() noexcept {
        mIsFirstRenderPass = false;
    }

    inline VkExtent2D getExtent() noexcept {
        return mExtent;
    }

    inline bool isProtected() noexcept {
        return mPlatform->isProtected(swapChain);
    }

    inline void setFrameScheduledCallback(CallbackHandler* handler,
            FrameScheduledCallback&& callback) noexcept {
        if (!callback) {
            mFrameScheduled.handler = nullptr;
            mFrameScheduled.callback.reset();
            return;
        }
        mFrameScheduled.handler = handler;
        mFrameScheduled.callback = std::make_shared<FrameScheduledCallback>(std::move(callback));
    }

    // Returns the framebuffer for the current swapchain image, or a null pointer if none has been
    // set yet.
    fvkmemory::resource_ptr<VulkanFramebuffer> getCurrentFramebuffer() const noexcept;

    // Sets the framebuffer for the current swapchain image. The swapchain keeps the framebuffer
    // until the backing images change or the swapchain is destroyed.
    void setCurrentFramebuffer(fvkmemory::resource_ptr<VulkanFramebuffer> framebuffer) noexcept;

private:
    // Platforms that manage semaphores of their own typically use a fixed number of them in turn,
    // like VulkanPlatformSurfaceSwapChain does with FVK_MAX_COMMAND_BUFFERS of them. This is the
    // number of frames in flight after which we wait for the oldest one, so that its semaphore can
    // be used again. It is lower than the number of semaphores because an image can be acquired
    // without being presented. In practice, acquiring an image already limits the number of frames
    // in flight to far less than this.
    static constexpr size_t MAX_PLATFORM_SEMAPHORES_IN_FLIGHT = FVK_MAX_COMMAND_BUFFERS / 2;

    void update();

    // Hands a semaphore that was used for a presentation back to the pool.
    void releaseFinishedDrawing(fvkmemory::resource_ptr<VulkanSemaphore>& semaphore);

    // Makes the next submission wait until the image that the platform acquired is available.
    void waitForImage(VulkanPlatform::ImageSyncData const& imageSyncData,
            fvkmemory::resource_ptr<VulkanSemaphore>& acquireSemaphore,
            VkPipelineStageFlags waitStage);

    // Waits until the platform can use its next semaphore. Returns false if this could not wait, in
    // which case no image must be acquired.
    bool limitPlatformSemaphoresInFlight();

    VulkanPlatform* mPlatform;
    VulkanContext const& mContext;
    fvkmemory::ResourceManager* mResourceManager;
    VulkanCommands* mCommands;
    VmaAllocator mAllocator;
    VulkanStagePool& mStagePool;
    bool const mHeadless;
    bool const mFlushAndWaitOnResize;
    bool const mTransitionSwapChainImageLayoutForPresent;
    // Whether to provide the platform with the semaphores that signal that an image is ready.
    bool mProvidesAcquireSemaphore;
    // Whether an image was abandoned, or the swapchain could not be recreated yet. Images can only
    // be given back by presenting them or by recreating the swapchain.
    bool mNeedsRecreate = false;
    // The frames in flight that wait on a semaphore of the platform, oldest first.
    std::deque<std::shared_ptr<VulkanCmdFence>> mPlatformSemaphoreFences;

    // These fields store a callback to notify the client that Filament is commiting a frame.
    struct {
        CallbackHandler* handler = nullptr;
        std::shared_ptr<FrameScheduledCallback> callback;
    } mFrameScheduled;

    // We create VulkanTextures based on VkImages. VulkanTexture has facilities for doing layout
    // transitions, which are useful here.
    utils::FixedCapacityVector<fvkmemory::resource_ptr<VulkanTexture>> mColors;
    utils::FixedCapacityVector<fvkmemory::resource_ptr<VulkanSemaphore>> mFinishedDrawing;

    // One framebuffer per swapchain image, created lazily. These are owned by the swapchain rather
    // than VulkanFboCache so that they are never evicted. A single framebuffer is reused for every
    // render pass on its image, which is valid because those render passes are all compatible:
    // the swapchain fixes the attachments, and swapchain render passes have no subpasses.
    utils::FixedCapacityVector<fvkmemory::resource_ptr<VulkanFramebuffer>> mFramebuffers;
    fvkmemory::resource_ptr<VulkanTexture> mDepth;
    VkExtent2D mExtent;
    uint32_t mLayerCount;
    uint32_t mCurrentSwapIndex;
    bool mAcquired;
    bool mIsFirstRenderPass;
};


}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANSWAPCHAIN_H
