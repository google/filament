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

#include <utils/compiler.h>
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

VulkanStage::Segment::~Segment() {
    if (UTILS_UNLIKELY(mReturnPool != nullptr)) {
        mReturnPool->recycleLargeStage(mParentStage);
    } else {
        mParentStage->releaseSegment();
    }
}

void VulkanStage::releaseSegment() noexcept {
    assert_invariant(mActiveSegmentCount > 0);
    --mActiveSegmentCount;
}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStage::acquireSegment(
        fvkmemory::ResourceManager* resManager, uint32_t segmentOffset, uint32_t numBytes) {
    assert_invariant(segmentOffset >= mCurrentOffset);
    assert_invariant(numBytes <= mCapacity && segmentOffset <= mCapacity - numBytes);
    auto segment = fvkmemory::resource_ptr<Segment>::construct(resManager, this, numBytes,
            segmentOffset);
    ++mActiveSegmentCount;
    mCurrentOffset = segmentOffset + numBytes;
    return segment;
}

VulkanStagePool::VulkanStagePool(VmaAllocator allocator, fvkmemory::ResourceManager* resManager,
        VulkanCommands* commands, VkPhysicalDevice physicalDevice,
        const VkPhysicalDeviceLimits* deviceLimits)
        : mAllocator(allocator),
          mResManager(resManager),
          mCommands(commands),
          mPhysicalDevice(physicalDevice),
          mDeviceLimits(deviceLimits) {
    mStages.reserve(4);
}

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

    // Scan for the stage with the tightest remaining space that fits after alignment.
    // All standard stages have identical capacity (STAGE_SIZE), so minimizing pre-alignment
    // remaining space also minimizes post-alignment remaining space.
    VulkanStage* pStage = nullptr;
    uint32_t segmentOffset = 0;
    uint32_t bestRemaining = 0;
    for (VulkanStage* stage : mStages) {
        uint32_t const remaining = stage->capacity() - stage->currentOffset();
        if (remaining < numBytes || (pStage && remaining >= bestRemaining)) {
            continue;
        }
        VkDeviceSize const offset = alignValue(stage->currentOffset(), alignment);
        if (stage->capacity() >= offset + numBytes) {
            bestRemaining = remaining;
            segmentOffset = uint32_t(offset);
            pStage = stage;
        }
    }

    if (!pStage) {
        pStage = allocateNewStage(STAGE_SIZE);
        mStages.push_back(pStage);
    }

    // Note: this allocation updates `currentOffset` and active segment count within
    // the parent stage. When destroyed, the segment decrements the active segment count.
    return pStage->acquireSegment(mResManager, segmentOffset, numBytes);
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

    // The segment is not tracked by the stage's active segment count; instead, its release returns
    // the whole stage to the free map.
    return fvkmemory::resource_ptr<VulkanStage::Segment>::construct(mResManager, pStage,
            numBytes, 0, this);
}

void VulkanStagePool::recycleLargeStage(VulkanStage* stage) noexcept {
    mFreeLargeStages.insert({ stage->capacity(), { stage, mCurrentFrame } });
}

VkDeviceSize VulkanStagePool::alignToNonCoherentAtomSize(VkDeviceSize bytes) {
    VkDeviceSize alignment = mDeviceLimits->nonCoherentAtomSize;
    return alignValue(bytes, alignment);
}

VulkanStage* VulkanStagePool::allocateNewStage(uint32_t capacity) {
    VkBufferCreateInfo bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = alignToNonCoherentAtomSize(capacity),
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    // Give large stages a dedicated VkDeviceMemory so that vmaDestroyBuffer() returns the memory
    // directly to the driver on eviction instead of leaving a large empty VMA block retained in
    // the pool.
    VmaAllocationCreateInfo allocInfo{
        .flags = capacity > STAGE_SIZE
                ? VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)
                : 0,
        .usage = VMA_MEMORY_USAGE_CPU_ONLY,
    };
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation memory = nullptr;
    VkResult result =
            vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &memory, nullptr);
    // Fall back to a standard VMA allocation if dedicated allocation fails.
    if (result != VK_SUCCESS && allocInfo.flags != 0) {
        allocInfo.flags = 0;
        result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &memory, nullptr);
    }

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
    if (result != VK_SUCCESS) {
        FVK_LOGE << "Allocation error: " << result;
    } else {
        FVK_LOGD << "Allocated stage with hndl " << buffer;
    }
#endif

    void* pMapping = nullptr;
    if (result == VK_SUCCESS) {
        result = vmaMapMemory(mAllocator, memory, &pMapping);

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
        if (result != VK_SUCCESS) {
            FVK_LOGE << "Memory mapping erryr: " << result << utils::io::endl;
        }
#endif
    }
    (void) result;

    return new VulkanStage(memory, buffer, capacity, pMapping);
}

