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

#ifndef TNT_FILAMENT_BACKEND_CACHING_VULKANDESCRIPTORSETLAYOUTCACHE_H
#define TNT_FILAMENT_BACKEND_CACHING_VULKANDESCRIPTORSETLAYOUTCACHE_H

#include "VulkanHandles.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/utils/Definitions.h"
#include "vulkan/utils/RefCountedHandleCache.h"

#include <backend/DriverEnums.h>
#include <backend/Program.h>
#include <backend/TargetBufferInfo.h>

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Hash.h>

#include <tsl/robin_map.h>

#include <cstdint>
#include <utility>
#include <vector>

namespace test {
struct MetadataCacheTestPeer;
} // namespace test

namespace filament::backend {

class VulkanDescriptorSetCache;
class VulkanSamplerCache;

class VulkanDescriptorSetLayoutCache {
public:
    static constexpr uint32_t TIME_BEFORE_EVICTION = 3;

    VulkanDescriptorSetLayoutCache(VkDevice device, fvkmemory::ResourceManager* resourceManager,
            VulkanSamplerCache* samplerCache,
            fvkutils::CommandBufferAgeCounter const& ageCounter);
    ~VulkanDescriptorSetLayoutCache();

    void terminate() noexcept;

    // Just a wrapper around getVkLayout()
    fvkmemory::resource_ptr<VulkanDescriptorSetLayout> createLayout(
            Handle<HwDescriptorSetLayout> handle, backend::DescriptorSetLayout&& info);

    // This method is meant to be used with external samplers
    VkDescriptorSetLayout getVkLayout(VulkanDescriptorSetLayout::Bitmask const& bitmasks,
            utils::FixedCapacityVector<std::pair<uint64_t, VkSampler>> immutableSamplers = {});

    void acquire(VkDescriptorSetLayout layout) noexcept {
        mRefs.acquire(fvkutils::toHandleKey(layout));
    }
    void release(VkDescriptorSetLayout layout) noexcept {
        mRefs.release(fvkutils::toHandleKey(layout));
    }
    inline void referencedBy(VkDescriptorSetLayout layout, uint64_t commandBufferAge) noexcept {
        if (UTILS_LIKELY(mRefs.isLastMarked(fvkutils::toHandleKey(layout), commandBufferAge))) {
            return;
        }
        referencedBySlow(layout, commandBufferAge);
    }

    // Evicts unused layouts after the idle TTL (or immediately in evictAll()), purging any
    // recycled descriptor sets keyed on the evicted layout handle before destruction so driver
    // handle reuse cannot alias stale sets.
    void gc(VulkanDescriptorSetCache& setCache) noexcept;
    void evictAll(VulkanDescriptorSetCache& setCache) noexcept;

private:
    friend struct ::test::MetadataCacheTestPeer;

    void referencedBySlow(VkDescriptorSetLayout layout, uint64_t commandBufferAge) noexcept;
    void evict(bool checkFrameAge, VulkanDescriptorSetCache& setCache) noexcept;

    // Canonical key covering only the fields that affect VkDescriptorSetLayoutCreateInfo.
    // `externalSampler` is intentionally excluded so an unbound SAMPLER_EXTERNAL layout and an
    // otherwise identical SAMPLER_2D layout share a single Vulkan layout handle.
    struct LayoutKey {
        fvkutils::UniformBufferBitmask ubo;               // 16 bytes
        fvkutils::UniformBufferBitmask dynamicUbo;        // 16 bytes
        fvkutils::SamplerBitmask sampler;                 // 16 bytes
        fvkutils::InputAttachmentBitmask inputAttachment; // 16 bytes
        // Number of immutable samplers can be arbitrary; hash them into 64-bit.
        uint64_t immutableSamplerHash = 0;                // 8 bytes
    };
    static_assert(sizeof(LayoutKey) == 72);

    using LayoutKeyHashFn = utils::hash::MurmurHashFn<LayoutKey>;
    struct LayoutKeyEqual {
        bool operator()(LayoutKey const& k1, LayoutKey const& k2) const {
            return k1.ubo == k2.ubo && k1.dynamicUbo == k2.dynamicUbo &&
                   k1.sampler == k2.sampler && k1.inputAttachment == k2.inputAttachment &&
                   k1.immutableSamplerHash == k2.immutableSamplerHash;
        }
    };

    VkDevice mDevice;
    fvkmemory::ResourceManager* mResourceManager;
    VulkanSamplerCache* mSamplerCache;
    fvkutils::CommandBufferAgeCounter const& mAgeCounter;

    tsl::robin_map<LayoutKey, VkDescriptorSetLayout, LayoutKeyHashFn, LayoutKeyEqual> mVkLayouts;
    fvkutils::HandleRefTable mRefs;
    // Flat list of (layout, immutableSampler) dependencies for external-sampler layouts only.
    std::vector<std::pair<VkDescriptorSetLayout, VkSampler>> mImmutableSamplers;
};

} // namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_CACHING_VULKANDESCRIPTORSETLAYOUTCACHE_H
