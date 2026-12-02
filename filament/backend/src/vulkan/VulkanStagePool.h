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

#ifndef TNT_FILAMENT_BACKEND_VULKANSTAGEPOOL_H
#define TNT_FILAMENT_BACKEND_VULKANSTAGEPOOL_H

#include "VulkanMemory.h"

#include "vulkan/memory/Resource.h"
#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"

#include <backend/DriverEnums.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <stddef.h>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend {

class VulkanCommands;

// Object representing a shared CPU-GPU staging area, which can be subdivided
// into smaller buffers as needed.
class VulkanStage {
public:
    VulkanStage(VmaAllocation memory, VkBuffer buffer, uint32_t capacity, void* mapping,
            bool hostCached = false)
        : mMemory(memory),
          mBuffer(buffer),
          mCapacity(capacity),
          mMapping(mapping),
          mHostCached(hostCached) {}

    ~VulkanStage() = default;
    VulkanStage(const VulkanStage& other) = delete;
    VulkanStage(VulkanStage&& other) = delete;
    VulkanStage& operator=(const VulkanStage& other) = delete;
    VulkanStage& operator=(VulkanStage&& other) = delete;

    class Segment : public fvkmemory::Resource {
    public:
        using OnRecycle = std::function<void(uint32_t offset)>;

        Segment(VulkanStage* parentStage, uint32_t capacity, uint32_t offset,
                OnRecycle&& onRecycleFn)
            : mParentStage(parentStage),
              mCapacity(capacity),
              mOffset(offset),
              mOnRecycleFn(std::move(onRecycleFn)) {}

        ~Segment() {
            recycle();
        }

        // Should not be copying this around.
        Segment(const Segment& other) = delete;
        Segment(Segment&& other) = delete;
        Segment& operator=(const Segment& other) = delete;
        Segment& operator=(Segment&& other) = delete;

        // Invokes and clears the recycle callback immediately, returning the backing range or
        // stage to the pool without waiting for ResourceManager::gc() to destroy this Segment.
        // Idempotent; callers must ensure no GPU or host access to the segment remains.
        void recycle() {
            if (OnRecycle fn = std::exchange(mOnRecycleFn, nullptr)) {
                fn(offset());
            }
        }

        inline VulkanStage* parentStage() const { return mParentStage; }
        inline VkBuffer buffer() const { return parentStage()->buffer(); }
        inline VmaAllocation memory() const { return parentStage()->memory(); }
        inline bool isHostCached() const { return parentStage()->isHostCached(); }
        inline uint32_t capacity() const { return mCapacity; }
        inline uint32_t offset() const { return mOffset; }

        inline void* mapping() const {
            return reinterpret_cast<void*>(
                    reinterpret_cast<char*>(mParentStage->mapping()) + offset());
        }

    private:
        // Ensure parent class can access the terminate method.
        friend class VulkanStage;

        VulkanStage* const mParentStage;
        const uint32_t mCapacity;
        const uint32_t mOffset;
        OnRecycle mOnRecycleFn;
    };

    inline VmaAllocation memory() const { return mMemory; }
    inline VkBuffer buffer() const { return mBuffer; }
    inline bool isHostCached() const { return mHostCached; }
    inline uint32_t capacity() const { return mCapacity; }
    inline void* mapping() const { return mMapping; }

    // The VulkanStageBufferPool frame and the time at which this stage was last seen in use.
    inline uint64_t lastUsedFrame() const { return mLastUsedFrame; }
    inline std::chrono::steady_clock::time_point lastUsedTime() const { return mLastUsedTime; }

    inline uint32_t currentOffset() { return mCurrentOffset; }

    inline bool isSafeToReset() const { return mSegments.empty(); }

    inline void reset() { mCurrentOffset = 0; }

    // Marks a region of the block as "in-use", and provides information about
    // the allocated region to the caller. Note: this assumes that numBytes
    // is aligned to the physical device's nonCoherentAtomSize.
    // Takes the offset to use as the segment's start offset. It is assumed
    // that this is greater than the segment's current offset, and it is
    // undefined behavior if not.
    fvkmemory::resource_ptr<Segment> acquireSegment(fvkmemory::ResourceManager* resManager,
            uint32_t segmentOffset, uint32_t numBytes);

private:
    friend class VulkanStageBufferPool;
    friend struct VulkanStagePoolTestPeer;

