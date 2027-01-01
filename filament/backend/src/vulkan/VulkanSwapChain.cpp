/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include "VulkanSwapChain.h"

#include "VulkanCommands.h"
#include "VulkanHandles.h"
#include "VulkanTexture.h"

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Panic.h>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

VulkanSwapChain::VulkanSwapChain(VulkanPlatform* platform, VulkanContext const& context,
        fvkmemory::ResourceManager* resourceManager, VmaAllocator allocator,
        VulkanCommands* commands, VulkanStagePool& stagePool, void* nativeWindow, uint64_t flags,
        VkExtent2D extent)
    : mPlatform(platform),
      mContext(context),
      mResourceManager(resourceManager),
      mCommands(commands),
      mAllocator(allocator),
      mStagePool(stagePool),
      mHeadless(extent.width != 0 && extent.height != 0 && !nativeWindow),
      mFlushAndWaitOnResize(platform->getCustomization().flushAndWaitOnWindowResize),
      mTransitionSwapChainImageLayoutForPresent(
              platform->getCustomization().transitionSwapChainImageLayoutForPresent),
      mLayerCount(1),
      mCurrentSwapIndex(0),
      mAcquired(false),
      mIsFirstRenderPass(true) {
    swapChain = mPlatform->createSwapChain(nativeWindow, flags, extent);
    FILAMENT_CHECK_POSTCONDITION(swapChain) << "Unable to create swapchain";

    update();
}

VulkanSwapChain::~VulkanSwapChain() {
    // Must wait for the inflight command buffers to finish since they might contain the images
    // we're about to destroy.
    mCommands->flush();
    mCommands->wait();

    // Actual destruction is deferred to ResourceManager::gc(). Command buffers may still hold
    // references to mFramebuffers, so the image views in mColors and mDepth may be destroyed
    // first; Vulkan permits this once GPU work has finished and the framebuffers are unused.
    mFramebuffers.clear();
    mColors = {};
    mDepth = {};
    for (auto& semaphore : mFinishedDrawing) {
        semaphore = {};
    }
    mFinishedDrawing.clear();
    mPlatform->destroy(swapChain);
}

void VulkanSwapChain::update() {
    // Drop the framebuffers for the old images so they are not reused; new ones are created
    // lazily. As in the destructor, deferred destruction order relative to mColors and mDepth
    // does not matter.
    mFramebuffers.clear();
    mColors.clear();

    auto const bundle = mPlatform->getSwapChainBundle(swapChain);
    size_t const swapChainCount = bundle.colors.size();
    mColors.reserve(bundle.colors.size());
    VkDevice const device = mPlatform->getDevice();

    mFramebuffers.reserve(swapChainCount);
    mFramebuffers.resize(swapChainCount);

    mFinishedDrawing.clear();
    mFinishedDrawing.reserve(swapChainCount);
    mFinishedDrawing.resize(swapChainCount);
    for (size_t i = 0; i < swapChainCount; ++i) {
        mFinishedDrawing[i] = {};
    }

    TextureUsage depthUsage = TextureUsage::DEPTH_ATTACHMENT;
    TextureUsage colorUsage = TextureUsage::COLOR_ATTACHMENT;
    if (bundle.isProtected) {
        depthUsage |= TextureUsage::PROTECTED;
        colorUsage |= TextureUsage::PROTECTED;
    }

    for (auto const color: bundle.colors) {
        auto colorTexture = fvkmemory::resource_ptr<VulkanTexture>::construct(mResourceManager,
                mContext, device, mAllocator, mResourceManager, mCommands, color, VK_NULL_HANDLE,
                bundle.colorFormat, VK_NULL_HANDLE /*ycrcb */, VK_NULL_HANDLE, VK_NULL_HANDLE,
                Platform::ExternalImageHandle(),
                /*levels=*/1, /*samples=*/1, bundle.extent.width, bundle.extent.height,
                bundle.layerCount, colorUsage, mStagePool);
        mColors.push_back(colorTexture);
    }

    if (bundle.depth != VK_NULL_HANDLE) {
        mDepth = fvkmemory::resource_ptr<VulkanTexture>::construct(mResourceManager, mContext,
                device, mAllocator, mResourceManager, mCommands, bundle.depth, VK_NULL_HANDLE,
                bundle.depthFormat, VK_NULL_HANDLE /*ycrcb */, VK_NULL_HANDLE, VK_NULL_HANDLE,
                Platform::ExternalImageHandle(), /*levels=*/1, /*samples=*/1, bundle.extent.width,
                bundle.extent.height, bundle.layerCount, depthUsage, mStagePool);
    } else {
        mDepth = {};
    }

    mExtent = bundle.extent;
    mLayerCount = bundle.layerCount;
}

