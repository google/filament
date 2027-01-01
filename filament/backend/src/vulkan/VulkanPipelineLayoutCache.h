/*
 * Copyright (C) 2024 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANPIPELINELAYOUTCACHE_H
#define TNT_FILAMENT_BACKEND_VULKANPIPELINELAYOUTCACHE_H

#include "VulkanHandles.h"

#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/utils/RefCountedHandleCache.h"

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/Hash.h>
#include <utils/Mutex.h>

#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace test {
struct MetadataCacheTestPeer;
} // namespace test

namespace filament::backend {

class VulkanDescriptorSetCache;
class VulkanDescriptorSetLayoutCache;

class VulkanPipelineLayoutCache {
public:
    static constexpr uint32_t TIME_BEFORE_EVICTION = 3;

    using DescriptorSetLayoutArray = VulkanDescriptorSetLayout::DescriptorSetLayoutArray;

    VulkanPipelineLayoutCache(VkDevice device,
            VulkanDescriptorSetLayoutCache* descriptorSetLayoutCache,
            fvkutils::CommandBufferAgeCounter const& ageCounter)
        : mDevice(device),
          mDescriptorSetLayoutCache(descriptorSetLayoutCache),
          mAgeCounter(ageCounter) {}

    void terminate() noexcept;

    struct PushConstantKey {
        uint8_t stage = 0;// We have one set of push constant per shader stage (fragment, vertex, etc).
        uint8_t size = 0;
        // Note that there is also an offset parameter for push constants, but
        // we always assume our update range will have the offset 0.
    };

    struct PipelineLayoutKey {
        DescriptorSetLayoutArray descSetLayouts = {};                                     // 8 * 4
        PushConstantKey pushConstant[Program::SHADER_TYPE_COUNT] = {};                    // 2 * 3
        uint16_t padding = 0;
    };
    static_assert(sizeof(PipelineLayoutKey) == 40);

    VulkanPipelineLayoutCache(VulkanPipelineLayoutCache const&) = delete;
    VulkanPipelineLayoutCache& operator=(VulkanPipelineLayoutCache const&) = delete;

    // A pipeline layout depends on the descriptor set layout and the push constant ranges, which
    // are described in the program.
    VkPipelineLayout getLayout(DescriptorSetLayoutArray const& descriptorSetLayouts,
            fvkmemory::resource_ptr<VulkanProgram> program);

    // Backend-thread reference counting and command-buffer age tracking.
    void acquire(VkPipelineLayout layout) noexcept {
        mRefs.acquire(fvkutils::toHandleKey(layout));
    }
    void release(VkPipelineLayout layout) noexcept {
        mRefs.release(fvkutils::toHandleKey(layout));
    }
    inline void referencedBy(VkPipelineLayout layout, uint64_t commandBufferAge) noexcept {
        mRefs.markInFlight(fvkutils::toHandleKey(layout), mAgeCounter, commandBufferAge);
    }

    // Retains a layout on the backend thread for an async pipeline prewarm job; releaseFromPrewarm()
    // may be called from a compiler worker thread (or the backend thread during shutdown).
    void retainForPrewarm(VkPipelineLayout layout) noexcept;
    void releaseFromPrewarm(VkPipelineLayout layout) noexcept;

    void gc(VulkanDescriptorSetCache& setCache) noexcept;
    void evictAll(VulkanDescriptorSetCache& setCache) noexcept;

private:
    friend struct ::test::MetadataCacheTestPeer;

    void drainPrewarmReleases() noexcept;
    void releaseDescriptorSetLayouts(PipelineLayoutKey const& key) noexcept;
    void evict(bool checkFrameAge, VulkanDescriptorSetCache& setCache) noexcept;

    using PipelineLayoutKeyHashFn = utils::hash::MurmurHashFn<PipelineLayoutKey>;
    struct PipelineLayoutKeyEqual {
        bool operator()(PipelineLayoutKey const& k1, PipelineLayoutKey const& k2) const {
            return 0 == memcmp((const void*) &k1, (const void*) &k2, sizeof(PipelineLayoutKey));
        }
    };

    using PipelineLayoutMap = std::unordered_map<PipelineLayoutKey, VkPipelineLayout,
            PipelineLayoutKeyHashFn, PipelineLayoutKeyEqual>;

    VkDevice mDevice;
    VulkanDescriptorSetLayoutCache* mDescriptorSetLayoutCache;
    fvkutils::CommandBufferAgeCounter const& mAgeCounter;
    PipelineLayoutMap mPipelineLayouts;
    fvkutils::HandleRefTable mRefs;

    utils::Mutex mPrewarmReleaseLock;
    std::vector<VkPipelineLayout> mDeferredPrewarmReleases UTILS_GUARDED_BY(mPrewarmReleaseLock);
};

} // filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANPIPELINECACHE_H
