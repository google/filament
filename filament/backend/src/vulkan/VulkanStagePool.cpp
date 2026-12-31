/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "VulkanStagePool.h"

#include "VulkanCommands.h"
#include "VulkanConstants.h"
#include "VulkanMemory.h"

#include "vulkan/utils/Conversion.h"
#include "vulkan/utils/Image.h"

#include <utils/Panic.h>

#include <algorithm>
#include <limits>

static constexpr uint32_t TIME_BEFORE_EVICTION = 3;

using namespace bluevk;

namespace filament::backend {

namespace {

// Note: these are temporary values, they will be configurable.
static constexpr uint32_t MAX_EMPTY_STAGES_TO_RETAIN = 1;
constexpr uint32_t STAGE_SIZE = 1048576;

// 64-bit so that aligning a value near UINT32_MAX cannot wrap.
VkDeviceSize alignValue(VkDeviceSize valueToAlign, VkDeviceSize alignment) {
    if (alignment == 0) {
        return valueToAlign;
    }

    VkDeviceSize remainder = valueToAlign % alignment;
    return remainder == 0 ? valueToAlign : valueToAlign + (alignment - remainder);
}

}// namespace

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStage::acquireSegment(
        fvkmemory::ResourceManager* resManager, uint32_t segmentOffset, uint32_t numBytes) {
    assert_invariant(numBytes <= mCapacity && segmentOffset <= mCapacity - numBytes);
    auto segment = fvkmemory::resource_ptr<Segment>::construct(resManager, this, numBytes,
            segmentOffset, [this](uint32_t offset) { mSegments.erase(offset); });
    mSegments.insert({ segmentOffset, segment.get() });
    mCurrentOffset = segmentOffset + numBytes;
    return segment;
}

VulkanStagePool::VulkanStagePool(VkDevice device, VmaAllocator allocator,
        fvkmemory::ResourceManager* resManager, VulkanCommands* commands,
        VkPhysicalDevice physicalDevice, const VkPhysicalDeviceLimits* deviceLimits)
        : mDevice(device),
          mAllocator(allocator),
          mResManager(resManager),
          mCommands(commands),
          mPhysicalDevice(physicalDevice),
          mDeviceLimits(deviceLimits) {}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStagePool::acquireStage(size_t requestedBytes,
        uint32_t alignment) {
    // Stages track capacities and offsets in 32 bits. FTexture::setImageCommon caps texture
    // uploads at INT32_MAX bytes, so the request still fits after alignment.
    assert_invariant(requestedBytes <= std::numeric_limits<uint32_t>::max());

    // Apply alignment to the byte count to ensure that, when we later flush
    // data written by the host, we only flush the atoms that we modified, and
    // no adjacent atoms.
    VkDeviceSize const alignedBytes = alignToNonCoherentAtomSize(requestedBytes);
    assert_invariant(alignedBytes <= std::numeric_limits<uint32_t>::max());
    uint32_t const numBytes = uint32_t(alignedBytes);

    if (numBytes > STAGE_SIZE) {
        // Large stages always place their single segment at offset 0, which satisfies any
        // alignment.
        return acquireLargeStage(numBytes);
    }

    // First check if a stage segment exists whose capacity is greater than or
    // equal to the requested size.
    auto iter = mStages.lower_bound(numBytes);

    // If we have potential buffer candidates, loop through and try to find one
    // that works with our alignment. Also, set the offset for the buffer.
    // If we have no buffer, create a new one.
    VulkanStage* pStage = nullptr;
    uint32_t segmentOffset = 0;
    while (iter != mStages.end()) {
        VkDeviceSize const offset = alignValue(iter->second->currentOffset(), alignment);

        // Check if there's space.
        if (iter->second->capacity() >= offset + numBytes) {
            // This buffer has enough space.
            segmentOffset = uint32_t(offset);
            pStage = iter->second;
            mStages.erase(iter);
            break;
        }

        // This buffer wasn't suitable. Check the next larger one.
        ++iter;
    }

    if (!pStage) {
        pStage = allocateNewStage(STAGE_SIZE);
    }

    // Note: this allocation updates `currentOffset` and `segments` within
    // the parent stage. When destroyed, it will update `segments`.
    fvkmemory::resource_ptr<VulkanStage::Segment> pSegment =
            pStage->acquireSegment(mResManager, segmentOffset, numBytes);

    // Update the stage's metadata, and reinsert it with the remaining segment
    // capacity.
    uint32_t spaceRemaining = pStage->capacity() - pStage->currentOffset();
    mStages.insert({ spaceRemaining, pStage });

    return pSegment;
}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStagePool::acquireLargeStage(
        uint32_t numBytes) {
    assert_invariant(numBytes > STAGE_SIZE);

    // Candidates for reuse are the free large stages that fit, with capacity slack capped at 2x
    // so that a one-off large allocation is not pinned by smaller recurring uploads. In the map,
    // they form the key range [numBytes, 2 * numBytes].
    auto const first = mFreeLargeStages.lower_bound(numBytes);
    auto const last = mFreeLargeStages.upper_bound(uint32_t(
            std::min<uint64_t>(2 * uint64_t(numBytes), std::numeric_limits<uint32_t>::max())));

    // Among the candidates, reuse the most recently released stage (lastUsed greatest among
    // candidates), not the first one in the range. Within a key, a multimap keeps insertion order,
    // so the first entry is the oldest one. Picking it would make a single recurring upload rotate
    // through all surplus stages left over from a burst, refreshing each one's lastUsed so that
    // gc() never evicts any of them. Always picking the most recent stage instead keeps reusing the
    // same stage, and lets the surplus stages sit idle until gc() evicts them.
    // On a tie (released in the same frame), prefer the smaller capacity (the earlier key), and
    // within one capacity the later insertion, i.e. the stage released last.
    // The free list holds few large stages, so a linear scan is cheap.
    auto best = last;
    for (auto iter = first; iter != last; ++iter) {
        if (best == last || iter->second.lastUsed > best->second.lastUsed ||
                (iter->second.lastUsed == best->second.lastUsed && iter->first == best->first)) {
            best = iter;
        }
    }

    VulkanStage* pStage = nullptr;
    if (best != last) {
        pStage = best->second.stage;
        mFreeLargeStages.erase(best);
    } else {
        pStage = allocateNewStage(numBytes);
    }

    // The segment is not tracked by the stage's segment list; instead, its release returns the
    // whole stage to the free map.
    return fvkmemory::resource_ptr<VulkanStage::Segment>::construct(mResManager, pStage,
            numBytes, 0, [this, pStage](uint32_t) {
                mFreeLargeStages.insert({ pStage->capacity(), { pStage, mCurrentFrame } });
            });
}

VkDeviceSize VulkanStagePool::alignToNonCoherentAtomSize(VkDeviceSize bytes) {
    VkDeviceSize alignment = mDeviceLimits->nonCoherentAtomSize;
    return alignValue(bytes, alignment);
}

VulkanStage* VulkanStagePool::allocateNewStage(uint32_t capacity) {
    VkBufferCreateInfo const bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = alignToNonCoherentAtomSize(capacity),
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    // Give large stages a dedicated VkDeviceMemory so that vmaDestroyBuffer() returns the memory
    // directly to the driver on eviction instead of leaving a large empty VMA block retained in
    // the pool.
    VmaAllocationCreateFlags const baseFlags =
            VMA_ALLOCATION_CREATE_MAPPED_BIT |
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
    VmaAllocationCreateInfo allocInfo{
        .flags = baseFlags | (capacity > STAGE_SIZE
                ? VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)
                : 0),
        .usage = VMA_MEMORY_USAGE_AUTO,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation memory = nullptr;
    VmaAllocationInfo allocOut{};
    VkResult result =
            vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &memory, &allocOut);
    // Fall back to a standard VMA allocation if dedicated allocation fails.
    if (result != VK_SUCCESS && (allocInfo.flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)) {
        allocInfo.flags = baseFlags;
        result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &memory, &allocOut);
    }

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
    if (result != VK_SUCCESS) {
        FVK_LOGE << "Allocation error: " << result;
    } else {
        FVK_LOGD << "Allocated stage with hndl " << buffer;
    }