void VulkanSwapChain::present(DriverBase& driver) {
    // The last acquire failed, so just skip presenting.
    if (!mAcquired) {
        return;
    }

    VkImageSubresourceRange const subresources{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = mLayerCount,
    };
    if (!mHeadless && mTransitionSwapChainImageLayoutForPresent) {
        VulkanCommandBuffer& commands = mCommands->get();
        // Pass COLOR_ATTACHMENT_OUTPUT_BIT as minSrcStage so UNDEFINED -> PRESENT (e.g. early
        // acquire followed by commit with no swapchain render pass) chains with imageReadySemaphore.
        mColors[mCurrentSwapIndex]->transitionLayout(&commands, subresources, VulkanLayout::PRESENT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }

    mCommands->flush();

    // We only present if it is not headless. No-op for headless.
    if (!mHeadless) {
        auto finishedDrawing = mCommands->acquireFinishedSignal();
        if (UTILS_UNLIKELY(!finishedDrawing)) {
            // Queue submission failed (e.g. OOM or VK_ERROR_DEVICE_LOST), so neither the layout
            // transition nor the acquire-semaphore wait ran on the GPU. Leave mAcquired true so
            // the next frame reuses this acquired swapchain image and its preserved acquire
            // semaphore without presenting an un-transitioned image or dereferencing null.
            mColors[mCurrentSwapIndex]->setLayout(subresources, VulkanLayout::UNDEFINED);
            if (mFrameScheduled.callback) {
                driver.scheduleCallback(mFrameScheduled.handler,
                        [callback = mFrameScheduled.callback]() {
                            PresentCallable noop =
                                    PresentCallable(PresentCallable::noopPresent, nullptr);
                            callback->operator()(noop);
                        });
            }
            return;
        }
        mFinishedDrawing[mCurrentSwapIndex] = finishedDrawing;
        VkResult const result =
                mPlatform->present(swapChain, mCurrentSwapIndex, finishedDrawing->getVkSemaphore());
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ||
                result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR)
                << "Cannot present in swapchain. error=" << static_cast<int32_t>(result);
    }

    // We presented the last acquired buffer.
    mAcquired = false;
    mIsFirstRenderPass = true;

    if (mFrameScheduled.callback) {
        driver.scheduleCallback(mFrameScheduled.handler,
                [callback = mFrameScheduled.callback]() {
                    PresentCallable noop = PresentCallable(PresentCallable::noopPresent, nullptr);
                    callback->operator()(noop);
                });
    }
}

std::pair<bool, bool> VulkanSwapChain::acquire() {
    // Indicates whether the backing swapchain has changed (and might invalidate state that refers
    // to the old images).
    bool swapchainRecreated = false;

    // Final result of the call to acquire a swapchain image.
    VkResult result = VK_NOT_READY;

    // It's ok to call acquire multiple times due to it being linked to Driver::makeCurrent(). If a
    // valid swapchain has already been acquired, then this method is no-op.
    if (mAcquired) {
        return { mAcquired, swapchainRecreated };
    }

    // Check if the surface has resized; if so, we need to recreate a swapchain, which is done in
    // the while loop.
    if (mPlatform->hasResized(swapChain)) {
        // This indicates a surface size change and a need to recreate swapchain.
        result = VK_ERROR_OUT_OF_DATE_KHR;
    }

    VulkanPlatform::ImageSyncData imageSyncData;

    // Following is written as a loop to cover a few cases:
    //   - If resize is true from hasResized() above, then result == VK_ERROR_OUT_OF_DATE_KHR.
    //     And we will first recreate the swapchain before acquiring (on tryCount == 0).
    //   - If resize is not true, then just try to acquire (on tryCount == 0)
    //       - If the acquire succeeds, then result == VK_SUCCESS, break loop
    //       - if acquire fails and result = VK_SUBOPTIMAL_KHR or VK_ERROR_OUT_OF_DATE_KHR
    //         (on tryCount == 1), then
    //           - recreate swapchain and try to acquire again (on tryCount == 1).

    for (uint8_t tryCount = 0; result != VK_SUCCESS && tryCount < 2; tryCount++) {
        if (result == VK_SUBOPTIMAL_KHR || result == VK_ERROR_OUT_OF_DATE_KHR) {
            // Following recreates the swapchain

            // Calling flush multiple times is ok, since it's no-op if not recording.
            if (mFlushAndWaitOnResize) {
                mCommands->flush();
                mCommands->wait();
            }
            if (UTILS_LIKELY(mPlatform->recreate(swapChain) == VK_SUCCESS)) {
                update();
                swapchainRecreated = true;
            } else {
                // We failed to create the swapchain. We'll wait for the swapchain to be recreated.
                // Note that this is different from the resize case.  If we're here then probably
                // the backing *surface* is in a bad state, and *this* handle needs to be destroyed
                // and recreated from the client side.
                //
                // Break here because we shouldn't attempt to acquire if we don't even have a
                // swapchain.
                break;
            }
        }
        if (mCommands->isRecording()) {
            result = mPlatform->tryAcquire(swapChain, &imageSyncData);
            if (result == VK_TIMEOUT || result == VK_NOT_READY) {
                // Submit recorded offscreen passes before blocking on display back-pressure so the
                // GPU can execute them while we wait for the next swapchain image.
                mCommands->flush();
                result = mPlatform->acquire(swapChain, &imageSyncData);
            }
        } else {
            result = mPlatform->acquire(swapChain, &imageSyncData);
        }
    }

    if (result != VK_SUCCESS) {
        // We just don't set mAcquired here so the next present will just skip.
        FVK_LOGD << "Failed to acquire next image in the swapchain result=" << (int) result;
        return { false, swapchainRecreated };
    }

    // At this point acquiring the next swapchain image has succeeded

    mCurrentSwapIndex = imageSyncData.imageIndex;
    assert_invariant(mCurrentSwapIndex < mFinishedDrawing.size());
    mFinishedDrawing[mCurrentSwapIndex] = {};

    if (imageSyncData.imageReadySemaphore != VK_NULL_HANDLE) {
        mCommands->injectDependency(imageSyncData.imageReadySemaphore,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    }
    mAcquired = true;

    return { true, swapchainRecreated };
}

fvkmemory::resource_ptr<VulkanFramebuffer> VulkanSwapChain::getCurrentFramebuffer() const noexcept {
    assert_invariant(mCurrentSwapIndex < mFramebuffers.size());
    return mFramebuffers[mCurrentSwapIndex];
}

void VulkanSwapChain::setCurrentFramebuffer(
        fvkmemory::resource_ptr<VulkanFramebuffer> framebuffer) noexcept {
    assert_invariant(mCurrentSwapIndex < mFramebuffers.size());
    mFramebuffers[mCurrentSwapIndex] = framebuffer;
}

}// namespace filament::backend
