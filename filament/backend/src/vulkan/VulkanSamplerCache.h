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

#ifndef TNT_FILAMENT_BACKEND_VULKANSAMPLERCACHE_H
#define TNT_FILAMENT_BACKEND_VULKANSAMPLERCACHE_H

#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/utils/RefCountedHandleCache.h"

#include <backend/DriverEnums.h>

#include <bluevk/BlueVK.h>

#include <utils/Hash.h>

#include <tsl/robin_map.h>

#include <cstdint>

namespace test {
struct MetadataCacheTestPeer;
} // namespace test

namespace filament::backend {

class VulkanYcbcrConversionCache;

// Manager for VkSampler objects. Regular samplers stay cached for the lifetime of the device,
// while YCbCr/external-conversion samplers are reference-counted and evicted once unused and no
// longer referenced by any in-flight command buffer.
class VulkanSamplerCache {
public:
    static constexpr uint32_t TIME_BEFORE_EVICTION = 3;

    struct Params {
        SamplerParams sampler = {};
        uint32_t padding = 0;
        VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
    };

    static_assert(sizeof(Params) == 16);

    VulkanSamplerCache(VkDevice device, VulkanYcbcrConversionCache* ycbcrConversionCache,
            fvkutils::CommandBufferAgeCounter const& ageCounter);

    VkSampler getSampler(Params params);

    // Reference-counting and command-buffer age tracking for external/YCbCr samplers.
    // Calling these on regular (non-YCbCr) samplers or VK_NULL_HANDLE is a no-op.
    void acquire(VkSampler sampler) noexcept {
        mExternalRefs.acquire(fvkutils::toHandleKey(sampler));
    }
    void release(VkSampler sampler) noexcept {
        mExternalRefs.release(fvkutils::toHandleKey(sampler));
    }
    inline void referencedBy(VkSampler sampler, uint64_t commandBufferAge) noexcept {
        mExternalRefs.markInFlight(fvkutils::toHandleKey(sampler), mAgeCounter, commandBufferAge);
    }

    void gc() noexcept;
    void evictAll() noexcept;
    void terminate() noexcept;

private:
    friend struct ::test::MetadataCacheTestPeer;

    void evict(bool checkFrameAge) noexcept;

    VkDevice mDevice;
    VulkanYcbcrConversionCache* mYcbcrConversionCache;
    fvkutils::CommandBufferAgeCounter const& mAgeCounter;

    struct SamplerEqualTo {
        bool operator()(Params lhs, Params rhs) const noexcept {
            SamplerParams::EqualTo equal;
            return equal(lhs.sampler, rhs.sampler) && lhs.conversion == rhs.conversion;
        }
    };
    using SamplerHashFn = utils::hash::MurmurHashFn<Params>;
    tsl::robin_map<Params, VkSampler, SamplerHashFn, SamplerEqualTo> mCache;
    // Tracks only external/YCbCr samplers (params.conversion != VK_NULL_HANDLE).
    fvkutils::HandleRefTable mExternalRefs;
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANSAMPLERCACHE_H