#endif
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS && buffer != VK_NULL_HANDLE &&
            memory != VK_NULL_HANDLE && allocOut.pMappedData != nullptr)
            << "Unable to allocate staging buffer. error=" << static_cast<int32_t>(result);

    return new VulkanStage(memory, buffer, capacity, allocOut.pMappedData);
}

void VulkanStagePool::destroyStage(VulkanStage const* stage) {
    assert(stage->isSafeToReset());  // Ensure all segments have been reset already.
    vmaDestroyBuffer(mAllocator, stage->buffer(), stage->memory());
    delete stage;
}

VkImageTiling VulkanStagePool::getStageImageTiling(VkFormat format) {
    if (auto iter = mStageImageTilings.find(format); iter != mStageImageTilings.end()) {
        return iter->second;
    }

    VkFormatProperties props;
    vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, format, &props);

    // Prefer linear tiling since it allows the host to write directly into the image. However,
    // some devices (e.g. V3D) do not support BLIT_SRC for linear images of certain formats. In
    // that case, use an optimal-tiled image which is filled with a buffer-to-image copy.
    constexpr VkFormatFeatureFlags OPTIMAL_REQUIRED =
            VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    VkImageTiling tiling = VK_IMAGE_TILING_LINEAR;
    if (!(props.linearTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT)) {
        if ((props.optimalTilingFeatures & OPTIMAL_REQUIRED) == OPTIMAL_REQUIRED) {
            tiling = VK_IMAGE_TILING_OPTIMAL;
        } else {
            FVK_LOGW << "Format " << format << " does not support BLIT_SRC with either linear or "
                     << "optimal tiling. Uploads requiring format conversion may be invalid.";
        }
    }
    mStageImageTilings[format] = tiling;
    return tiling;
}

