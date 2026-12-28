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

#include "VulkanBufferCache.h"

#include "VulkanBuffer.h"
#include "VulkanConstants.h"
#include "VulkanMemory.h"

#include "memory/Resource.h"
#include "memory/ResourceManager.h"

#include <algorithm>
#include <limits>

namespace filament::backend {

namespace {

// Buffers at least this large get their own VkDeviceMemory so vmaDestroyBuffer() returns the
// memory directly to the driver on eviction instead of stranding it in a shared VMA block.
// Matches VulkanTexture's threshold.
constexpr uint32_t DEDICATED_ALLOCATION_THRESHOLD = 2u * 1024u * 1024u;

VkBufferUsageFlags getVkBufferUsage(VulkanBufferBinding usage) {
    switch (usage) {
        case VulkanBufferBinding::VERTEX:
            return VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        case VulkanBufferBinding::INDEX:
            return VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        case VulkanBufferBinding::UNIFORM:
            return VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        case VulkanBufferBinding::SHADER_STORAGE:
            return VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        case VulkanBufferBinding::UNKNOWN:
            return 0;
    }

    return 0;
}

} // namespace

VulkanBufferCache::VulkanBufferCache(VulkanContext const& context,
        fvkmemory::ResourceManager& resourceManager, VmaAllocator allocator)
    : mContext(context),
      mResourceManager(resourceManager),
      mAllocator(allocator) {}

fvkmemory::resource_ptr<VulkanBuffer> VulkanBufferCache::acquire(VulkanBufferBinding binding,
        uint32_t numBytes) noexcept {
    assert_invariant(binding != VulkanBufferBinding::UNKNOWN);

    BufferPool& bufferPool = getPool(binding);

    // Reuse a free buffer that fits with capacity slack capped at 2x so a one-off large buffer is
    // not pinned by smaller allocations. Candidates form the key range [numBytes, maxBytes].
    constexpr uint64_t MAX_SLACK_MULTIPLIER = 2;
    uint32_t const maxBytes = uint32_t(std::min<uint64_t>(
            MAX_SLACK_MULTIPLIER * uint64_t(numBytes), std::numeric_limits<uint32_t>::max()));
    auto const first = bufferPool.lower_bound(numBytes);
    auto const last = bufferPool.upper_bound(maxBytes);

    // Pick the most recently released candidate (largest lastAccessed) so steady churn keeps
    // reusing the same buffer and lets surplus buffers age out in gc(). On a same-frame tie,
    // strict '>' preserves the earlier (smaller capacity) bucket.
    auto best = last;
    for (auto iter = first; iter != last; ++iter) {
        assert_invariant(!iter->second.empty());
        if (best == last ||
                iter->second.back().lastAccessed > best->second.back().lastAccessed) {
            best = iter;
        }
    }

    if (best != last) {
        VulkanGpuBuffer const* gpuBuffer = best->second.back().gpuBuffer;
        best->second.pop_back();
        if (best->second.empty()) {
            bufferPool.erase(best);
        }
        return fvkmemory::resource_ptr<VulkanBuffer>::construct(&mResourceManager, gpuBuffer,
                [this](VulkanGpuBuffer const* gpuBuffer) { this->release(gpuBuffer); });
    }

    // We were not able to find a sufficiently large allocation, so create a new one that is
    // recycled after being yielded.
    VulkanGpuBuffer const* gpuBuffer = allocate(binding, numBytes);
    return fvkmemory::resource_ptr<VulkanBuffer>::construct(&mResourceManager, gpuBuffer,
            [this](VulkanGpuBuffer const* gpuBuffer) { this->release(gpuBuffer); });
}

void VulkanBufferCache::gc() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("VulkanBufferCache::gc");

    // If this is one of the first few frames, return early to avoid wrapping unsigned integers.
    constexpr uint32_t TIME_BEFORE_EVICTION = 3;
    if (++mCurrentFrame <= TIME_BEFORE_EVICTION) {
        return;
    }
    const uint64_t evictionTime = mCurrentFrame - TIME_BEFORE_EVICTION;

    // Destroy buffers that have not been used for several frames.
    for (auto& bufferPool: mGpuBufferPools) {
        for (auto poolIter = bufferPool.begin(); poolIter != bufferPool.end();) {
            auto& bucket = poolIter->second;
            // release() always appends at the current non-decreasing frame number, so expired
            // entries form a prefix of the bucket.
            auto const firstFresh = std::find_if(bucket.begin(), bucket.end(),
                    [evictionTime](UnusedGpuBuffer const& entry) {
                        return entry.lastAccessed >= evictionTime;
                    });
            for (auto it = bucket.begin(); it != firstFresh; ++it) {
#if FVK_ENABLED(FVK_DEBUG_VULKAN_BUFFER_CACHE)
                FVK_LOGD << "VulkanBufferCache - Destroyed vkBuffer "
                         << it->gpuBuffer->vkbuffer << " with binding "
                         << static_cast<int>(it->gpuBuffer->binding)
                         << utils::io::endl;
#endif // FVK_DEBUG_VULKAN_BUFFER_CACHE
                destroy(it->gpuBuffer);
            }
            bucket.erase(bucket.begin(), firstFresh);
            if (bucket.empty()) {
                poolIter = bufferPool.erase(poolIter);
            } else {
                ++poolIter;
            }
        }
    }

