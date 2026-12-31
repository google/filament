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

#include "VulkanPipelineLayoutCache.h"

#include "VulkanDescriptorSetCache.h"
#include "VulkanDescriptorSetLayoutCache.h"

#include <utils/debug.h>
#include <utils/Mutex.h>

#include <utility>
#include <vector>

namespace filament::backend {

VkPipelineLayout VulkanPipelineLayoutCache::getLayout(
        DescriptorSetLayoutArray const& descriptorSetLayouts,
        fvkmemory::resource_ptr<VulkanProgram> program) {
    PipelineLayoutKey key = {};
    uint8_t descSetLayoutCount = 0;
    key.descSetLayouts = descriptorSetLayouts;
    for (auto layoutHandle: descriptorSetLayouts) {
        if (layoutHandle == VK_NULL_HANDLE) {
            break;
        }
        descSetLayoutCount++;
    }

    // build the push constant layout key
    uint32_t const pushConstantRangeCount = program->getPushConstantRangeCount();
    auto pushConstantRanges = program->getPushConstantRanges();
    if (pushConstantRangeCount > 0) {
        assert_invariant(pushConstantRangeCount <= Program::SHADER_TYPE_COUNT);
        for (uint32_t i = 0; i < pushConstantRangeCount; ++i) {
            auto const& range = pushConstantRanges[i];
            auto& pushConstant = key.pushConstant[i];
            if (range.stageFlags & VK_SHADER_STAGE_VERTEX_BIT) {
                pushConstant.stage = static_cast<uint8_t>(ShaderStage::VERTEX);
            }
            if (range.stageFlags & VK_SHADER_STAGE_FRAGMENT_BIT) {
                pushConstant.stage = static_cast<uint8_t>(ShaderStage::FRAGMENT);
            }
            if (range.stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
                pushConstant.stage = static_cast<uint8_t>(ShaderStage::COMPUTE);
            }
            pushConstant.size = range.size;
        }
    }

    if (auto iter = mPipelineLayouts.find(key); iter != mPipelineLayouts.end()) {
        mRefs.touch(fvkutils::toHandleKey(iter->second));
        return iter->second;
    }

    VkPipelineLayoutCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .setLayoutCount = (uint32_t) descSetLayoutCount,
        .pSetLayouts = key.descSetLayouts.data(),
        .pushConstantRangeCount = pushConstantRangeCount,
        .pPushConstantRanges = pushConstantRanges,
    };

    VkPipelineLayout layout;
    vkCreatePipelineLayout(mDevice, &info, VKALLOC, &layout);

    if (mDescriptorSetLayoutCache) {
        for (uint8_t i = 0; i < descSetLayoutCount; ++i) {
            mDescriptorSetLayoutCache->acquire(key.descSetLayouts[i]);
        }
    }

    mPipelineLayouts[key] = layout;
    mRefs.registerHandle(fvkutils::toHandleKey(layout));
    return layout;
}

void VulkanPipelineLayoutCache::retainForPrewarm(VkPipelineLayout layout) noexcept {
    acquire(layout);
}

void VulkanPipelineLayoutCache::releaseFromPrewarm(VkPipelineLayout layout) noexcept {
    if (layout == VK_NULL_HANDLE) {
        return;
    }
    utils::LockGuard const lock(mPrewarmReleaseLock);
    mDeferredPrewarmReleases.push_back(layout);
}

void VulkanPipelineLayoutCache::drainPrewarmReleases() noexcept {
    std::vector<VkPipelineLayout> released;
    {
        utils::LockGuard const lock(mPrewarmReleaseLock);
        if (mDeferredPrewarmReleases.empty()) {
            return;
        }
        std::swap(released, mDeferredPrewarmReleases);
    }
    for (VkPipelineLayout layout: released) {
        release(layout);
    }
}

void VulkanPipelineLayoutCache::releaseDescriptorSetLayouts(PipelineLayoutKey const& key) noexcept {
    if (!mDescriptorSetLayoutCache) {
        return;
    }
    for (VkDescriptorSetLayout layoutHandle: key.descSetLayouts) {
        if (layoutHandle == VK_NULL_HANDLE) {
            break;
        }
        mDescriptorSetLayoutCache->release(layoutHandle);
    }
}

void VulkanPipelineLayoutCache::evict(bool checkFrameAge,
        VulkanDescriptorSetCache& setCache) noexcept {
    drainPrewarmReleases();
    std::vector<uint64_t> evicted;
    mRefs.collectEvictable(TIME_BEFORE_EVICTION, checkFrameAge, &mAgeCounter, evicted);
    if (UTILS_LIKELY(evicted.empty())) {
        return;
    }
    for (uint64_t const handleKey: evicted) {
        setCache.clearPipelineLayout(fvkutils::fromHandleKey<VkPipelineLayout>(handleKey));
    }
    for (auto iter = mPipelineLayouts.begin(); iter != mPipelineLayouts.end();) {
        if (fvkutils::HandleRefTable::contains(evicted, fvkutils::toHandleKey(iter->second))) {
            vkDestroyPipelineLayout(mDevice, iter->second, VKALLOC);
            releaseDescriptorSetLayouts(iter->first);
            iter = mPipelineLayouts.erase(iter);
        } else {
            ++iter;
        }
    }
}

void VulkanPipelineLayoutCache::gc(VulkanDescriptorSetCache& setCache) noexcept {
    evict(/*checkFrameAge=*/true, setCache);
}

void VulkanPipelineLayoutCache::evictAll(VulkanDescriptorSetCache& setCache) noexcept {
    evict(/*checkFrameAge=*/false, setCache);
}

void VulkanPipelineLayoutCache::terminate() noexcept {
    drainPrewarmReleases();
    for (auto const& [key, layout]: mPipelineLayouts) {
        vkDestroyPipelineLayout(mDevice, layout, VKALLOC);
        releaseDescriptorSetLayouts(key);
    }
    mPipelineLayouts.clear();
    mRefs.clear();
}

} // namespace filament::backend