    const VmaAllocation mMemory;
    const VkBuffer mBuffer;
    const uint32_t mCapacity;

    void* mMapping;
    bool const mHostCached;

    uint32_t mCurrentOffset = 0;
    uint64_t mLastUsedFrame = 0;
    std::chrono::steady_clock::time_point mLastUsedTime{};

    // Maps the start offset of a vulkan stage block to the stage block,
    // for easy deletions later. This is managed by the blocks themselves, in an
    // RAII pattern, during construction and destruction.
    std::unordered_map<uint32_t, Segment*> mSegments;
};

class VulkanStageImage {
  public:
    class Resource : public fvkmemory::Resource {
      public:
        using RecycleFn = std::function<void(VulkanStageImage*)>;

        Resource(VulkanStageImage* image, RecycleFn&& onRecycleFn)
            : mImage(image),
              mOnRecycleFn(onRecycleFn)
        {}

        ~Resource() {
            if (mOnRecycleFn) {
                mOnRecycleFn(mImage);
            }
        }

        inline VkFormat format() const { return mImage->format(); }
        inline uint32_t width() const { return mImage->width(); }
        inline uint32_t height() const { return mImage->height(); }
        inline VmaAllocation memory() const { return mImage->memory(); }
        inline VkImage image() const { return mImage->image(); }
        inline VkImageTiling tiling() const { return mImage->tiling(); }

    private:
        Resource() = delete;
        Resource(const Resource& other) = delete;
        Resource(Resource&& other) = delete;
        Resource& operator=(const Resource& other) = delete;
        Resource& operator=(Resource&& other) = delete;

        VulkanStageImage* const mImage;
        RecycleFn mOnRecycleFn;
    };

    VulkanStageImage(VkFormat format, uint32_t width, uint32_t height, VkImageTiling tiling,
            VmaAllocation memory, VkImage image, uint64_t lastAccessed)
            : mFormat(format),
              mWidth(width),
              mHeight(height),
              mTiling(tiling),
              mMemory(memory),
              mImage(image),
              mLastAccessed(lastAccessed) {}

    VulkanStageImage(const VulkanStageImage& other) = delete;
    VulkanStageImage(VulkanStageImage&& other) = delete;
    VulkanStageImage& operator=(const VulkanStageImage& other) = delete;
    VulkanStageImage& operator=(VulkanStageImage&& other) = delete;

    inline VkFormat format() const { return mFormat; }
    inline uint32_t width() const { return mWidth; }
    inline uint32_t height() const { return mHeight; }
    inline VmaAllocation memory() const { return mMemory; }
    inline VkImage image() const { return mImage; }

    // VK_IMAGE_TILING_LINEAR images are host-mapped and can be written to directly.
    // VK_IMAGE_TILING_OPTIMAL images are device-local and must be filled with a buffer-to-image
    // copy. The latter is used when the device does not support VK_FORMAT_FEATURE_BLIT_SRC_BIT
    // for the format with linear tiling.
    inline VkImageTiling tiling() const { return mTiling; }

private:
    const VkFormat mFormat;
    const uint32_t mWidth;
    const uint32_t mHeight;
    const VkImageTiling mTiling;
    const VmaAllocation mMemory;
    const VkImage mImage;

    uint64_t mLastAccessed;
    // Denote as a friend so that it can update mLastAccessed.
    friend class VulkanStagePool;
};

// Decides which idle stages a VulkanStageBufferPool destroys in gc(). VulkanStagePool.cpp defines
// one policy for uploads and one for readbacks.
class VulkanStageEvictionPolicy {
public:
    struct IdleStage {
        VulkanStage* stage;
        // True for a large stage (> STAGE_SIZE), which backs a single segment at a time.
        bool large;
        // Set by selectEvictions() for each stage that gc() should destroy.
        bool evict = false;
    };