fvkmemory::resource_ptr<VulkanStageImage::Resource> VulkanStagePool::acquireImage(
        PixelDataFormat format, PixelDataType type, uint32_t width, uint32_t height) {
    // Helper lambda so we can return stage images wrapped as resources that can
    // be held by command buffers until no longer needed.
    auto wrapAsResource = [this](VulkanStageImage* image) {
        auto recycleFn = [this](VulkanStageImage* image) {
            this->mFreeImages.insert(image);
        };
        return fvkmemory::resource_ptr<VulkanStageImage::Resource>::construct(
            this->mResManager, image, recycleFn);
    };

    const VkFormat vkformat = fvkutils::getVkFormat(format, type);
    uint64_t const requestedArea = uint64_t(width) * height;
    uint64_t const maxArea = requestedArea <= std::numeric_limits<uint64_t>::max() / 2
            ? requestedArea * 2
            : std::numeric_limits<uint64_t>::max();

    // Reuse a free staging image of matching format that is large enough, capping area slack at
    // 2x so a one-off large upload is not pinned by smaller recurring uploads. Prefer the most
    // recently used candidate so surplus images stay idle for gc(), breaking ties by smallest area.
    VulkanStageImage* bestImage = nullptr;
    uint64_t bestArea = 0;
    for (VulkanStageImage* stageImage : mFreeImages) {
        if (stageImage->format() != vkformat ||
                stageImage->width() < width || stageImage->height() < height) {
            continue;
        }
        uint64_t const area = uint64_t(stageImage->width()) * stageImage->height();
        if (area > maxArea) {
            continue;
        }
        if (bestImage == nullptr ||
                stageImage->mLastAccessed > bestImage->mLastAccessed ||
                (stageImage->mLastAccessed == bestImage->mLastAccessed && area < bestArea)) {
            bestImage = stageImage;
            bestArea = area;
        }
    }
    if (bestImage != nullptr) {
        mFreeImages.erase(bestImage);
        bestImage->mLastAccessed = mCurrentFrame;
        return wrapAsResource(bestImage);
    }

    VkImageTiling const tiling = getStageImageTiling(vkformat);
    bool const isLinear = tiling == VK_IMAGE_TILING_LINEAR;

    VkImageCreateInfo const imageInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vkformat,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = tiling,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = isLinear ? VK_IMAGE_LAYOUT_PREINITIALIZED : VK_IMAGE_LAYOUT_UNDEFINED,
    };

    uint64_t const estimatedBytes =
            requestedArea * uint64_t(fvkutils::getTexelBlockSize(vkformat));
    bool const isLarge = estimatedBytes > STAGE_SIZE;

    // Linear images are written to directly by the host via persistent VMA mapping. Optimal
    // images are filled on the GPU from a staging buffer, so they prefer device-local memory.
    VmaAllocationCreateFlags const baseFlags = isLinear
            ? VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_MAPPED_BIT |
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT)
            : VmaAllocationCreateFlags(0);
    VmaAllocationCreateInfo allocInfo{
        .flags = baseFlags | (isLarge
                ? VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)
                : 0),
        .usage = isLinear ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
    };

    VkImage image = VK_NULL_HANDLE;
    VmaAllocation memory = VK_NULL_HANDLE;
    VmaAllocationInfo allocOut{};
    VkResult result =
            vmaCreateImage(mAllocator, &imageInfo, &allocInfo, &image, &memory, &allocOut);
    if (result != VK_SUCCESS && (allocInfo.flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)) {
        allocInfo.flags = baseFlags;
        result = vmaCreateImage(mAllocator, &imageInfo, &allocInfo, &image, &memory, &allocOut);
    }

    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS && image != VK_NULL_HANDLE &&
            memory != VK_NULL_HANDLE && (!isLinear || allocOut.pMappedData != nullptr))
            << "Unable to allocate staging image. error=" << static_cast<int32_t>(result);

    VkImageAspectFlags const aspectFlags = fvkutils::getImageAspect(vkformat);
    void* mapping = nullptr;
    VkDeviceSize rowPitch = 0;
    VkImageLayout initialLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (isLinear) {
        VkImageSubresource const subresource = {
            .aspectMask = aspectFlags,
            .mipLevel = 0,
            .arrayLayer = 0,
        };
        VkSubresourceLayout layout = {};
        vkGetImageSubresourceLayout(mDevice, image, &subresource, &layout);
        mapping = static_cast<uint8_t*>(allocOut.pMappedData) + layout.offset;
        rowPitch = layout.rowPitch;
        // Leave new linear staging images in PREINITIALIZED until the caller writes host data
        // and transitions them to GENERAL before blitting.
        initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
    } else {
        VkCommandBuffer const cmdbuffer = mCommands->get().buffer();
        fvkutils::transitionLayout(cmdbuffer, {
                .image = image,
                .oldLayout = VulkanLayout::UNDEFINED,
                // Optimal staging images stay in TRANSFER_SRC between uses.
                .newLayout = VulkanLayout::TRANSFER_SRC,
                .subresources = { aspectFlags, 0, 1, 0, 1 },
            });
    }

    VulkanStageImage* stageImage = new VulkanStageImage(vkformat, width, height, tiling, memory,
            image, mapping, rowPitch, initialLayout, mCurrentFrame);

    return wrapAsResource(stageImage);
}