    FVK_SYSTRACE_END();
}

void VulkanBufferCache::evictAll() noexcept {
    FVK_SYSTRACE_CONTEXT();
    FVK_SYSTRACE_START("VulkanBufferCache::evictAll");

    for (auto& bufferPool: mGpuBufferPools) {
        for (auto& [numBytes, bucket]: bufferPool) {
            for (auto& poolEntry: bucket) {
                destroy(poolEntry.gpuBuffer);
            }
        }
        bufferPool.clear();
    }

    FVK_SYSTRACE_END();
}

void VulkanBufferCache::terminate() noexcept {
    evictAll();
}

void VulkanBufferCache::release(VulkanGpuBuffer const* gpuBuffer) noexcept {
    assert_invariant(gpuBuffer != nullptr);

    BufferPool& bufferPool = getPool(gpuBuffer->binding);
    bufferPool[gpuBuffer->numBytes].push_back(UnusedGpuBuffer{
        .lastAccessed = mCurrentFrame,
        .gpuBuffer = gpuBuffer,
    });
}

VulkanGpuBuffer const* VulkanBufferCache::allocate(VulkanBufferBinding binding,
        uint32_t numBytes) noexcept {
    VkBufferCreateInfo const bufferInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = numBytes,
        // `VK_BUFFER_USAGE_TRANSFER_DST_BIT` is needed to allow updating the buffer through
        // a staging using `vkCmdCopyBuffer`.
        .usage = getVkBufferUsage(binding) | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };

    VmaAllocationCreateFlags vmaFlags = 0;
    VkMemoryPropertyFlags vkFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    // In the case of UMA, the buffers will always be mappable.
    // On some devices, neglecting the VK_MEMORY_PROPERTY_HOST_COHERENT_BIT causes the cache-flush
    // on every update.
    if (mContext.isUnifiedMemoryArchitecture()) {
        vmaFlags |= VMA_ALLOCATION_CREATE_MAPPED_BIT |
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        vkFlags |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    }
    if (numBytes >= DEDICATED_ALLOCATION_THRESHOLD) {
        vmaFlags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
    }

    VulkanGpuBuffer* gpuBuffer = new VulkanGpuBuffer{
        .numBytes = numBytes,
        .binding = binding,
    };
    VmaAllocationCreateInfo allocInfo{
        .flags = vmaFlags,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .requiredFlags = vkFlags,
    };
    VkResult result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo,
            &gpuBuffer->vkbuffer, &gpuBuffer->vmaAllocation, &gpuBuffer->allocationInfo);
    // Fall back to a standard VMA allocation if dedicated allocation fails.
    if (result != VK_SUCCESS &&
            (allocInfo.flags & VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT)) {
        allocInfo.flags &= ~VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        result = vmaCreateBuffer(mAllocator, &bufferInfo, &allocInfo,
                &gpuBuffer->vkbuffer, &gpuBuffer->vmaAllocation, &gpuBuffer->allocationInfo);
    }

#if FVK_ENABLED(FVK_DEBUG_VULKAN_BUFFER_CACHE)
    if (result != VK_SUCCESS) {
        FVK_LOGE << "VulkanBufferCache - failed to allocate a new vkBuffer of size " << numBytes
                 << " and binding " << static_cast<int>(binding) << ", error: " << result
                 << utils::io::endl;
    } else {
        FVK_LOGD << "VulkanBufferCache - allocated a vkBuffer " << gpuBuffer->vkbuffer
                 << " of size " << numBytes << " and binding = " << static_cast<int>(binding)
                 << "  successfully" << utils::io::endl;
    }
#endif // FVK_DEBUG_VULKAN_BUFFER_CACHE

    return gpuBuffer;
}

void VulkanBufferCache::destroy(VulkanGpuBuffer const* gpuBuffer) noexcept {
    vmaDestroyBuffer(mAllocator, gpuBuffer->vkbuffer, gpuBuffer->vmaAllocation);
    delete gpuBuffer;
    gpuBuffer = nullptr;
}

VulkanBufferCache::BufferPool& VulkanBufferCache::getPool(VulkanBufferBinding binding) noexcept {

    int poolIndex = -1;
    switch (binding) {
        case VulkanBufferBinding::VERTEX:
            poolIndex = 0;
            break;
        case VulkanBufferBinding::INDEX:
            poolIndex = 1;
            break;
        case VulkanBufferBinding::UNIFORM:
            poolIndex = 2;
            break;
        case VulkanBufferBinding::SHADER_STORAGE:
            poolIndex = 3;
            break;
        case VulkanBufferBinding::UNKNOWN:
            PANIC_LOG("There's no pool for buffers with unkown binding.");
            break;
    }

    assert_invariant(poolIndex >= 0 && poolIndex < MAX_POOL_COUNT);
    return mGpuBufferPools[poolIndex];
}

} // namespace filament::backend
