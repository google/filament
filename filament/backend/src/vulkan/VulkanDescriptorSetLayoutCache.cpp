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

#include "VulkanDescriptorSetLayoutCache.h"

#include "VulkanDescriptorSetCache.h"
#include "VulkanHandles.h"
#include "VulkanSamplerCache.h"

#include <utils/debug.h>
#include <utils/Hash.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace filament::backend {

namespace {

using BitmaskGroup = VulkanDescriptorSetLayout::Bitmask;

template<typename Bitmask>
uint32_t appendBindings(VkDescriptorSetLayoutBinding* toBind, VkDescriptorType type,
        Bitmask const& mask) {
    uint32_t count = 0;
    Bitmask alreadySeen;
    mask.forEachSetBit([&](size_t index) {
        VkShaderStageFlags stages = 0;
        uint32_t binding = 0;
        if (index < fvkutils::getFragmentStageShift<Bitmask>()) {
            binding = (uint32_t) index;
            stages |= VK_SHADER_STAGE_VERTEX_BIT;
            auto fragIndex = index + fvkutils::getFragmentStageShift<Bitmask>();
            if (mask.test(fragIndex)) {
                stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
                alreadySeen.set(fragIndex);
            }
        } else if (!alreadySeen.test(index)) {
            // We are in fragment stage bits
            binding = (uint32_t) (index - fvkutils::getFragmentStageShift<Bitmask>());
            stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
        }

        if (stages) {
            toBind[count++] = {
                .binding = binding,
                .descriptorType = type,
                .descriptorCount = 1,
                .stageFlags = stages,
            };
        }
    });
    return count;
}

uint32_t appendSamplerBindings(VkDescriptorSetLayoutBinding* toBind,
        fvkutils::SamplerBitmask const& mask,
        utils::FixedCapacityVector<std::pair<uint64_t, VkSampler>> const& immutableSamplers) {
    using Bitmask = fvkutils::SamplerBitmask;
    uint32_t count = 0;
    Bitmask alreadySeen;
    mask.forEachSetBit([&](size_t index) {
        VkShaderStageFlags stages = 0;
        uint32_t binding = 0;
        if (index < fvkutils::getFragmentStageShift<Bitmask>()) {
            binding = (uint32_t) index;
            stages |= VK_SHADER_STAGE_VERTEX_BIT;
            auto fragIndex = index + fvkutils::getFragmentStageShift<Bitmask>();
            if (mask.test(fragIndex)) {
                stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
                alreadySeen.set(fragIndex);
            }
        } else if (!alreadySeen.test(index)) {
            // We are in fragment stage bits
            binding = (uint32_t) (index - fvkutils::getFragmentStageShift<Bitmask>());
            stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
        }

        if (stages) {
            auto const immutableSampler = std::find_if(immutableSamplers.begin(),
                    immutableSamplers.end(), [binding](auto const& entry) {
                return entry.first == binding;
            });

            VkSampler const* sampler = nullptr;
            if (immutableSampler != immutableSamplers.end()) {
                sampler = &immutableSampler->second;
            }

            toBind[count++] = {
                .binding = binding,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = 1,
                .stageFlags = stages,
                .pImmutableSamplers = sampler,
            };
        }
    });
    return count;
}

uint64_t computeImmutableSamplerHash(
        utils::FixedCapacityVector<std::pair<uint64_t, VkSampler>> const& samplers) {
    size_t const size = samplers.size();
    if (size == 0) {
        return 0;
    }
    //64bit + 64bit per element = 4 words
    return utils::hash::murmur3((uint32_t*) samplers.data(), samplers.size() * 4, 0);
}

} // anonymous namespace

VulkanDescriptorSetLayoutCache::VulkanDescriptorSetLayoutCache(VkDevice device,
        fvkmemory::ResourceManager* resourceManager, VulkanSamplerCache* samplerCache,
        fvkutils::CommandBufferAgeCounter const& ageCounter)
    : mDevice(device),
      mResourceManager(resourceManager),
      mSamplerCache(samplerCache),
      mAgeCounter(ageCounter) {}

VulkanDescriptorSetLayoutCache::~VulkanDescriptorSetLayoutCache() = default;

void VulkanDescriptorSetLayoutCache::terminate() noexcept {
    for (auto const& [key, handle]: mVkLayouts) {
        vkDestroyDescriptorSetLayout(mDevice, handle, VKALLOC);
    }
    if (mSamplerCache) {
        for (auto const& [layout, sampler]: mImmutableSamplers) {
            mSamplerCache->release(sampler);
        }
    }
    mVkLayouts.clear();
    mImmutableSamplers.clear();
    mRefs.clear();
}