void VulkanStagePool::reclaimCompleted() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("stagepool::reclaimCompleted");

    decltype(mStages) stages;
    stages.swap(mStages);
    for (auto& pair : stages) {
        if (pair.second->isSafeToReset()) {
            pair.second->reset();
            mStages.insert({ pair.second->capacity(), pair.second });
        } else {
            mStages.insert(pair);
        }
    }

    FVK_SYSTRACE_END();
}

// Unlike gc(), which retains up to MAX_EMPTY_STAGES_TO_RETAIN empty stages and only evicts
// mFreeImages older than TIME_BEFORE_EVICTION frames, evictAll() immediately destroys every empty
// stage and every unused image regardless of age. Unlike terminate(), stages with in-flight
// segments (!isSafeToReset()) are preserved so GPU work can finish safely.
void VulkanStagePool::evictAll() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("stagepool::evictAll");

    decltype(mStages) stages;
    stages.swap(mStages);
    for (auto& pair : stages) {
        if (pair.second->isSafeToReset()) {
            destroyStage(pair.second);
        } else {
            mStages.insert(pair);
        }
    }

    for (auto image : mFreeImages) {
        vmaDestroyImage(mAllocator, image->image(), image->memory());
        delete image;
    }
    mFreeImages.clear();

    FVK_SYSTRACE_END();
}

