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

#include "VulkanReadData.h"

#include "DataReshaper.h"
#include "VulkanCommands.h"
#include "VulkanContext.h"
#include "VulkanHandles.h"
#include "VulkanTexture.h"

#include "vulkan/utils/Conversion.h"  // getComponentType()
#include "vulkan/utils/Image.h"

#include <utils/compiler.h>
#include <utils/Log.h>
#include <utils/Mutex.h>

#include <algorithm>
#include <cstring>
#include <memory>

using namespace bluevk;

namespace filament::backend {

VulkanReadData::VulkanReadData(VkDevice device, VulkanContext const& context,
        VkQueue graphicsQueue, uint32_t const graphicsQueueFamilyIndex,
        CleanUpBdFunction&& cleanUpBdFunc)
        : mDevice(device),
          mContext(context),
          mQueue(graphicsQueue),
          mGraphicsQueueFamilyIndex(graphicsQueueFamilyIndex),
          mCleanUpBd(std::move(cleanUpBdFunc)) {}

void VulkanReadData::terminate() noexcept {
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
    gc();
    // Every task retired its request above, so gc() collected all of them. Anything left would
    // outlive the ResourceManager and release its image reference far too late.
    assert_invariant(mInFlightRequests.empty());

    vkDestroyCommandPool(mDevice, mCommandPool, VKALLOC);
    mCommandPool = VK_NULL_HANDLE;
    mDevice = VK_NULL_HANDLE;
}

void VulkanReadData::retire(VkFence const fence) {
    utils::LockGuard const lock(mRetiredFencesMutex);
    mRetiredFences.push_back(fence);
}

void VulkanReadData::gc() {
    // This is called every tick, so keep the no-readback case to a single branch.
    if (UTILS_LIKELY(!isActive())) {
        return;
    }

    std::vector<VkFence> retired;
    {
        utils::LockGuard const lock(mRetiredFencesMutex);
        if (mRetiredFences.empty()) {
            return;
        }
        std::swap(retired, mRetiredFences);
    }
    // Collect without the lock held; the handler thread must not have to wait on us.
    for (VkFence const fence: retired) {
        auto const pos = std::find_if(mInFlightRequests.begin(), mInFlightRequests.end(),
                [fence](Request const& request) { return request.fence == fence; });
        // A retired fence always belongs to a request we are still holding.
        assert_invariant(pos != mInFlightRequests.end());
        if (UTILS_UNLIKELY(pos == mInFlightRequests.end())) {
            continue;
        }
        vkDestroyBuffer(mDevice, pos->stagingBuffer, VKALLOC);
        vkFreeMemory(mDevice, pos->stagingMemory, VKALLOC);
        vkDestroyFence(mDevice, pos->fence, VKALLOC);
        vkFreeCommandBuffers(mDevice, mCommandPool, 1, &pos->cmdbuffer);
        // This releases our reference to the source image or buffer, possibly destroying it. It is
        // only safe here because the handler thread waited on the fence before retiring, so the
        // copy we recorded is known to have completed.
        mInFlightRequests.erase(pos);
    }
}

void VulkanReadData::run(fvkmemory::resource_ptr<VulkanRenderTarget> srcTarget, uint32_t const x,
        uint32_t const y, uint32_t const width, uint32_t const height,
        PixelBufferDescriptor&& pbd) {
    bool const isDepthStencil = pbd.format == PixelDataFormat::DEPTH_COMPONENT ||
                         pbd.format == PixelDataFormat::DEPTH_STENCIL;
    VulkanAttachment const srcAttachment = isDepthStencil ? srcTarget->getDepthStencil() : srcTarget->getColor(0);
    run(srcAttachment.texture, srcAttachment.level, srcAttachment.layer, x, y, width, height,
            std::move(pbd));
}

template<typename Desc, typename RecordFn, typename CopyFn>
void VulkanReadData::submitReadback(VkDeviceSize const stagingSize, Request req, Desc&& desc,
        RecordFn&& recordCmds, CopyFn&& copyMapped) {
    gc();

    VkDevice const device = mDevice;
    if (!isActive()) {
        VkCommandPoolCreateInfo const createInfo = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                     VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = mGraphicsQueueFamilyIndex,
        };
        VkResult const poolRes = vkCreateCommandPool(device, &createInfo, VKALLOC, &mCommandPool);
        FILAMENT_CHECK_POSTCONDITION(poolRes == VK_SUCCESS)
                << "VulkanReadData: vkCreateCommandPool failed (" << int32_t(poolRes) << ")";
        mTaskHandler = std::make_unique<fvkutils::TaskHandler>();
    }
    assert_invariant(mTaskHandler);

    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VkBufferCreateInfo const bufferInfo = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = stagingSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    // TODO: we could now allocate from VulkanStagePool/VulkanBufferCache: the staging buffer is
    // created and destroyed on the backend thread, the handler thread only maps it.
    VkResult res = vkCreateBuffer(device, &bufferInfo, VKALLOC, &stagingBuffer);
    FILAMENT_CHECK_POSTCONDITION(res == VK_SUCCESS)
            << "VulkanReadData: vkCreateBuffer failed (" << int32_t(res) << ")";

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);

    uint32_t memoryTypeIndex = mContext.selectMemoryType(memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    bool hostCachedStaging = true;
    bool hostCoherentStaging = true;

    if (memoryTypeIndex >= VK_MAX_MEMORY_TYPES) {
        memoryTypeIndex = mContext.selectMemoryType(memReqs.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        hostCoherentStaging = false;
    }
    if (memoryTypeIndex >= VK_MAX_MEMORY_TYPES) {
        memoryTypeIndex = mContext.selectMemoryType(memReqs.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        hostCachedStaging = false;
        hostCoherentStaging = true;
    }

    FILAMENT_CHECK_POSTCONDITION(memoryTypeIndex < VK_MAX_MEMORY_TYPES)
            << "VulkanReadData: unable to find a memory type that meets requirements.";

    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    VkMemoryAllocateInfo const allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memoryTypeIndex,
    };
    res = vkAllocateMemory(device, &allocInfo, VKALLOC, &stagingMemory);
    FILAMENT_CHECK_POSTCONDITION(res == VK_SUCCESS)
            << "VulkanReadData: vkAllocateMemory failed (" << int32_t(res) << ")";
    res = vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0);
    FILAMENT_CHECK_POSTCONDITION(res == VK_SUCCESS)
            << "VulkanReadData: vkBindBufferMemory failed (" << int32_t(res) << ")";

    VkCommandBuffer cmdbuffer = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo const allocateInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = mCommandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    res = vkAllocateCommandBuffers(device, &allocateInfo, &cmdbuffer);
    FILAMENT_CHECK_POSTCONDITION(res == VK_SUCCESS)
            << "VulkanReadData: vkAllocateCommandBuffers failed (" << int32_t(res) << ")";

    VkCommandBufferBeginInfo const binfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmdbuffer, &binfo);

    recordCmds(cmdbuffer, stagingBuffer);

    // Make the copy's writes visible to the host mapping read by the handler thread. Signaling a
    // fence and waiting on the host does not guarantee host visibility, because "the access scope
    // of a memory dependency defined by a fence only includes device access", so an explicit
    // memory barrier is required (with HOST_COHERENT, making writes available to the host domain
    // automatically makes them visible to host reads).
    //   https://docs.vulkan.org/spec/latest/chapters/synchronization.html#synchronization-fences-waiting
    //   https://docs.vulkan.org/spec/latest/chapters/synchronization-host-access-types
    VkBufferMemoryBarrier const hostBarrier = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = stagingBuffer,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };
    vkCmdPipelineBarrier(cmdbuffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &hostBarrier, 0, nullptr);

    vkEndCommandBuffer(cmdbuffer);

    VkFence readCompleteFence = VK_NULL_HANDLE;
    VkFenceCreateInfo const fenceCreateInfo{
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    res = vkCreateFence(device, &fenceCreateInfo, VKALLOC, &readCompleteFence);
    FILAMENT_CHECK_POSTCONDITION(res == VK_SUCCESS)
            << "VulkanReadData: vkCreateFence failed (" << int32_t(res) << ")";

    VkSubmitInfo const submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmdbuffer,
    };
    res = vkQueueSubmit(mQueue, 1, &submitInfo, readCompleteFence);
    FILAMENT_CHECK_POSTCONDITION(res == VK_SUCCESS)
            << "VulkanReadData: vkQueueSubmit failed (" << int32_t(res) << ")";

    req.stagingBuffer = stagingBuffer;
    req.stagingMemory = stagingMemory;
    req.fence = readCompleteFence;
    req.cmdbuffer = cmdbuffer;
    mInFlightRequests.push_back(std::move(req));

    // Note that the task owns the client buffer descriptor and the right to retire the request:
    // whether or not it gets to run, it must give both back. We must wait for the fence even when
    // cancelled (`executed == false`) so gc() never destroys in-flight resources.
    mTaskHandler->post([this, device, hostCachedStaging, hostCoherentStaging, stagingMemory,
                               fence = readCompleteFence, desc = std::move(desc),
                               copyMapped = std::move(copyMapped)](bool const executed) mutable {
        VkResult const status = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        if (UTILS_LIKELY(executed && status == VK_SUCCESS)) {
            uint8_t const* srcData = nullptr;
            if (vkMapMemory(device, stagingMemory, 0, VK_WHOLE_SIZE, 0, (void**) &srcData) ==
                            VK_SUCCESS &&
                    srcData != nullptr) {
                if (!hostCoherentStaging) {
                    VkMappedMemoryRange const range = {
                        .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                        .memory = stagingMemory,
                        .offset = 0,
                        .size = VK_WHOLE_SIZE,
                    };
                    vkInvalidateMappedMemoryRanges(device, 1, &range);
                }
                copyMapped(desc, srcData, hostCachedStaging);
                vkUnmapMemory(device, stagingMemory);
            }
        } else if (status != VK_SUCCESS) {
            FVK_LOGE << "Failed to wait for VulkanReadData fence";
        }

        retire(fence);
        mCleanUpBd(std::move(desc));
    });
}

