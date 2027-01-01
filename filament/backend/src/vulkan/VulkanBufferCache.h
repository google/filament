/*
 * Copyright (C) 2025 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANBUFFERCACHE_H
#define TNT_FILAMENT_BACKEND_VULKANBUFFERCACHE_H

#include "VulkanBuffer.h"
#include "VulkanContext.h"
#include "VulkanMemory.h"

#include "memory/Resource.h"
#include "memory/ResourceManager.h"

#include <backend/DriverEnums.h>

#include <cstdint>
#include <map>

namespace test {
struct SkipFrameTestPeer;
} // namespace test

namespace filament::backend {

class VulkanBufferCache {
public:
    VulkanBufferCache(VulkanContext const& context, fvkmemory::ResourceManager& resourceManager,
            VmaAllocator allocator);

    // `VulkanBufferCache` is not copyable.
    VulkanBufferCache(const VulkanBufferCache&) = delete;
    VulkanBufferCache& operator=(const VulkanBufferCache&) = delete;

    // Allocates or reuses a VkBuffer that is device local. It is also host visible, if possible,
    // when `usage` and the staging buffer bypass allow for writing straight into it.
    fvkmemory::resource_ptr<VulkanBuffer> acquire(VulkanBufferBinding binding, BufferUsage usage,
            uint32_t numBytes) noexcept;

    // A VulkanBufferProxy takes a new generation each time it replaces its VulkanBuffer, which
    // makes any copy of its VkBuffer handle stale (e.g. in a VkDescriptorSet). If getGeneration()
    // hasn't changed, then no VulkanBufferProxy has replaced its buffer.
    uint64_t nextGeneration() noexcept { return ++mGeneration; }
    uint64_t getGeneration() const noexcept { return mGeneration; }

    // Evicts old unused `VulkanGpuBuffer` and bumps the current frame number
    void gc() noexcept;

    // Destroys all unused pooled `VulkanGpuBuffer` entries immediately.
    void evictAll() noexcept;

    // Destroys all unused `VulkanGpuBuffer`.
    // This should be called while the context's VkDevice is still alive.
    void terminate() noexcept;

private:
    friend struct ::test::SkipFrameTestPeer;
    struct UnusedGpuBuffer {
        uint64_t lastAccessed;
        VulkanGpuBuffer const* gpuBuffer;
    };

    using BufferPool = std::multimap<uint32_t, UnusedGpuBuffer>;

    // Return a `VulkanGpuBuffer` back to its corresponding pool
    void release(VulkanGpuBuffer const* gpuBuffer) noexcept;

    // Returns whether a buffer should be allocated in host-visible memory.
    bool isHostMappable(BufferUsage usage) const noexcept;

    // Allocate a new VkBuffer from the VMA pool.
    VulkanGpuBuffer const* allocate(VulkanBufferBinding binding, bool hostMappable,
            uint32_t numBytes) noexcept;

    // Destroy the corresponding VkBuffer and return the VkDeviceMemory to the VMA pool.
    void destroy(VulkanGpuBuffer const* gpuBuffer) noexcept;

    BufferPool& getPool(VulkanBufferBinding binding, bool hostMappable) noexcept;

    VulkanContext const& mContext;
    fvkmemory::ResourceManager& mResourceManager;
    VmaAllocator mAllocator;

    // Buffers can be recycled, after they are released. Each type of buffer has one pool for
    // host-mappable buffers and another for the rest.
    static constexpr int BINDING_COUNT = 4;
    static constexpr int MAX_POOL_COUNT = BINDING_COUNT * 2;
    BufferPool mGpuBufferPools[MAX_POOL_COUNT];

    // Store the current "time" (really just a frame count) and LRU eviction parameters.
    uint64_t mCurrentFrame = 0;

    uint64_t mGeneration = 0;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANBUFFERCACHE_H
