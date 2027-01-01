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

#include "VulkanReadPixels.h"

#include "DataReshaper.h"
#include "VulkanCommands.h"
#include "VulkanContext.h"
#include "VulkanHandles.h"
#include "VulkanTexture.h"

#include "vulkan/utils/Conversion.h"  // getComponentType()
#include "vulkan/utils/Image.h"
#include "vulkan/utils/RefCountedHandleCache.h"

#include <utils/compiler.h>
#include <utils/Log.h>
#include <utils/Mutex.h>
#include <utils/Panic.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>

using namespace bluevk;

namespace filament::backend {

namespace {
// Threshold above which readback staging buffers request dedicated VkDeviceMemory so eviction
// immediately returns large allocations to the driver instead of stranding an empty VMA block.
constexpr VkDeviceSize LARGE_READBACK_THRESHOLD = 1024u * 1024u;
} // namespace

VulkanReadPixels::VulkanReadPixels(VkDevice device, VmaAllocator allocator,
        VulkanContext const& context, VkQueue graphicsQueue,
        uint32_t const graphicsQueueFamilyIndex, CleanUpPbdFunction&& cleanUpPbdFunc)
        : mDevice(device),
          mAllocator(allocator),
          mContext(context),
          mQueue(graphicsQueue),
          mGraphicsQueueFamilyIndex(graphicsQueueFamilyIndex),
          mCleanUpPbd(std::move(cleanUpPbdFunc)) {}

void VulkanReadPixels::terminate() noexcept {
    assert_invariant(mDevice != VK_NULL_HANDLE);
    if (!isActive()) {
        return;
    }

    // The handler thread must be done with the requests' resources before we can destroy them and
    // the pool the command buffers were allocated from.
    if (mTaskHandler) {
        mTaskHandler->shutdown();
        mTaskHandler.reset();
    }
    evictAll();
    // Every task retired its request above, so evictAll() collected all of them. Anything left
    // would outlive the ResourceManager and release its image reference far too late.
    assert_invariant(mInFlightRequests.empty());

    vkDestroyCommandPool(mDevice, mCommandPool, VKALLOC);
    mCommandPool = VK_NULL_HANDLE;
    mDevice = VK_NULL_HANDLE;
    mAllocator = VK_NULL_HANDLE;
}

void VulkanReadPixels::destroyStagingBuffer(StagingBuffer const& staging) noexcept {
    if (staging.buffer != VK_NULL_HANDLE) {
        vmaDestroyBuffer(mAllocator, staging.buffer, staging.allocation);
    }
}

VulkanReadPixels::StagingBuffer VulkanReadPixels::acquireStagingBuffer(
        VkDeviceSize const requiredSize) {
    // Cap reuse slack at 2x so a one-off large readback is not pinned by smaller recurring ones,
    // and prefer the most recently released candidate (MRU) so surplus buffers from a burst sit
    // idle until gcFrame() evicts them.
    VkDeviceSize const maxCapacity = requiredSize <= std::numeric_limits<VkDeviceSize>::max() / 2
            ? requiredSize * 2
            : std::numeric_limits<VkDeviceSize>::max();

    size_t bestIndex = mFreeBuffers.size();
    for (size_t i = 0; i < mFreeBuffers.size(); ++i) {
        IdleStagingBuffer const& entry = mFreeBuffers[i];
        VkDeviceSize const cap = entry.buffer.capacity;
        if (cap < requiredSize || cap > maxCapacity) {
            continue;
        }
        if (bestIndex == mFreeBuffers.size() ||
                entry.lastUsedFrame > mFreeBuffers[bestIndex].lastUsedFrame ||
                (entry.lastUsedFrame == mFreeBuffers[bestIndex].lastUsedFrame &&
                        cap < mFreeBuffers[bestIndex].buffer.capacity)) {
            bestIndex = i;
        }
    }

    if (bestIndex < mFreeBuffers.size()) {
        StagingBuffer const reused = mFreeBuffers[bestIndex].buffer;
        mFreeBuffers[bestIndex] = mFreeBuffers.back();
        mFreeBuffers.pop_back();
        return reused;
    }

    VkBufferCreateInfo const bufferInfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = requiredSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VmaAllocationCreateInfo allocInfo = {
        .flags = VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_MAPPED_BIT |
                (requiredSize > LARGE_READBACK_THRESHOLD
                                ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT
                                : 0)),
        .usage = VMA_MEMORY_USAGE_UNKNOWN,
        .requiredFlags =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        .preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VmaAllocationInfo outInfo = {};
    VkResult result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &allocation,
            &outInfo);
    if (result != VK_SUCCESS && (allocInfo.flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)) {
        allocInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT;
        result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &allocation,
                &outInfo);
    }
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS && outInfo.pMappedData != nullptr)
            << "VulkanReadPixels: unable to allocate staging buffer error="
            << static_cast<int32_t>(result);

    VkMemoryPropertyFlags memFlags = 0;
    vmaGetAllocationMemoryProperties(mAllocator, allocation, &memFlags);
    bool const hostCached = (memFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    if (!hostCached) {
        FVK_LOGW << "readPixels: VK_MEMORY_PROPERTY_HOST_CACHED_BIT is not available; "
                    "reshaping through a cached bounce copy";
    }

    return StagingBuffer{
        .buffer = buffer,
        .allocation = allocation,
        .mapped = outInfo.pMappedData,
        .capacity = requiredSize,
        .hostCached = hostCached,
    };
}