void VulkanReadData::run(fvkmemory::resource_ptr<VulkanTexture> srcTexture, uint8_t level,
        uint16_t layer, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
        PixelBufferDescriptor&& pbd) {
    assert_invariant(mDevice != VK_NULL_HANDLE);
    assert_invariant(srcTexture);
    assert_invariant(!srcTexture->getIsProtected());

    if (width == 0 || height == 0 || !pbd.buffer || pbd.size == 0) {
        mCleanUpBd(std::move(pbd));
        return;
    }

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
    VkDeviceSize const stagingSize = VkDeviceSize(width) * height * bpp * samples;

    VulkanTexture* const texPtr = srcTexture.get();
    Request req{ .srcTexture = std::move(srcTexture) };
    submitReadback(
            stagingSize, std::move(req), std::move(pbd),
            [&](VkCommandBuffer cmdbuffer, VkBuffer stagingBuffer) {
                VkImageSubresourceRange const srcRange = {
                    .aspectMask = aspectMask,
                    .baseMipLevel = level,
                    .levelCount = 1,
                    .baseArrayLayer = layer,
                    .layerCount = 1,
                };
                VulkanLayout const srcLayout = texPtr->getLayout(layer, level);
                if (!texPtr->transitionLayout(cmdbuffer, srcRange, VulkanLayout::TRANSFER_SRC)) {
                    VkMemoryBarrier const barrier = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    };
                    vkCmdPipelineBarrier(cmdbuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
                }

                uint32_t const mipHeight = std::max(1u, texPtr->height >> level);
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
                        .x = int32_t(x),
                        .y = int32_t(mipHeight - (height + y)),
                        .z = 0,
                    },
                    .imageExtent = {
                        .width = width,
                        .height = height,
                        .depth = 1,
                    },
                };
                vkCmdCopyImageToBuffer(cmdbuffer, texPtr->getVkImage(),
                        fvkutils::getVkLayout(VulkanLayout::TRANSFER_SRC), stagingBuffer, 1,
                        &region);
                texPtr->transitionLayout(cmdbuffer, srcRange, srcLayout);
            },
            [width, height, swizzle, bpp, componentType, componentCount](
                    PixelBufferDescriptor& pbd, uint8_t const* srcPixels, bool hostCachedStaging) {
                int const rowPitch = int(width * bpp);
                uint8_t const* reshapeSrc = srcPixels;
                std::unique_ptr<uint8_t[]> cachedCopy;
                if (!hostCachedStaging) {
                    size_t const copyBytes = size_t(rowPitch) * height;
                    cachedCopy = std::make_unique_for_overwrite<uint8_t[]>(copyBytes);
                    memcpy(cachedCopy.get(), srcPixels, copyBytes);
                    reshapeSrc = cachedCopy.get();
                }
                if (!DataReshaper::reshapeImage(&pbd, componentType, componentCount,
                            reshapeSrc, rowPitch, int(width), int(height), swizzle)) {
                    FVK_LOGE << "Unsupported PixelDataFormat or PixelDataType";
                }
            });
}