VkDescriptorSetLayout VulkanDescriptorSetLayoutCache::getVkLayout(
        VulkanDescriptorSetLayout::Bitmask const& bitmasks,
        utils::FixedCapacityVector<std::pair<uint64_t, VkSampler>> immutableSamplers) {
    LayoutKey const key = {
        .ubo = bitmasks.ubo,
        .dynamicUbo = bitmasks.dynamicUbo,
        .sampler = bitmasks.sampler,
        .inputAttachment = bitmasks.inputAttachment,
        .immutableSamplerHash = computeImmutableSamplerHash(immutableSamplers),
    };
    if (auto itr = mVkLayouts.find(key); itr != mVkLayouts.end()) {
        mRefs.touch(fvkutils::toHandleKey(itr->second));
        return itr->second;
    }

    VkDescriptorSetLayoutBinding toBind[VulkanDescriptorSetLayout::MAX_BINDINGS];
    uint32_t count = 0;
    count += appendBindings(&toBind[count], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
            bitmasks.dynamicUbo);
    count += appendBindings(&toBind[count], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, bitmasks.ubo);
    count += appendSamplerBindings(&toBind[count], bitmasks.sampler, immutableSamplers);
    count += appendBindings(&toBind[count], VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
            bitmasks.inputAttachment);

    assert_invariant(count <= VulkanDescriptorSetLayout::MAX_BINDINGS && "Exceeded MAX_BINDINGS.");
    VkDescriptorSetLayoutCreateInfo dlinfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = count,
        .pBindings = toBind,
    };
    VkDescriptorSetLayout vklayout;
    vkCreateDescriptorSetLayout(mDevice, &dlinfo, VKALLOC, &vklayout);

    // Retain every immutable sampler actually referenced by this layout so it cannot be evicted
    // before the layout itself is destroyed.
    for (uint32_t i = 0; i < count; ++i) {
        if (toBind[i].pImmutableSamplers && *toBind[i].pImmutableSamplers != VK_NULL_HANDLE) {
            VkSampler const sampler = *toBind[i].pImmutableSamplers;
            mImmutableSamplers.push_back({ vklayout, sampler });
            if (mSamplerCache) {
                mSamplerCache->acquire(sampler);
            }
        }
    }

    mVkLayouts.emplace(key, vklayout);
    mRefs.registerHandle(fvkutils::toHandleKey(vklayout));
    return vklayout;
}

fvkmemory::resource_ptr<VulkanDescriptorSetLayout> VulkanDescriptorSetLayoutCache::createLayout(
        Handle<HwDescriptorSetLayout> handle, backend::DescriptorSetLayout&& info) {
    BitmaskGroup maskGroup = VulkanDescriptorSetLayout::Bitmask::fromLayoutDescription(info);
    VkDescriptorSetLayout const vkLayout = getVkLayout(maskGroup);
    auto layout = fvkmemory::resource_ptr<VulkanDescriptorSetLayout>::make(mResourceManager, handle,
            std::move(info), vkLayout, this);
    return layout;
}

void VulkanDescriptorSetLayoutCache::referencedBySlow(VkDescriptorSetLayout layout,
        uint64_t commandBufferAge) noexcept {
    if (!mRefs.markInFlightSlow(fvkutils::toHandleKey(layout), mAgeCounter, commandBufferAge)) {
        return;
    }
    if (UTILS_UNLIKELY(!mImmutableSamplers.empty() && mSamplerCache)) {
        for (auto const& [boundLayout, sampler]: mImmutableSamplers) {
            if (boundLayout == layout) {
                mSamplerCache->referencedBy(sampler, commandBufferAge);
            }
        }
    }
}

void VulkanDescriptorSetLayoutCache::evict(bool checkFrameAge,
        VulkanDescriptorSetCache& setCache) noexcept {
    std::vector<uint64_t> evicted;
    mRefs.collectEvictable(TIME_BEFORE_EVICTION, checkFrameAge, &mAgeCounter, evicted);
    if (UTILS_LIKELY(evicted.empty())) {
        return;
    }
    for (uint64_t const handleKey: evicted) {
        setCache.purgeLayout(fvkutils::fromHandleKey<VkDescriptorSetLayout>(handleKey));
    }
    for (auto iter = mVkLayouts.begin(); iter != mVkLayouts.end();) {
        if (fvkutils::HandleRefTable::contains(evicted, fvkutils::toHandleKey(iter->second))) {
            vkDestroyDescriptorSetLayout(mDevice, iter->second, VKALLOC);
            iter = mVkLayouts.erase(iter);
        } else {
            ++iter;
        }
    }
    if (!mImmutableSamplers.empty()) {
        size_t write = 0;
        for (size_t read = 0; read < mImmutableSamplers.size(); ++read) {
            auto const& binding = mImmutableSamplers[read];
            if (fvkutils::HandleRefTable::contains(evicted,
                        fvkutils::toHandleKey(binding.first))) {
                if (mSamplerCache) {
                    mSamplerCache->release(binding.second);
                }
            } else {
                if (write != read) {
                    mImmutableSamplers[write] = binding;
                }
                ++write;
            }
        }
        mImmutableSamplers.erase(mImmutableSamplers.begin() + write, mImmutableSamplers.end());
    }
}

void VulkanDescriptorSetLayoutCache::gc(VulkanDescriptorSetCache& setCache) noexcept {
    evict(/*checkFrameAge=*/true, setCache);
}

void VulkanDescriptorSetLayoutCache::evictAll(VulkanDescriptorSetCache& setCache) noexcept {
    evict(/*checkFrameAge=*/false, setCache);
}

} // namespace filament::backend