VkCommandBuffer VulkanReadPixels::acquireCommandBuffer() {
    while (!mFreeCmdBuffers.empty()) {
        VkCommandBuffer const cmdbuffer =
                fvkutils::fromHandleKey<VkCommandBuffer>(mFreeCmdBuffers.back().handle);
        mFreeCmdBuffers.pop_back();
        if (UTILS_LIKELY(vkResetCommandBuffer(cmdbuffer, 0) == VK_SUCCESS)) {
            return cmdbuffer;
        }
        vkFreeCommandBuffers(mDevice, mCommandPool, 1, &cmdbuffer);
    }

    VkCommandBuffer cmdbuffer = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo const allocateInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = mCommandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkResult const result = vkAllocateCommandBuffers(mDevice, &allocateInfo, &cmdbuffer);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "VulkanReadPixels: unable to allocate command buffer error="
            << static_cast<int32_t>(result);
    return cmdbuffer;
}

VkFence VulkanReadPixels::acquireFence() {
    if (!mFreeFences.empty()) {
        VkFence const fence = fvkutils::fromHandleKey<VkFence>(mFreeFences.back().handle);
        mFreeFences.pop_back();
        return fence;
    }

    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo const fenceCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    VkResult const result = vkCreateFence(mDevice, &fenceCreateInfo, VKALLOC, &fence);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "VulkanReadPixels: unable to create fence error="
            << static_cast<int32_t>(result);
    return fence;
}

void VulkanReadPixels::retire(VkFence const fence, bool const reusable) {
    utils::LockGuard const lock(mRetiredFencesMutex);
    mRetiredFences.push_back({ fence, reusable });
}

void VulkanReadPixels::gc() {
    // This is called every tick, so keep the no-readPixels case to a single branch.
    if (UTILS_LIKELY(!isActive())) {
        return;
    }

    std::vector<RetiredFence> retired;
    {
        utils::LockGuard const lock(mRetiredFencesMutex);
        if (mRetiredFences.empty()) {
            return;
        }
        std::swap(retired, mRetiredFences);
    }
    // Collect without the lock held; the handler thread must not have to wait on us.
    for (RetiredFence const& entry: retired) {
        auto const pos = std::find_if(mInFlightRequests.begin(), mInFlightRequests.end(),
                [fence = entry.fence](Request const& request) { return request.fence == fence; });
        // A retired fence always belongs to a request we are still holding.
        assert_invariant(pos != mInFlightRequests.end());
        if (UTILS_UNLIKELY(pos == mInFlightRequests.end())) {
            continue;
        }
        if (UTILS_LIKELY(entry.reusable && vkResetFences(mDevice, 1, &pos->fence) == VK_SUCCESS)) {
            mFreeBuffers.push_back({ pos->staging, mCurrentFrame });
            mFreeCmdBuffers.push_back({ fvkutils::toHandleKey(pos->cmdbuffer), mCurrentFrame });
            mFreeFences.push_back({ fvkutils::toHandleKey(pos->fence), mCurrentFrame });
        } else {
            destroyStagingBuffer(pos->staging);
            vkDestroyFence(mDevice, pos->fence, VKALLOC);
            vkFreeCommandBuffers(mDevice, mCommandPool, 1, &pos->cmdbuffer);
        }
        // This releases our reference to the source image, possibly destroying the VkImage. It is
        // only safe here because the handler thread waited on the fence before retiring, so the
        // copy we recorded is known to have completed.
        mInFlightRequests.erase(pos);
    }
}