void VulkanStagePool::gc() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("stagepool::gc");

    // If this is one of the first few frames, return early to avoid wrapping unsigned integers.
    if (++mCurrentFrame <= TIME_BEFORE_EVICTION) {
        return;
    }
    const uint64_t evictionTime = mCurrentFrame - TIME_BEFORE_EVICTION;

    decltype(mStages) freeStages;
    freeStages.swap(mStages);
    uint8_t freeStageCount = 0;  // Assuming we'll never have > 255 free stages
    for (auto& pair : freeStages) {
        // First, find any stages that have no segments within them.
        if (pair.second->isSafeToReset()) {
            if (++freeStageCount > MAX_EMPTY_STAGES_TO_RETAIN) {
#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
                FVK_LOGD << "Destroying a staging buffer with hndl " << pair.second->buffer()
                         << utils::io::endl;
#endif
                destroyStage(pair.second);
                continue;
            }

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
            if (pair.first == 0) {
                FVK_LOGD << "Recycling an unused staging buffer with hndl " << pair.second->buffer()
                         << utils::io::endl;
            }
#endif

            // Note - this segment is free, make sure the structure is cleared
            // and reinsert it into our free stage list.
            pair.second->reset();
            mStages.insert({ pair.second->capacity(), pair.second });
        } else {
            mStages.insert(pair);
        }
    }

    // Keep free large stages only while recently used, so that recurring large uploads reuse
    // their allocations without pinning one-off spikes.
    for (auto iter = mFreeLargeStages.begin(); iter != mFreeLargeStages.end();) {
        if (iter->second.lastUsed < evictionTime) {
#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
            FVK_LOGD << "Destroying a large staging buffer with hndl "
                     << iter->second.stage->buffer() << utils::io::endl;
#endif
            destroyStage(iter->second.stage);
            iter = mFreeLargeStages.erase(iter);
        } else {
            ++iter;
        }
    }

    // Destroy images that have not been used for several frames.
    decltype(mFreeImages) freeImages;
    freeImages.swap(mFreeImages);
    for (auto image : freeImages) {
        if (image->mLastAccessed < evictionTime) {
            vmaDestroyImage(mAllocator, image->image(), image->memory());
            delete image;
        } else {
            mFreeImages.insert(image);
        }
    }

    FVK_SYSTRACE_END();
}

void VulkanStagePool::terminate() noexcept {
    for (auto& pair : mStages) {
        destroyStage(pair.second);
    }
    mStages.clear();

    for (auto& pair : mFreeLargeStages) {
        destroyStage(pair.second.stage);
    }
    mFreeLargeStages.clear();

    for (auto image : mFreeImages) {
        vmaDestroyImage(mAllocator, image->image(), image->memory());
        delete image;
    }
    mFreeImages.clear();
}

} // namespace filament::backend
