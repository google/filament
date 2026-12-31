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

#include <map>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <stddef.h>

namespace test {
struct SkipFrameTestPeer;
struct VmaStagingTestPeer;
} // namespace test

namespace filament::backend {

class VulkanCommands;

// Object representing a shared CPU-GPU staging area, which can be subdivided
// into smaller buffers as needed.
class VulkanStage {
public:
    VulkanStage(VmaAllocation memory, VkBuffer buffer, uint32_t capacity, void* mapping)
        : mMemory(memory),
          mBuffer(buffer),
          mCapacity(capacity),
          mMapping(mapping) {}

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
              mOnRecycleFn(onRecycleFn) {}

        ~Segment() {
            if (mOnRecycleFn) {
                mOnRecycleFn(offset());
            }
        }

        // Should not be copying this around.
        Segment(const Segment& other) = delete;
        Segment(Segment&& other) = delete;
        Segment& operator=(const Segment& other) = delete;
        Segment& operator=(Segment&& other) = delete;

        inline VulkanStage* parentStage() const { return mParentStage; }
        inline VkBuffer buffer() const { return parentStage()->buffer(); }
        inline VmaAllocation memory() const { return parentStage()->memory(); }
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
    inline uint32_t capacity() const { return mCapacity; }
    inline void* mapping() const { return mMapping; }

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
    const VmaAllocation mMemory;
    const VkBuffer mBuffer;
    const uint32_t mCapacity;

    void* mMapping;

    uint32_t mCurrentOffset = 0;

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
        inline void* mapping() const { return mImage->mapping(); }
        inline VkDeviceSize rowPitch() const { return mImage->rowPitch(); }
        inline VkImageLayout layout() const { return mImage->layout(); }
        inline void setLayout(VkImageLayout layout) { mImage->setLayout(layout); }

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
            VmaAllocation memory, VkImage image, void* mapping, VkDeviceSize rowPitch,
            VkImageLayout layout, uint64_t lastAccessed)
            : mFormat(format),
              mWidth(width),
              mHeight(height),
              mTiling(tiling),
              mMemory(memory),
              mImage(image),
              mMapping(mapping),
              mRowPitch(rowPitch),
              mLayout(layout),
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
    inline void* mapping() const { return mMapping; }
    inline VkDeviceSize rowPitch() const { return mRowPitch; }
    inline VkImageLayout layout() const { return mLayout; }
    inline void setLayout(VkImageLayout layout) { mLayout = layout; }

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
    void* const mMapping;
    const VkDeviceSize mRowPitch;
    VkImageLayout mLayout;

    uint64_t mLastAccessed;
    // Denote as a friend so that it can update mLastAccessed.
    friend class VulkanStagePool;
};

// Manages a pool of stages, periodically releasing stages that have been unused for a while.
// This class manages two types of host-mappable staging areas: buffer stages and image stages.
class VulkanStagePool {
public:
    VulkanStagePool(VkDevice device, VmaAllocator allocator,
            fvkmemory::ResourceManager* resManager, VulkanCommands* commands,
            VkPhysicalDevice physicalDevice, const VkPhysicalDeviceLimits* deviceLimits);

    // Finds or creates a stage block whose capacity is at least the given
    // number of bytes. Internally, creates and manages and subdivides large
    // buffers so that we have less objects around that we have to keep track
    // of.
    // This function is NOT thread-safe.
    // requestedBytes - the number of bytes required by this segment. Must fit in 32 bits after
    //                  alignment.
    // alignment - the multiple to align the buffer offset to
    fvkmemory::resource_ptr<VulkanStage::Segment> acquireStage(size_t requestedBytes,
            uint32_t alignment = 0);

    // Returns an image that can be used as the source of vkCmdBlitImage.
    // If the device supports VK_FORMAT_FEATURE_BLIT_SRC_BIT for the format with linear tiling,
    // the image is linear and persistently host-mapped: new images start in
    // VK_IMAGE_LAYOUT_PREINITIALIZED and reused images stay in VK_IMAGE_LAYOUT_GENERAL, so callers
    // write from the host and transition to VK_IMAGE_LAYOUT_GENERAL before blitting. Otherwise,
    // the image uses optimal tiling in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL and must be filled
    // with a buffer-to-image copy (leaving it in TRANSFER_SRC_OPTIMAL when done).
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
    friend struct ::test::VmaStagingTestPeer;
    VkDevice mDevice;
    VmaAllocator mAllocator;
    fvkmemory::ResourceManager* mResManager;
    VulkanCommands* mCommands;
    VkPhysicalDevice mPhysicalDevice;
    const VkPhysicalDeviceLimits* mDeviceLimits;

    // Returns the tiling to use for a staging image of the given format, such that the image
    // can be used as a blit source. The result is cached per format.
    VkImageTiling getStageImageTiling(VkFormat format);

    // Takes a number of bytes, and aligns it to the non-coherent atom size.
    // This allows us to ensure that when we flush buffers from the host, we
    // never flush more atoms than we need to.
    VkDeviceSize alignToNonCoherentAtomSize(VkDeviceSize numBytes);

    // Allocates a new staging buffer of the given capacity. Standard stages (<= STAGE_SIZE) are
    // suballocated from shared VMA blocks, while large stages (> STAGE_SIZE) request a
    // dedicated VkDeviceMemory (falling back to a shared VMA allocation if dedicated fails).
    VulkanStage* allocateNewStage(uint32_t capacity);

    // Handles requests larger than STAGE_SIZE. A large stage backs exactly one segment at
    // offset 0, so it is either in use (owned by its live segment and absent from any map) or
    // free (in mFreeLargeStages). Releasing the segment returns the stage to the free map.
    fvkmemory::resource_ptr<VulkanStage::Segment> acquireLargeStage(uint32_t numBytes);

    // Performs any bookkeeping required to delete a VulkanStage object; namely,
    // destroying the buffer, freeing the allocation, and deleting the VulkanStage
    // object.
    void destroyStage(VulkanStage const* stage);

    // Use an ordered multimap for quick (capacity => stage) lookups using lower_bound().
    std::multimap<uint32_t, VulkanStage*> mStages;

    struct FreeLargeStage {
        VulkanStage* stage;
        uint64_t lastUsed;
    };

    // Free large stages keyed by capacity. Kept separate from mStages so that small requests
    // never land on (and pin) a large allocation.
    std::multimap<uint32_t, FreeLargeStage> mFreeLargeStages;

    std::unordered_set<VulkanStageImage*> mFreeImages;

    // Caches the result of getStageImageTiling() per format.
    std::unordered_map<VkFormat, VkImageTiling> mStageImageTilings;

    // Store the current "time" (really just a frame count) and LRU eviction parameters.
    uint64_t mCurrentFrame = 0;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANSTAGEPOOL_H