void VulkanReadPixels::gcFrame() noexcept {
    if (UTILS_LIKELY(!isActive())) {
        return;
    }
    gc();

    if (++mCurrentFrame <= TIME_BEFORE_EVICTION) {
        return;
    }
    uint64_t const evictionTime = mCurrentFrame - TIME_BEFORE_EVICTION;

    size_t write = 0;
    for (size_t i = 0; i < mFreeBuffers.size(); ++i) {
        if (mFreeBuffers[i].lastUsedFrame < evictionTime) {
            destroyStagingBuffer(mFreeBuffers[i].buffer);
        } else {
            if (write != i) {
                mFreeBuffers[write] = mFreeBuffers[i];
            }
            ++write;
        }
    }
    mFreeBuffers.erase(mFreeBuffers.begin() + write, mFreeBuffers.end());

    write = 0;
    for (size_t i = 0; i < mFreeCmdBuffers.size(); ++i) {
        if (mFreeCmdBuffers[i].lastUsedFrame < evictionTime) {
            VkCommandBuffer const cmdbuffer =
                    fvkutils::fromHandleKey<VkCommandBuffer>(mFreeCmdBuffers[i].handle);
            vkFreeCommandBuffers(mDevice, mCommandPool, 1, &cmdbuffer);
        } else {
            if (write != i) {
                mFreeCmdBuffers[write] = mFreeCmdBuffers[i];
            }
            ++write;
        }
    }
    mFreeCmdBuffers.erase(mFreeCmdBuffers.begin() + write, mFreeCmdBuffers.end());

    write = 0;
    for (size_t i = 0; i < mFreeFences.size(); ++i) {
        if (mFreeFences[i].lastUsedFrame < evictionTime) {
            VkFence const fence = fvkutils::fromHandleKey<VkFence>(mFreeFences[i].handle);
            vkDestroyFence(mDevice, fence, VKALLOC);
        } else {
            if (write != i) {
                mFreeFences[write] = mFreeFences[i];
            }
            ++write;
        }
    }
    mFreeFences.erase(mFreeFences.begin() + write, mFreeFences.end());
}

void VulkanReadPixels::evictAll() noexcept {
    if (!isActive()) {
        return;
    }
    gc();

    for (IdleStagingBuffer const& entry: mFreeBuffers) {
        destroyStagingBuffer(entry.buffer);
    }
    mFreeBuffers.clear();

    for (IdleHandle const& entry: mFreeCmdBuffers) {
        VkCommandBuffer const cmdbuffer = fvkutils::fromHandleKey<VkCommandBuffer>(entry.handle);
        vkFreeCommandBuffers(mDevice, mCommandPool, 1, &cmdbuffer);
    }
    mFreeCmdBuffers.clear();

    for (IdleHandle const& entry: mFreeFences) {
        VkFence const fence = fvkutils::fromHandleKey<VkFence>(entry.handle);
        vkDestroyFence(mDevice, fence, VKALLOC);
    }
    mFreeFences.clear();
}

