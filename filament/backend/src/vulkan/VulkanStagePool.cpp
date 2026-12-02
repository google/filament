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
#include <chrono>
#include <limits>
#include <memory>
#include <vector>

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

// Uploads are bursty, so keep one empty shared stage, and keep free large stages only while they
// were used within the last TIME_BEFORE_EVICTION frames, so that recurring large uploads reuse
// their allocations without pinning one-off spikes.
class UploadEvictionPolicy final : public VulkanStageEvictionPolicy {
public:
    void selectEvictions(std::vector<IdleStage>& idleStages, uint64_t currentFrame,
            std::chrono::steady_clock::time_point) const override {
        // Skip the first few frames to avoid wrapping unsigned integers.
        if (currentFrame <= TIME_BEFORE_EVICTION) {
            return;
        }
        uint64_t const evictionTime = currentFrame - TIME_BEFORE_EVICTION;
        uint32_t idleSharedStageCount = 0;
        for (auto& idle : idleStages) {
            idle.evict = idle.large ? idle.stage->lastUsedFrame() < evictionTime
                                    : ++idleSharedStageCount > MAX_EMPTY_STAGES_TO_RETAIN;
        }
    }
};

// Readbacks (one per view every frame, or picking) repeat the same requests, so keep idle stages
// for a wall-clock duration, then trim the largest idle stages until within an idle-byte budget.
// Wall-clock time is used rather than a frame count because the number of gc() calls per frame
// varies (e.g. one per renderStandaloneView()); idle stages have no segment in flight.
class ReadbackEvictionPolicy final : public VulkanStageEvictionPolicy {
public:
    ReadbackEvictionPolicy(std::chrono::steady_clock::duration evictionDuration,
            uint64_t maxIdleBytes) noexcept
        : mEvictionDuration(evictionDuration),
          mMaxIdleBytes(maxIdleBytes) {}

    void selectEvictions(std::vector<IdleStage>& idleStages, uint64_t,
            std::chrono::steady_clock::time_point now) const override {
        uint64_t idleBytes = 0;
        for (auto& idle : idleStages) {
            idle.evict = now - idle.stage->lastUsedTime() >= mEvictionDuration;
            if (!idle.evict) {
                idleBytes += idle.stage->capacity();
            }
        }
        if (idleBytes <= mMaxIdleBytes) {
            return;
        }
        std::vector<IdleStage*> retained;
        for (auto& idle : idleStages) {
            if (!idle.evict) {
                retained.push_back(&idle);
            }
        }
        std::stable_sort(retained.begin(), retained.end(), [](auto const* a, auto const* b) {
            return a->stage->capacity() > b->stage->capacity();
        });
        for (IdleStage* idle : retained) {
            if (idleBytes <= mMaxIdleBytes) {
                break;
            }
            idle->evict = true;
            idleBytes -= idle->stage->capacity();
        }
    }

private:
    std::chrono::steady_clock::duration const mEvictionDuration;
    uint64_t const mMaxIdleBytes;
};

constexpr VulkanStageBufferPool::Config UPLOAD_CONFIG = {
    .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    .memoryUsage = VMA_MEMORY_USAGE_CPU_ONLY,
    .allocationFlags = 0,
    .requiredMemoryFlags = 0,
    .alignToNonCoherentAtomSize = true,
};

// The host reads readback stages, so require coherent memory and let VMA prefer a HOST_CACHED
// memory type. Coherent memory is never flushed, so sizes need no nonCoherentAtomSize rounding.
constexpr VulkanStageBufferPool::Config READBACK_CONFIG = {
    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    .memoryUsage = VMA_MEMORY_USAGE_AUTO,
    .allocationFlags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
    .requiredMemoryFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    .alignToNonCoherentAtomSize = false,
};

}// namespace

VulkanStageEvictionPolicy::~VulkanStageEvictionPolicy() = default;

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStage::acquireSegment(
        fvkmemory::ResourceManager* resManager, uint32_t segmentOffset, uint32_t numBytes) {
    assert_invariant(numBytes <= mCapacity && segmentOffset <= mCapacity - numBytes);
    auto segment = fvkmemory::resource_ptr<Segment>::construct(resManager, this, numBytes,
            segmentOffset, [this](uint32_t offset) {
                mSegments.erase(offset);
                // Record when the stage actually became idle (matching acquireLargeStage()).
                // Otherwise a stage kept busy longer than the eviction duration without an
                // intervening gc() would carry a stale timestamp and be evicted immediately on
                // the next gc() once its last segment is released.
                if (mSegments.empty()) {
                    mLastUsedTime = std::chrono::steady_clock::now();
                }
            });
    mSegments.insert({ segmentOffset, segment.get() });
    mCurrentOffset = segmentOffset + numBytes;
    return segment;
}