    virtual ~VulkanStageEvictionPolicy();

    // Marks the stages to destroy. idleStages lists every stage that has no live segment: the shared
    // stages in pool order, followed by the free large stages.
    virtual void selectEvictions(std::vector<IdleStage>& idleStages, uint64_t currentFrame,
            std::chrono::steady_clock::time_point now) const = 0;
};

// A pool of host-mapped VkBuffer stages, in two tiers:
//  - Requests up to STAGE_SIZE are sub-allocated from shared STAGE_SIZE stages, so that many small
//    requests (e.g. 1x1 picking readbacks) do not each create a VkBuffer.
//  - Larger requests each take a whole large stage, which goes back to a free list as soon as its
//    segment is released. A small request never lands on (and pins) a large stage.
// The buffer and memory flags come from a Config, and which idle stages are destroyed is decided by
// a VulkanStageEvictionPolicy. This class is NOT thread-safe.
class VulkanStageBufferPool {
public:
    struct Config {
        VkBufferUsageFlags usage;
        VmaMemoryUsage memoryUsage;
        VmaAllocationCreateFlags allocationFlags;
        VkMemoryPropertyFlags requiredMemoryFlags;
        // Rounds request sizes up to nonCoherentAtomSize, so that flushing host writes to
        // non-coherent memory never touches an adjacent segment.
        bool alignToNonCoherentAtomSize;
    };

    VulkanStageBufferPool(VmaAllocator allocator, fvkmemory::ResourceManager* resManager,
            VkPhysicalDeviceLimits const* deviceLimits, Config const& config,
            std::unique_ptr<VulkanStageEvictionPolicy> evictionPolicy);

    VulkanStageBufferPool(VulkanStageBufferPool const&) = delete;
    VulkanStageBufferPool& operator=(VulkanStageBufferPool const&) = delete;

    // Finds or creates a segment of at least requestedBytes, whose offset is a multiple of
    // alignment. requestedBytes must fit in 32 bits after alignment. Returns an empty pointer if
    // the allocation fails.
    fvkmemory::resource_ptr<VulkanStage::Segment> acquire(size_t requestedBytes,
            uint32_t alignment);

    // Resets the shared stages that have no live segment, without destroying any stage.
    void reclaimCompleted() noexcept;

    // Destroys every stage that has no live segment.
    void evictAll() noexcept;

    // Resets the idle shared stages, destroys the idle stages selected by the eviction policy, and
    // bumps the frame number.
    void gc() noexcept;

    // Destroys all stages. All segments must have been released.
    void terminate() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;
    friend struct VulkanStagePoolTestPeer;

    fvkmemory::resource_ptr<VulkanStage::Segment> acquireLargeStage(uint32_t numBytes);

    // Allocates and maps a new stage. Large stages (> STAGE_SIZE) request a dedicated
    // VkDeviceMemory, falling back to a shared VMA allocation. Returns nullptr on failure.
    VulkanStage* allocateNewStage(uint32_t capacity);

    void destroyStage(VulkanStage const* stage);

    VmaAllocator const mAllocator;
    fvkmemory::ResourceManager* const mResManager;
    VkPhysicalDeviceLimits const* const mDeviceLimits;
    Config const mConfig;
    std::unique_ptr<VulkanStageEvictionPolicy> const mEvictionPolicy;

    // Shared stages keyed by remaining capacity, for quick lookups using lower_bound().
    std::multimap<uint32_t, VulkanStage*> mStages;

    // Free large stages keyed by capacity. Large stages in use are owned by their segment.
    std::multimap<uint32_t, VulkanStage*> mFreeLargeStages;

    // Scratch list passed to the eviction policy, kept to reuse its allocation.
    std::vector<VulkanStageEvictionPolicy::IdleStage> mIdleStages;

    uint64_t mCurrentFrame = 0;
};