void VulkanReadPixels::run(fvkmemory::resource_ptr<VulkanRenderTarget> srcTarget, uint32_t const x,
        uint32_t const y, uint32_t const width, uint32_t const height,
        PixelBufferDescriptor&& pbd) {
    bool const isDepthStencil = pbd.format == PixelDataFormat::DEPTH_COMPONENT ||
                         pbd.format == PixelDataFormat::DEPTH_STENCIL;
    VulkanAttachment const srcAttachment = isDepthStencil ? srcTarget->getDepthStencil() : srcTarget->getColor(0);
    run(srcAttachment.texture, srcAttachment.level, srcAttachment.layer, x, y, width, height,
            std::move(pbd));
}

void VulkanReadPixels::run(fvkmemory::resource_ptr<VulkanTexture> srcTexture, uint8_t level,
        uint16_t layer, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        PixelBufferDescriptor&& pbd) {
    assert_invariant(mDevice != VK_NULL_HANDLE);
    assert_invariant(srcTexture);

    // We always submit to the non-protected graphics queue (see mQueue), so the submission-order
    // guarantee we rely on below would not cover work recorded into VulkanCommands' protected pool,
    // which goes to a different queue. Reading back protected content is not something we support
    // (and defeats the purpose of protected memory), so we simply assume it never happens.
    assert_invariant(!srcTexture->getIsProtected());

    // Collect completed requests first so their staging buffer, command buffer, and fence are
    // available for reuse below.
    gc();

    VkDevice device = mDevice;

    if (!isActive()) {
        // First readPixels: create the command pool and start the handler thread.
        VkCommandPoolCreateInfo createInfo = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                     VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = mGraphicsQueueFamilyIndex,
        };
        vkCreateCommandPool(device, &createInfo, VKALLOC, &mCommandPool);
        mTaskHandler = std::make_unique<fvkutils::TaskHandler>();
    }
    assert_invariant(mTaskHandler);

    VkFormat const srcFormat = srcTexture->getVkFormat();
    VkImageAspectFlags const aspectMask = fvkutils::getImageAspect(srcFormat);

    bool const swizzle
            = srcFormat == VK_FORMAT_B8G8R8A8_UNORM || srcFormat == VK_FORMAT_B8G8R8A8_SRGB;

    bool const isDepth =
            (aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) || (aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT);

    VkImageAspectFlags copyAspect = aspectMask;
    if (isDepth) {
        // If the user requested DEPTH_COMPONENT or DEPTH_STENCIL, we only extract the depth aspect
        // since Vulkan cannot copy interleaved depth/stencil data into a buffer via vkCmdCopyImageToBuffer.
        copyAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    }

    uint32_t componentCount = fvkutils::getComponentCount(srcFormat);
    PixelDataType componentType = fvkutils::getComponentType(srcFormat);

    if (isDepth) {
        // When extracting depth or stencil, Vulkan returns tightly packed 1-component data.
        componentCount = 1;
        if (srcFormat == VK_FORMAT_D16_UNORM) {
            componentType = PixelDataType::USHORT;
        } else if (copyAspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
            componentType = PixelDataType::UBYTE;
        } else {
            componentType =
                    (srcFormat == VK_FORMAT_D32_SFLOAT || srcFormat == VK_FORMAT_D32_SFLOAT_S8_UINT)
                            ? PixelDataType::FLOAT
                            : PixelDataType::UINT;
        }
    }

    uint32_t bpp = 0;
    switch (componentType) {
        case PixelDataType::UBYTE:
        case PixelDataType::BYTE:
            bpp = 1;
            break;
        case PixelDataType::USHORT:
        case PixelDataType::SHORT:
        case PixelDataType::HALF:
        case PixelDataType::USHORT_565:
            bpp = 2;
            break;
        case PixelDataType::UINT:
        case PixelDataType::INT:
        case PixelDataType::FLOAT:
        case PixelDataType::UINT_10F_11F_11F_REV:
        case PixelDataType::UINT_2_10_10_10_REV:
            bpp = 4;
            break;
        case PixelDataType::COMPRESSED:
            bpp = 1; // Note: Compressed formats aren't fully supported for readPixels.
            break;
    }
    if (componentType != PixelDataType::UINT_10F_11F_11F_REV &&
        componentType != PixelDataType::USHORT_565 &&
        componentType != PixelDataType::UINT_2_10_10_10_REV &&
        componentType != PixelDataType::COMPRESSED) {
        bpp *= componentCount;
    }

    uint32_t const samples = srcTexture->samples > 1 ? srcTexture->samples : 1;

    // Use a pooled, persistently mapped VkBuffer as the staging area for readback.
    // Using a buffer instead of a linearly tiled VkImage unifies the readback path and avoids
    // driver/validation layer issues since some implementations strictly prohibit linear tiling
    // for certain formats (such as depth/stencil).
    VkDeviceSize const stagingSize = VkDeviceSize(width) * height * bpp * samples;
    StagingBuffer const staging = acquireStagingBuffer(stagingSize);