VulkanStageBufferPool::VulkanStageBufferPool(VmaAllocator allocator,
        fvkmemory::ResourceManager* resManager, VkPhysicalDeviceLimits const* deviceLimits,
        Config const& config, std::unique_ptr<VulkanStageEvictionPolicy> evictionPolicy)
        : mAllocator(allocator),
          mResManager(resManager),
          mDeviceLimits(deviceLimits),
          mConfig(config),
          mEvictionPolicy(std::move(evictionPolicy)) {}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStageBufferPool::acquire(
        size_t requestedBytes, uint32_t alignment) {
    // Stages track capacities and offsets in 32 bits. FTexture::setImageCommon caps texture
    // uploads at INT32_MAX bytes, so the request still fits after alignment.
    assert_invariant(requestedBytes <= std::numeric_limits<uint32_t>::max());

    // Apply alignment to the byte count to ensure that, when we later flush
    // data written by the host, we only flush the atoms that we modified, and
    // no adjacent atoms.
    VkDeviceSize const alignedBytes = mConfig.alignToNonCoherentAtomSize
            ? alignValue(requestedBytes, mDeviceLimits->nonCoherentAtomSize)
            : requestedBytes;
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
    VulkanStage* pStage = nullptr;
    uint32_t segmentOffset = 0;
    while (iter != mStages.end()) {
        VulkanStage* const candidate = iter->second;
        VkDeviceSize const offset = alignValue(candidate->currentOffset(), alignment);

        // Check if there's space.
        if (candidate->capacity() >= offset + numBytes) {
            // This buffer has enough space.
            segmentOffset = uint32_t(offset);
            pStage = candidate;
            mStages.erase(iter);
            break;
        }

        // This buffer wasn't suitable. Check the next larger one.
        ++iter;
    }

    if (!pStage) {
        // A stage whose segments have all been released since the last gc() is safe to reset.
        // Every shared stage has STAGE_SIZE capacity, so any such stage fits.
        for (auto it = mStages.begin(); it != mStages.end(); ++it) {
            if (it->second->isSafeToReset()) {
                pStage = it->second;
                mStages.erase(it);
                pStage->reset();
                segmentOffset = 0;
                break;
            }
        }
    }

    if (!pStage) {
        pStage = allocateNewStage(STAGE_SIZE);
        if (UTILS_UNLIKELY(!pStage)) {
            return {};
        }
    }

    pStage->mLastUsedFrame = mCurrentFrame;
    pStage->mLastUsedTime = std::chrono::steady_clock::now();

    // Note: this allocation updates `currentOffset` and `segments` within
    // the parent stage. When destroyed, it will update `segments`.
    fvkmemory::resource_ptr<VulkanStage::Segment> pSegment =
            pStage->acquireSegment(mResManager, segmentOffset, numBytes);

    // Reinsert the stage with its remaining capacity.
    mStages.insert({ pStage->capacity() - pStage->currentOffset(), pStage });

    return pSegment;
}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStageBufferPool::acquireLargeStage(
        uint32_t numBytes) {
    assert_invariant(numBytes > STAGE_SIZE);

    // Candidates for reuse are the free large stages that fit, with capacity slack capped at 2x
    // so that a one-off large allocation is not pinned by smaller recurring requests. In the map,
    // they form the key range [numBytes, 2 * numBytes].
    auto const first = mFreeLargeStages.lower_bound(numBytes);
    auto const last = mFreeLargeStages.upper_bound(uint32_t(
            std::min<uint64_t>(2 * uint64_t(numBytes), std::numeric_limits<uint32_t>::max())));

    // Among the candidates, reuse the most recently released stage (lastUsedFrame greatest among
    // candidates), not the first one in the range. Within a key, a multimap keeps insertion order,
    // so the first entry is the oldest one. Picking it would make a single recurring request rotate
    // through all surplus stages left over from a burst, refreshing each one's lastUsedFrame so
    // that gc() never evicts any of them. Always picking the most recent stage instead keeps
    // reusing the same stage, and lets the surplus stages sit idle until gc() evicts them.
    // On a tie (released in the same frame), prefer the smaller capacity (the earlier key), and
    // within one capacity the later insertion, i.e. the stage released last.
    // The free list holds few large stages, so a linear scan is cheap.
    auto best = last;
    for (auto iter = first; iter != last; ++iter) {
        if (best == last || iter->second->lastUsedFrame() > best->second->lastUsedFrame() ||
                (iter->second->lastUsedFrame() == best->second->lastUsedFrame() &&
                        iter->first == best->first)) {
            best = iter;
        }
    }

    VulkanStage* pStage = nullptr;
    if (best != last) {
        pStage = best->second;
        mFreeLargeStages.erase(best);
    } else {
        pStage = allocateNewStage(numBytes);
        if (UTILS_UNLIKELY(!pStage)) {
            return {};
        }
    }

    // The segment is not tracked by the stage's segment list; instead, its release returns the
    // whole stage to the free map.
    return fvkmemory::resource_ptr<VulkanStage::Segment>::construct(mResManager, pStage,
            numBytes, 0, [this, pStage](uint32_t) {
                pStage->mLastUsedFrame = mCurrentFrame;
                pStage->mLastUsedTime = std::chrono::steady_clock::now();
                mFreeLargeStages.insert({ pStage->capacity(), pStage });
            });
}