// Manages the staging areas used to move data between the host and the GPU: buffer stages for
// uploads, buffer stages for readbacks, and image stages for uploads that need a format conversion.
class VulkanStagePool {
public:
    VulkanStagePool(VmaAllocator allocator, fvkmemory::ResourceManager* resManager,
            VulkanCommands* commands, VkPhysicalDevice physicalDevice,
            VkPhysicalDeviceLimits const* deviceLimits,
            std::chrono::steady_clock::duration readbackEvictionDuration,
            uint64_t readbackMaxIdleBytes);

    // Finds or creates a host-writable TRANSFER_SRC segment whose capacity is at least the given
    // number of bytes.
    // This function is NOT thread-safe.
    // requestedBytes - the number of bytes required by this segment. Must fit in 32 bits after
    //                  alignment.
    // alignment - the multiple to align the buffer offset to
    fvkmemory::resource_ptr<VulkanStage::Segment> acquireStage(size_t requestedBytes,
            uint32_t alignment = 0);

    // Like acquireStage(), but returns a TRANSFER_DST segment for GPU-to-CPU readbacks, in memory
    // that is HOST_COHERENT and preferably HOST_CACHED. Returns an empty pointer if the allocation
    // fails.
    // This function is NOT thread-safe.
    fvkmemory::resource_ptr<VulkanStage::Segment> acquireReadbackStage(size_t requestedBytes,
            uint32_t alignment = 0);

    // Returns an image that can be used as the source of vkCmdBlitImage. The image is in the
    // TRANSFER_SRC layout when returned, and callers must leave it in that layout once done.
    // If the device supports VK_FORMAT_FEATURE_BLIT_SRC_BIT for the format with linear tiling,
    // the image is linear and host-mappable. Otherwise, the image uses optimal tiling and must
    // be filled with a buffer-to-image copy (see VulkanStageImage::tiling()).
    fvkmemory::resource_ptr<VulkanStageImage::Resource> acquireImage(PixelDataFormat format, PixelDataType type,
            uint32_t width, uint32_t height);

    // Resets completed empty stages for reuse without destroying stages, aging, or evicting images.
    void reclaimCompleted() noexcept;

    // Destroys all idle stages and free images immediately, retaining any stages still in use.
    void evictAll() noexcept;

    // Evicts old unused stages and bumps the current frame number.
    void gc() noexcept;

    // Destroys all unused stages and asserts that there are no stages currently in use.
    // This should be called while the context's VkDevice is still alive.
    // Note: it is expected that all resources have been reclaimed before this
    // is called. It is also expected that this stage pool does not hold any
    // resource_ptrs, as this would lead to undefined behavior.
    void terminate() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;
    VmaAllocator mAllocator;
    fvkmemory::ResourceManager* mResManager;
    VulkanCommands* mCommands;
    VkPhysicalDevice mPhysicalDevice;

    // Returns the tiling to use for a staging image of the given format, such that the image
    // can be used as a blit source. The result is cached per format.
    VkImageTiling getStageImageTiling(VkFormat format);

    // Uploads and readbacks use separate buffer pools because they need different buffers and
    // different retention:
    //  - Buffer: uploads use TRANSFER_SRC buffers in VMA_MEMORY_USAGE_CPU_ONLY memory, which is
    //    typically uncached/write-combined and very slow for the host to read. Readbacks use
    //    TRANSFER_DST buffers in HOST_COHERENT memory, preferably HOST_CACHED.
    //  - Retention: uploads are bursty, so the upload pool keeps one empty shared stage and frees
    //    large stages after a few idle frames. readPixels workloads (e.g. one readback per view
    //    every frame, or picking) repeat the same requests, so the readback pool keeps idle stages
    //    for a wall-clock duration, within an idle-byte budget (both from
    //    VulkanPlatform::Customization).
    VulkanStageBufferPool mUploadStages;
    VulkanStageBufferPool mReadbackStages;

    std::unordered_set<VulkanStageImage*> mFreeImages;

    // Caches the result of getStageImageTiling() per format.
    std::unordered_map<VkFormat, VkImageTiling> mStageImageTilings;

    // Store the current "time" (really just a frame count) and LRU eviction parameters.
    uint64_t mCurrentFrame = 0;

    friend struct VulkanStagePoolTestPeer;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANSTAGEPOOL_H