#if FVK_ENABLED(FVK_DEBUG_READ_PIXELS)
    FVK_LOGD << "readPixels acquired staging area buffer"
             << " to copy from image=" << srcTexture->getVkImage()
             << " src-layout=" << srcTexture->getLayout(layer, level);
#endif

    VkCommandBuffer const cmdbuffer = acquireCommandBuffer();

    VkCommandBufferBeginInfo const binfo{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmdbuffer, &binfo);

    VkImageSubresourceRange const srcRange = {
        .aspectMask = aspectMask,
        .baseMipLevel = level,
        .levelCount = 1,
        .baseArrayLayer = layer,
        .layerCount = 1,
    };
    // This is what orders the copy below against the rendering that produced the image. We submit
    // to the same queue as the renderer (see mQueue), and a pipeline barrier recorded outside a
    // render pass has a first synchronization scope covering "all commands that occur earlier in
    // submission order" - an order that spans vkQueueSubmit boundaries on a single queue. So the
    // barrier reaches back into the previously submitted frame commands, and no semaphore is
    // needed: those are for ordering across queues.
    //   https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-pipeline-barriers
    //   https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-submission-order
    VulkanLayout const srcLayout = srcTexture->getLayout(layer, level);
    if (!srcTexture->transitionLayout(cmdbuffer, srcRange, VulkanLayout::TRANSFER_SRC)) {
        // transitionLayout() emits nothing when the image is already in TRANSFER_SRC, which would
        // leave this command buffer with no barrier at all, and therefore nothing tying the copy to
        // the earlier submissions. Emit the dependency explicitly.
        VkMemoryBarrier const barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        };
        vkCmdPipelineBarrier(cmdbuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
    }

    uint32_t const mipHeight = std::max(1u, srcTexture->height >> level);

    VkBufferImageCopy const region = {
        .bufferOffset = 0,
        .bufferRowLength = width,
        .bufferImageHeight = height,
        .imageSubresource = {
            .aspectMask = copyAspect,
            .mipLevel = level,
            .baseArrayLayer = layer,
            .layerCount = 1,
        },
        .imageOffset = {
            .x = (int32_t)x,
            .y = (int32_t)(mipHeight - (height + y)),
            .z = 0,
        },
        .imageExtent = {
            .width = width,
            .height = height,
            .depth = 1,
        },
    };

    // Copy the specific aspect from the image into the tightly packed staging buffer.
    vkCmdCopyImageToBuffer(cmdbuffer, srcTexture->getVkImage(),
            fvkutils::getVkLayout(VulkanLayout::TRANSFER_SRC), staging.buffer, 1, &region);

    // Restore the source image layout.
    srcTexture->transitionLayout(cmdbuffer, srcRange, srcLayout);

    // Make the copy's writes visible to the host mapping read by the handler thread. Signaling a
    // fence and waiting on the host does not guarantee host visibility, because "the access scope
    // of a memory dependency defined by a fence only includes device access", so an explicit
    // memory barrier is required (with HOST_COHERENT, making writes available to the host domain
    // automatically makes them visible to host reads).
    //   https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-fences-waiting
    //   https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-host-access-types
    VkBufferMemoryBarrier const hostBarrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = staging.buffer,
        .offset = 0,
        .size = stagingSize,
    };
    vkCmdPipelineBarrier(cmdbuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
            0, nullptr, 1, &hostBarrier, 0, nullptr);

    vkEndCommandBuffer(cmdbuffer);

    VkFence const readCompleteFence = acquireFence();
    VkSubmitInfo const submitInfo{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = 0,
            .pWaitSemaphores = VK_NULL_HANDLE,
            .pWaitDstStageMask = VK_NULL_HANDLE,
            .commandBufferCount = 1,
            .pCommandBuffers = &cmdbuffer,
            .signalSemaphoreCount = 0,
            .pSignalSemaphores = VK_NULL_HANDLE,
    };
    vkQueueSubmit(mQueue, 1, &submitInfo, readCompleteFence);

    // The request keeps the source image alive until `gc()` collects it. It must be recorded before
    // the task is posted: the handler thread can retire the fence as soon as it picks the task up.
    mInFlightRequests.push_back(Request{
        .staging = staging,
        .fence = readCompleteFence,
        .cmdbuffer = cmdbuffer,
        .srcTexture = std::move(srcTexture),
    });

    // Note that the task owns `pbd` and the right to retire the request: whether or not it gets to
    // run, it must give both back (to the client, and to us respectively).
    mTaskHandler->post([this, device, width, height, swizzle, bpp, componentType, componentCount,
                               hostCachedStaging = staging.hostCached, mapped = staging.mapped,
                               fence = readCompleteFence,
                               pbd = std::move(pbd)](bool const executed) mutable {
        // The command buffer was submitted before this task was posted, so the GPU may still be
        // using the request's resources. We must wait for the fence even when the task was
        // cancelled (`executed == false`): otherwise we would hand the resources back to gc() while
        // they are still in flight, and it would reset/destroy a command buffer in the pending
        // state (and release the last reference to the image being copied). The wait is bounded
        // since the work has already been submitted.
        VkResult const status = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        if (UTILS_LIKELY(executed && status == VK_SUCCESS)) {
            uint8_t const* const srcPixels = static_cast<uint8_t const*>(mapped);

            // If MSAA, MoltenVK returns samples in planar layout (Sample 0 is the first
            // width * height pixels). So we can simply ask DataReshaper to read width * height
            // elements with standard row pitch!
            int const rowPitch = width * bpp;

            // Without HOST_CACHED the mapping is uncached, and DataReshaper's per-texel loop turns
            // every 2-4 byte load into its own memory transaction. Bounce the mapped range into
            // cached heap memory with one bulk memcpy (which the CPU can issue as wide, streaming
            // loads) and reshape from there; reshape only ever reads the first sample plane.
            uint8_t const* reshapeSrc = srcPixels;
            std::unique_ptr<uint8_t[]> cachedCopy;
            if (!hostCachedStaging) {
                size_t const size = size_t(rowPitch) * height;
                cachedCopy = std::make_unique_for_overwrite<uint8_t[]>(size);
                memcpy(cachedCopy.get(), srcPixels, size);
                reshapeSrc = cachedCopy.get();
            }
            if (!DataReshaper::reshapeImage(&pbd, componentType, componentCount, reshapeSrc,
                        rowPitch, static_cast<int>(width), static_cast<int>(height), swizzle)) {
                FVK_LOGE << "Unsupported PixelDataFormat or PixelDataType";
            }
        } else if (status != VK_SUCCESS) {
            FVK_LOGE << "Failed to wait for readPixels fence";
        } else {
            // The handler was shut down before it got to us, so we skip the readback: all that is
            // left to do is to release what the task owns (see below).
        }

        // We're done with the request's resources; the backend thread will recycle or destroy them
        // in gc().
        retire(fence, status == VK_SUCCESS);

        mCleanUpPbd(std::move(pbd));
    });
}

void VulkanReadPixels::runUntilComplete() {
    if (UTILS_LIKELY(!isActive())) {
        return;
    }
    mTaskHandler->drain();
    gc();
}

}// namespace filament::backend
