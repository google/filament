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

#include "VulkanAsyncHandles.h"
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
      mProvidesAcquireSemaphore(!mHeadless),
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
    // we're about to destroy. This includes waiting on the semaphore of an image that was acquired
    // but not rendered to.
    mCommands->flushWithDependencies();
    mCommands->wait();
    mCommands->removeDependencies(this);

    // Actual destruction is deferred to ResourceManager::gc(). Command buffers may still hold
    // references to mFramebuffers, so the image views in mColors and mDepth may be destroyed
    // first; Vulkan permits this once GPU work has finished and the framebuffers are unused.
    mFramebuffers.clear();
    mColors = {};
    mDepth = {};
    for (auto& semaphore : mFinishedDrawing) {
        releaseFinishedDrawing(semaphore);
    }
    mFinishedDrawing.clear();
    mPlatform->destroy(swapChain);
}

void VulkanSwapChain::releaseFinishedDrawing(
        fvkmemory::resource_ptr<VulkanSemaphore>& semaphore) {
    // Vulkan does not tell when the presentation has waited on the semaphore. It has once its image
    // is acquired again, but this is only known for certain after the wait on the semaphore passed
    // to vkAcquireNextImageKHR() has completed. That wait is part of the next submission.
    if (semaphore) {
        mCommands->retainSemaphore(semaphore);
        semaphore = {};
    }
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

    for (auto& semaphore : mFinishedDrawing) {
        releaseFinishedDrawing(semaphore);
    }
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
        mColors[mCurrentSwapIndex]->transitionLayout(&commands, subresources, VulkanLayout::PRESENT);
    }

    // If nothing was rendered to the image, then this only waits until it is available.
    mCommands->flushWithDependencies();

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
        if (!mProvidesAcquireSemaphore) {
            mPlatformSemaphoreFences.push_back(mCommands->getMostRecentFenceStatus());
        }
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

bool VulkanSwapChain::limitPlatformSemaphoresInFlight() {
    auto& fences = mPlatformSemaphoreFences;
    while (!fences.empty()) {
        if (fences.front()->getStatus() == VK_NOT_READY) {
            if (fences.size() < MAX_PLATFORM_SEMAPHORES_IN_FLIGHT) {
                break;
            }
            // The status is shared with the fences of the client, which can be canceled.
            if (UTILS_UNLIKELY(!fences.front()->waitForCompletion(mPlatform->getDevice()))) {
                return false;
            }
        }
        fences.pop_front();
    }
    return true;
}

void VulkanSwapChain::waitForImage(VulkanPlatform::ImageSyncData const& imageSyncData,
        fvkmemory::resource_ptr<VulkanSemaphore>& acquireSemaphore,
        VkPipelineStageFlags waitStage) {
    VkSemaphore const imageReadySemaphore = imageSyncData.imageReadySemaphore;
    void const* owner = this;
    if (acquireSemaphore) {
        // If the platform returned another semaphore, then it manages its own, so stop providing
        // them. It may still have waited on this one in a submission of its own, which completes
        // before our next one.
        mProvidesAcquireSemaphore = imageReadySemaphore == acquireSemaphore->getVkSemaphore();
        if (mProvidesAcquireSemaphore) {
            owner = nullptr;
        }
        mCommands->retainSemaphore(acquireSemaphore);
        acquireSemaphore = {};
    }
    if (imageReadySemaphore != VK_NULL_HANDLE) {
        mCommands->injectDependency(imageReadySemaphore, waitStage, owner);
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

    if (UTILS_UNLIKELY(!limitPlatformSemaphoresInFlight())) {
        return { false, swapchainRecreated };
    }

    // Check if the surface has resized; if so, we need to recreate a swapchain, which is done in
    // the while loop.
    if (mPlatform->hasResized(swapChain) || mNeedsRecreate) {
        // This indicates a surface size change and a need to recreate swapchain.
        result = VK_ERROR_OUT_OF_DATE_KHR;
    }

    VulkanPlatform::ImageSyncData imageSyncData;
    fvkmemory::resource_ptr<VulkanSemaphore> acquireSemaphore;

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

            // Calling flush multiple times is ok, since it's no-op if not recording. If an image
            // was acquired and then abandoned, then its semaphore must be waited on before the
            // swapchain is destroyed.
            if (mFlushAndWaitOnResize || mCommands->hasInjectedDependencies()) {
                mCommands->flushWithDependencies();
                mCommands->wait();
                if (UTILS_UNLIKELY(mCommands->hasInjectedDependencies())) {
                    // The submission failed, so there may still be an operation pending on a
                    // semaphore that recreate() would destroy. Try again with the next frame.
                    mNeedsRecreate = true;
                    break;
                }
            }
            if (UTILS_LIKELY(mPlatform->recreate(swapChain) == VK_SUCCESS)) {
                mNeedsRecreate = false;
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
        imageSyncData = {};
        if (mProvidesAcquireSemaphore) {
            if (!acquireSemaphore) {
                acquireSemaphore = mCommands->acquireSemaphore();
            }
            imageSyncData.backendSemaphore = acquireSemaphore->getVkSemaphore();
        }
        result = mPlatform->acquire(swapChain, &imageSyncData);
        if (result == VK_SUBOPTIMAL_KHR) {
            // Unlike an error, this did acquire an image and signals its semaphore. The image is
            // not used, so there is no work to hold back, but something must wait on the semaphore
            // before it can be signaled again or destroyed.
            waitForImage(imageSyncData, acquireSemaphore, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
            mNeedsRecreate = true;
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
    releaseFinishedDrawing(mFinishedDrawing[mCurrentSwapIndex]);
    waitForImage(imageSyncData, acquireSemaphore, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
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