VulkanStage* VulkanStageBufferPool::allocateNewStage(uint32_t capacity) {
    VkBufferCreateInfo const bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = alignValue(capacity, mDeviceLimits->nonCoherentAtomSize),
        .usage = mConfig.usage,
    };
    // Give large stages a dedicated VkDeviceMemory so that vmaDestroyBuffer() returns the memory
    // directly to the driver on eviction instead of leaving a large empty VMA block retained in
    // the pool.
    VmaAllocationCreateInfo allocInfo{
        .flags = mConfig.allocationFlags,
        .usage = mConfig.memoryUsage,
        .requiredFlags = mConfig.requiredMemoryFlags,
    };
    if (capacity > STAGE_SIZE) {
        allocInfo.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation memory = nullptr;
    VkResult result =
            vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &memory, nullptr);
    // Fall back to a standard VMA allocation if dedicated allocation fails.
    if (result != VK_SUCCESS && (allocInfo.flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)) {
        allocInfo.flags &= ~VmaAllocationCreateFlags(VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT);
        result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo, &buffer, &memory, nullptr);
    }

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
    if (result != VK_SUCCESS) {
        FVK_LOGE << "Allocation error: " << result;
    } else {
        FVK_LOGD << "Allocated stage with hndl " << buffer;
    }
#endif

    if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
        return nullptr;
    }

    VkMemoryPropertyFlags memoryProperties = 0;
    vmaGetAllocationMemoryProperties(mAllocator, memory, &memoryProperties);
    bool const hostCached = (memoryProperties & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
    if ((mConfig.allocationFlags & VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) && !hostCached) {
        FVK_LOGW << "VK_MEMORY_PROPERTY_HOST_CACHED_BIT is not available for a host-read stage; "
                    "readPixels reshapes through a cached bounce copy";
    }

    void* pMapping = nullptr;
    result = vmaMapMemory(mAllocator, memory, &pMapping);

#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
    if (result != VK_SUCCESS) {
        FVK_LOGE << "Memory mapping error: " << result << utils::io::endl;
    }
#endif

    if (UTILS_UNLIKELY(result != VK_SUCCESS)) {
        vmaDestroyBuffer(mAllocator, buffer, memory);
        return nullptr;
    }

    return new VulkanStage(memory, buffer, capacity, pMapping, hostCached);
}

void VulkanStageBufferPool::destroyStage(VulkanStage const* stage) {
    assert(stage->isSafeToReset());  // Ensure all segments have been reset already.
#if FVK_ENABLED(FVK_DEBUG_STAGING_ALLOCATION)
    FVK_LOGD << "Destroying a staging buffer with hndl " << stage->buffer() << utils::io::endl;
#endif
    vmaUnmapMemory(mAllocator, stage->memory());
    vmaDestroyBuffer(mAllocator, stage->buffer(), stage->memory());
    delete stage;
}

void VulkanStageBufferPool::reclaimCompleted() noexcept {
    decltype(mStages) stages;
    stages.swap(mStages);
    for (auto& [key, stage] : stages) {
        if (stage->isSafeToReset()) {
            stage->reset();
            mStages.insert({ stage->capacity(), stage });
        } else {
            mStages.insert({ key, stage });
        }
    }
}

void VulkanStageBufferPool::evictAll() noexcept {
    decltype(mStages) stages;
    stages.swap(mStages);
    for (auto& [key, stage] : stages) {
        if (stage->isSafeToReset()) {
            destroyStage(stage);
        } else {
            mStages.insert({ key, stage });
        }
    }

    for (auto& [capacity, stage] : mFreeLargeStages) {
        destroyStage(stage);
    }
    mFreeLargeStages.clear();
}

