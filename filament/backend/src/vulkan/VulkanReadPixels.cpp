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

#include <backend/DriverEnums.h>

#include <utils/compiler.h>
#include <utils/Log.h>
#include <utils/Mutex.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>

using namespace bluevk;

namespace filament::backend {

VulkanReadPixels::VulkanReadPixels(VkDevice device, VulkanContext const& context,
        CleanUpPbdFunction&& cleanUpPbdFunc)
        : mDevice(device),
          mContext(context),
          mCleanUpPbd(std::move(cleanUpPbdFunc)) {}

void VulkanReadPixels::terminate() noexcept {
    assert_invariant(mDevice != VK_NULL_HANDLE);
    if (!isActive()) {
        return;
    }

    // The handler thread must finish waiting and retiring every request (and drop its shared
    // VulkanCmdFence references) before we destroy staging resources and before VulkanCommands
    // terminates its fence pools. Call gc() before resetting mTaskHandler so isActive() is true.
    mTaskHandler->shutdown();
    gc();
    mTaskHandler.reset();
    assert_invariant(mInFlightRequests.empty());

    mDevice = VK_NULL_HANDLE;
}

void VulkanReadPixels::retire(uint64_t const requestId) {
    utils::LockGuard const lock(mRetiredRequestsMutex);
    mRetiredRequests.push_back(requestId);
}

void VulkanReadPixels::gc() {
    // This is called every tick, so keep the no-readPixels case to a single branch.
    if (UTILS_LIKELY(!isActive())) {
        return;
    }

    std::vector<uint64_t> retired;
    {
        utils::LockGuard const lock(mRetiredRequestsMutex);
        if (mRetiredRequests.empty()) {
            return;
        }
        std::swap(retired, mRetiredRequests);
    }
    // Collect without the lock held; the handler thread must not have to wait on us.
    for (uint64_t const requestId : retired) {
        auto const pos = std::find_if(mInFlightRequests.begin(), mInFlightRequests.end(),
                [requestId](Request const& request) { return request.requestId == requestId; });
        // A retired id always belongs to a request we are still holding.
        assert_invariant(pos != mInFlightRequests.end());
        if (UTILS_UNLIKELY(pos == mInFlightRequests.end())) {
            continue;
        }
        vkDestroyBuffer(mDevice, pos->stagingBuffer, VKALLOC);
        vkFreeMemory(mDevice, pos->stagingMemory, VKALLOC);
        mInFlightRequests.erase(pos);
    }
}

void VulkanReadPixels::run(VulkanCommandBuffer& commands,
        fvkmemory::resource_ptr<VulkanRenderTarget> srcTarget, uint32_t const x, uint32_t const y,
        uint32_t const width, uint32_t const height, PixelBufferDescriptor&& pbd) {
    bool const isDepthStencil = pbd.format == PixelDataFormat::DEPTH_COMPONENT ||
                         pbd.format == PixelDataFormat::DEPTH_STENCIL;
    VulkanAttachment const srcAttachment =
            isDepthStencil ? srcTarget->getDepthStencil() : srcTarget->getColor(0);
    run(commands, srcAttachment.texture, srcAttachment.level, srcAttachment.layer, x, y, width,
            height, std::move(pbd));
}

void VulkanReadPixels::run(VulkanCommandBuffer& commands,
        fvkmemory::resource_ptr<VulkanTexture> srcTexture, uint8_t level, uint16_t layer,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& pbd) {
    assert_invariant(mDevice != VK_NULL_HANDLE);
    assert_invariant(srcTexture);

    // Reading back protected content is not supported, so readbacks always record into the
    // non-protected graphics pool.
    assert_invariant(!commands.isProtected());
    assert_invariant(!srcTexture->getIsProtected());

    // Release staging resources of any requests that completed since the last call.
    gc();

    VkDevice const device = mDevice;

    if (!isActive()) {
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

    // Use a VkBuffer as the staging area for readback.
    // Using a buffer instead of a linearly tiled VkImage unifies the readback path and avoids
    // driver/validation layer issues since some implementations strictly prohibit linear tiling
    // for certain formats (such as depth/stencil).
    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VkMemoryRequirements memReqs;

    uint32_t const stagingSize = width * height * bpp * samples;
    VkBufferCreateInfo bufferInfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = stagingSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    // TODO: we could now allocate from VulkanStagePool/VulkanBufferCache: the staging buffer is
    // created and destroyed on the backend thread, the handler thread only maps it.
    vkCreateBuffer(device, &bufferInfo, VKALLOC, &stagingBuffer);
    vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);

#if FVK_ENABLED(FVK_DEBUG_READ_PIXELS)
    FVK_LOGD << "readPixels created staging area buffer"
             << " to copy from image=" << srcTexture->getVkImage()
             << " src-layout=" << srcTexture->getLayout(layer, level);
#endif

    VkDeviceMemory stagingMemory;

    uint32_t memoryTypeIndex = mContext.selectMemoryType(memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    bool hostCachedStaging = true;

    // If VK_MEMORY_PROPERTY_HOST_CACHED_BIT is not supported, we try only
    // HOST_VISIBLE+HOST_COHERENT.  HOST_CACHED helps a lot with readpixels performance.
    if (memoryTypeIndex >= VK_MAX_MEMORY_TYPES) {
        memoryTypeIndex = mContext.selectMemoryType(memReqs.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        hostCachedStaging = false;
        FVK_LOGW << "readPixels: VK_MEMORY_PROPERTY_HOST_CACHED_BIT is not available; "
                    "reshaping through a cached bounce copy";
    }

    FILAMENT_CHECK_POSTCONDITION(memoryTypeIndex < VK_MAX_MEMORY_TYPES)
            << "VulkanReadPixels: unable to find a memory type that meets requirements.";

    VkMemoryAllocateInfo const allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memoryTypeIndex,
    };

    vkAllocateMemory(device, &allocInfo, VKALLOC, &stagingMemory);
    vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0);

    // Keep the source image alive until this command buffer finishes executing on the GPU.
    commands.acquire(srcTexture);
    VkCommandBuffer const cmdbuffer = commands.buffer();

    VkImageSubresourceRange const srcRange = {
        .aspectMask = aspectMask,
        .baseMipLevel = level,
        .levelCount = 1,
        .baseArrayLayer = layer,
        .layerCount = 1,
    };
    VulkanLayout const srcLayout = srcTexture->getLayout(layer, level);
    if (!srcTexture->transitionLayout(cmdbuffer, srcRange, VulkanLayout::TRANSFER_SRC)) {
        // The image is already in TRANSFER_SRC, so emit a narrowed subresource barrier ordering any
        // prior attachment or transfer writes before the copy reads from it.
        VkPipelineStageFlags const preSrcStage = VK_PIPELINE_STAGE_TRANSFER_BIT |
                (isDepth ? VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT
                         : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        VkAccessFlags const preSrcAccess = VK_ACCESS_TRANSFER_WRITE_BIT |
                (isDepth ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                         : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        VkImageMemoryBarrier const barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = preSrcAccess,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = srcTexture->getVkImage(),
            .subresourceRange = srcRange,
        };
        vkCmdPipelineBarrier(cmdbuffer, preSrcStage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                0, nullptr, 0, nullptr, 1, &barrier);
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
            fvkutils::getVkLayout(VulkanLayout::TRANSFER_SRC), stagingBuffer, 1, &region);

    // Combine the source image layout restore (never transitioning back to UNDEFINED) with the
    // TRANSFER_WRITE -> HOST_READ barrier making the staging writes visible to the handler thread
    // (a fence only orders device accesses; with HOST_COHERENT, host availability also makes the
    // writes visible).
    VulkanLayout const restoreLayout =
            srcLayout == VulkanLayout::UNDEFINED ? srcTexture->getDefaultLayout() : srcLayout;
    VkImageMemoryBarrier imageBarrier{};
    VkPipelineStageFlags imgSrcStage = 0;
    VkPipelineStageFlags imgDstStage = 0;
    bool const hasImageBarrier = fvkutils::getTransitionBarrier({
        .image = srcTexture->getVkImage(),
        .oldLayout = VulkanLayout::TRANSFER_SRC,
        .newLayout = restoreLayout,
        .subresources = srcRange,
    }, imageBarrier, imgSrcStage, imgDstStage);
    srcTexture->setLayout(srcRange, restoreLayout);

    VkBufferMemoryBarrier const hostBarrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = stagingBuffer,
        .offset = 0,
        .size = stagingSize,
    };
    VkPipelineStageFlags const postSrcStage =
            VK_PIPELINE_STAGE_TRANSFER_BIT | (hasImageBarrier ? imgSrcStage : 0u);
    VkPipelineStageFlags const postDstStage =
            VK_PIPELINE_STAGE_HOST_BIT | (hasImageBarrier ? imgDstStage : 0u);
    vkCmdPipelineBarrier(cmdbuffer, postSrcStage, postDstStage, 0,
            0, nullptr, 1, &hostBarrier,
            hasImageBarrier ? 1u : 0u, hasImageBarrier ? &imageBarrier : nullptr);

    std::shared_ptr<VulkanCmdFence> fence = commands.getFenceStatus();
    uint64_t const requestId = mNextRequestId++;

    // Record the request before posting the task: the handler thread may retire it immediately.
    mInFlightRequests.push_back(Request{
        .requestId = requestId,
        .stagingBuffer = stagingBuffer,
        .stagingMemory = stagingMemory,
    });

    // Note that the task owns `pbd` and the right to retire the request: whether or not it gets to
    // run, it must give both back (to the client, and to us respectively).
    mTaskHandler->post([this, device, width, height, swizzle, bpp, componentType, componentCount,
                               hostCachedStaging, stagingMemory, requestId,
                               fence = std::move(fence),
                               pbd = std::move(pbd)](bool const executed) mutable {
        // The command buffer may still be recording (VK_INCOMPLETE) or executing on the GPU. Use
        // waitForCompletion() even when cancelled (`executed == false`) so gc() never destroys
        // staging memory while the copy is still in flight, and so cancelling an unrelated
        // DriverApi fence sharing this command fence cannot abort the readback. It still wakes on
        // submit failure (FenceStatus::ERROR). Callers flush pending command buffers before
        // draining or shutting down this handler.
        FenceStatus const status = fence->waitForCompletion(device);
        fence.reset();
        if (UTILS_LIKELY(executed && status == FenceStatus::CONDITION_SATISFIED)) {
            // Map memory so that we can start copying from it.
            uint8_t const* srcPixels;
            vkMapMemory(device, stagingMemory, 0, VK_WHOLE_SIZE, 0, (void**) &srcPixels);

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

            vkUnmapMemory(device, stagingMemory);
        } else if (status != FenceStatus::CONDITION_SATISFIED) {
            FVK_LOGE << "Failed to wait for readPixels fence";
        } else {
            // The handler was shut down before it got to us, so we skip the readback: all that is
            // left to do is to release what the task owns (see below).
        }

        // We're done with the request's staging resources; the backend thread frees them in gc().
        retire(requestId);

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