void VulkanStagePool::destroyStage(VulkanStage const* stage) {
    assert(stage->isSafeToReset());  // Ensure all segments have been reset already.
    vmaUnmapMemory(mAllocator, stage->memory());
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
            this->mFreeImages.push_back(image);
        };
        return fvkmemory::resource_ptr<VulkanStageImage::Resource>::construct(
            this->mResManager, image, recycleFn);
    };

    // Scan from the back so the most recently released matching image is reused first; taking from
    // the front while appending to the back would rotate through surplus images of the same size
    // and keep refreshing their timestamps past gc() eviction.
    const VkFormat vkformat = fvkutils::getVkFormat(format, type);
    for (size_t i = mFreeImages.size(); i-- > 0;) {
        VulkanStageImage* stageImage = mFreeImages[i];
        if (stageImage->format() == vkformat && stageImage->width() == width &&
                stageImage->height() == height) {
            mFreeImages.erase(mFreeImages.begin() + i);
            stageImage->mLastAccessed = mCurrentFrame;
            return wrapAsResource(stageImage);
        }
    }

    VkImageTiling const tiling = getStageImageTiling(vkformat);
    bool const isLinear = tiling == VK_IMAGE_TILING_LINEAR;

    VkImageCreateInfo const imageInfo = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = vkformat,
        .extent = { width, height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = tiling,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT };

    // Linear images are written to directly by the host. Optimal images are filled on the GPU
    // from a staging buffer, so they can live in device-local memory.
    const VmaAllocationCreateInfo allocInfo{
        .flags = isLinear ? VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_MAPPED_BIT) : 0,
        .usage = isLinear ? VMA_MEMORY_USAGE_CPU_TO_GPU : VMA_MEMORY_USAGE_GPU_ONLY,
    };

    VkImage image;
    VmaAllocation memory;
    UTILS_UNUSED const VkResult result = vmaCreateImage(mAllocator, &imageInfo, &allocInfo,
            &image, &memory, nullptr);

    assert_invariant(result == VK_SUCCESS);

    VkImageAspectFlags const aspectFlags = fvkutils::getImageAspect(vkformat);
    VkCommandBuffer const cmdbuffer = mCommands->get().buffer();

    VulkanStageImage* stageImage =
            new VulkanStageImage(vkformat, width, height, tiling, memory, image, mCurrentFrame);

    fvkutils::transitionLayout(cmdbuffer, {
            .image = stageImage->image(),
            .oldLayout = VulkanLayout::UNDEFINED,
            // TRANSFER_SRC because we're about to blit this to the actual texture.
            .newLayout = VulkanLayout::TRANSFER_SRC,
            .subresources = { aspectFlags, 0, 1, 0, 1 },
        });

    return wrapAsResource(stageImage);
}

void VulkanStagePool::reclaimCompleted() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("stagepool::reclaimCompleted");

    for (VulkanStage* stage : mStages) {
        if (stage->isSafeToReset()) {
            stage->reset();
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

    size_t keep = 0;
    for (size_t i = 0; i < mStages.size(); ++i) {
        VulkanStage* stage = mStages[i];
        if (stage->isSafeToReset()) {
            destroyStage(stage);
        } else {
            mStages[keep++] = stage;
        }
    }
    mStages.resize(keep);

    for (VulkanStageImage* image : mFreeImages) {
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

    size_t keepStages = 0;
    uint32_t freeStageCount = 0;
    for (size_t i = 0; i < mStages.size(); ++i) {
        VulkanStage* stage = mStages[i];
        // First, find any stages that have no segments within them.
        if (stage->isSafeToReset()) {
            if (++freeStageCount > MAX_EMPTY_STAGES_TO_RETAIN) {
#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
                FVK_LOGD << "Destroying a staging buffer with hndl " << stage->buffer()
                         << utils::io::endl;
#endif
                destroyStage(stage);
                continue;
            }

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
            if (stage->currentOffset() == stage->capacity()) {
                FVK_LOGD << "Recycling an unused staging buffer with hndl " << stage->buffer()
                         << utils::io::endl;
            }
#endif

            // Note - this stage has no live segments; reset its offset for reuse.
            stage->reset();
        }
        mStages[keepStages++] = stage;
    }
    mStages.resize(keepStages);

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
    size_t keepImages = 0;
    for (size_t i = 0; i < mFreeImages.size(); ++i) {
        VulkanStageImage* image = mFreeImages[i];
        if (image->mLastAccessed < evictionTime) {
            vmaDestroyImage(mAllocator, image->image(), image->memory());
            delete image;
        } else {
            mFreeImages[keepImages++] = image;
        }
    }
    mFreeImages.resize(keepImages);

    FVK_SYSTRACE_END();
}

void VulkanStagePool::terminate() noexcept {
    for (VulkanStage* stage : mStages) {
        destroyStage(stage);
    }
    mStages.clear();

    for (auto& pair : mFreeLargeStages) {
        destroyStage(pair.second.stage);
    }
    mFreeLargeStages.clear();

    for (VulkanStageImage* image : mFreeImages) {
        vmaDestroyImage(mAllocator, image->image(), image->memory());
        delete image;
    }
    mFreeImages.clear();
}

} // namespace filament::backend