void VulkanStageBufferPool::gc() noexcept {
    ++mCurrentFrame;
    auto const now = std::chrono::steady_clock::now();

    mIdleStages.clear();
    decltype(mStages) stages;
    stages.swap(mStages);
    for (auto& [key, stage] : stages) {
        if (stage->isSafeToReset()) {
            mIdleStages.push_back({ .stage = stage, .large = false });
        } else {
            stage->mLastUsedFrame = mCurrentFrame;
            stage->mLastUsedTime = now;
            mStages.insert({ key, stage });
        }
    }
    for (auto& [capacity, stage] : mFreeLargeStages) {
        mIdleStages.push_back({ .stage = stage, .large = true });
    }
    mFreeLargeStages.clear();

    mEvictionPolicy->selectEvictions(mIdleStages, mCurrentFrame, now);

    for (auto const& idle : mIdleStages) {
        if (idle.evict) {
            destroyStage(idle.stage);
        } else if (idle.large) {
            mFreeLargeStages.insert({ idle.stage->capacity(), idle.stage });
        } else {
            // This stage is free; clear it and reinsert it with its full capacity.
            idle.stage->reset();
            mStages.insert({ idle.stage->capacity(), idle.stage });
        }
    }
    mIdleStages.clear();
}

void VulkanStageBufferPool::terminate() noexcept {
    for (auto& [key, stage] : mStages) {
        destroyStage(stage);
    }
    mStages.clear();

    for (auto& [capacity, stage] : mFreeLargeStages) {
        destroyStage(stage);
    }
    mFreeLargeStages.clear();
}

VulkanStagePool::VulkanStagePool(VmaAllocator allocator, fvkmemory::ResourceManager* resManager,
        VulkanCommands* commands, VkPhysicalDevice physicalDevice,
        VkPhysicalDeviceLimits const* deviceLimits,
        std::chrono::steady_clock::duration readbackEvictionDuration, uint64_t readbackMaxIdleBytes)
        : mAllocator(allocator),
          mResManager(resManager),
          mCommands(commands),
          mPhysicalDevice(physicalDevice),
          mUploadStages(allocator, resManager, deviceLimits, UPLOAD_CONFIG,
                  std::make_unique<UploadEvictionPolicy>()),
          mReadbackStages(allocator, resManager, deviceLimits, READBACK_CONFIG,
                  std::make_unique<ReadbackEvictionPolicy>(readbackEvictionDuration,
                          readbackMaxIdleBytes)) {}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStagePool::acquireStage(size_t requestedBytes,
        uint32_t alignment) {
    fvkmemory::resource_ptr<VulkanStage::Segment> segment =
            mUploadStages.acquire(requestedBytes, alignment);
    FILAMENT_CHECK_POSTCONDITION(segment) << "VulkanStagePool: unable to allocate a stage of "
                                          << requestedBytes << " bytes.";
    return segment;
}

fvkmemory::resource_ptr<VulkanStage::Segment> VulkanStagePool::acquireReadbackStage(
        size_t requestedBytes, uint32_t alignment) {
    return mReadbackStages.acquire(requestedBytes, alignment);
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
    for (auto stageImage : mFreeImages) {
        if (stageImage->format() == vkformat && stageImage->width() == width && stageImage->height() == height) {
            mFreeImages.erase(stageImage);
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

    mUploadStages.reclaimCompleted();
    mReadbackStages.reclaimCompleted();

    FVK_SYSTRACE_END();
}

// Unlike gc(), which retains stages and images according to their eviction policies, evictAll()
// immediately destroys every idle stage and every unused image regardless of age. Unlike
// terminate(), stages with in-flight segments (!isSafeToReset()) are preserved so GPU work can
// finish safely.
void VulkanStagePool::evictAll() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("stagepool::evictAll");

    mUploadStages.evictAll();
    mReadbackStages.evictAll();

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

    mUploadStages.gc();
    mReadbackStages.gc();

    // Skip the first few frames to avoid wrapping unsigned integers.
    if (++mCurrentFrame > TIME_BEFORE_EVICTION) {
        uint64_t const evictionTime = mCurrentFrame - TIME_BEFORE_EVICTION;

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
    }

    FVK_SYSTRACE_END();
}

void VulkanStagePool::terminate() noexcept {
    mUploadStages.terminate();
    mReadbackStages.terminate();

    for (auto image : mFreeImages) {
        vmaDestroyImage(mAllocator, image->image(), image->memory());
        delete image;
    }
    mFreeImages.clear();
}

} // namespace filament::backend