void VulkanReadData::run(fvkmemory::resource_ptr<VulkanBufferObject> srcBufferObject,
        uint32_t const offset, uint32_t const size, BufferDescriptor&& bd) {
    assert_invariant(mDevice != VK_NULL_HANDLE);
    assert_invariant(srcBufferObject);

    if (size == 0 || !bd.buffer || bd.size == 0) {
        mCleanUpBd(std::move(bd));
        return;
    }

    VkBuffer const srcVkBuffer = srcBufferObject->getVkBuffer();
    Request req{
        .srcBufferObject = std::move(srcBufferObject),
    };
    submitReadback(
            size, std::move(req), std::move(bd),
            [&](VkCommandBuffer cmdbuffer, VkBuffer stagingBuffer) {
                VkBufferMemoryBarrier const barrier = {
                    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = srcVkBuffer,
                    .offset = offset,
                    .size = size,
                };
                vkCmdPipelineBarrier(cmdbuffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);

                VkBufferCopy const region = {
                    .srcOffset = offset,
                    .dstOffset = 0,
                    .size = size,
                };
                vkCmdCopyBuffer(cmdbuffer, srcVkBuffer, stagingBuffer, 1, &region);
            },
            [size](BufferDescriptor& bd, uint8_t const* srcData, bool) {
                memcpy(bd.buffer, srcData, std::min<size_t>(size, bd.size));
            });
}

void VulkanReadData::runUntilComplete() {
    if (UTILS_LIKELY(!isActive())) {
        return;
    }
    mTaskHandler->drain();
    gc();
}

}// namespace filament::backend
