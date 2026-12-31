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

#include "VulkanDescriptorSetCache.h"

#include "VulkanCommands.h"
#include "VulkanConstants.h"
#include "VulkanDescriptorSetLayoutCache.h"
#include "VulkanHandles.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Definitions.h"

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Panic.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>
#include <vector>

namespace filament::backend {

namespace {

using Bitmask = fvkutils::UniformBufferBitmask;
static_assert(sizeof(Bitmask) * 8 == fvkutils::MAX_DESCRIPTOR_SET_BITMASK_BITS);

Bitmask foldBitsInHalf(Bitmask bitset) {
    Bitmask outBitset;
    bitset.forEachSetBit([&](size_t index) {
        constexpr size_t BITMASK_LOWER_BITS_LEN = sizeof(outBitset) * 4;
        outBitset.set(index % BITMASK_LOWER_BITS_LEN);
    });
    return outBitset;
}

using DescriptorSetLayoutArray = VulkanDescriptorSetCache::DescriptorSetLayoutArray;
using DescriptorCount = VulkanDescriptorSetCache::DescriptorCount;

template<typename Key>
struct Equal {
    bool operator()(Key const& k1, Key const& k2) const {
        return 0 == memcmp((const void*) &k1, (const void*) &k2, sizeof(Key));
    }
};

} // anonymous namespace

// We create a pool for each layout as defined by the number of descriptors of each type. For
// example, a layout of
// 'A' =>
//   layout(binding = 0, set = 1) uniform {};
//   layout(binding = 1, set = 1) sampler1;
//   layout(binding = 2, set = 1) sampler2;
//
// would be equivalent to
// 'B' =>
//   layout(binding = 1, set = 2) uniform {};
//   layout(binding = 2, set = 2) sampler2;
//   layout(binding = 3, set = 2) sampler3;
//
// TODO: we might do better if we understand the types of unique layouts and can combine them in a
// single pool without too much waste.
class VulkanDescriptorSetCache::DescriptorPool {
public:
    DescriptorPool(VkDevice device, DescriptorCount const& count, uint16_t capacity)
        : mDevice(device),
          mCount(count),
          mCapacity(capacity) {
        DescriptorCount const actual = mCount * capacity;
        VkDescriptorPoolSize sizes[4];
        uint8_t npools = 0;
        if (actual.ubo) {
            sizes[npools++] = {
                .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = actual.ubo,
            };
        }
        if (actual.dynamicUbo) {
            sizes[npools++] = {
                .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                .descriptorCount = actual.dynamicUbo,
            };
        }
        if (actual.sampler) {
            sizes[npools++] = {
                .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .descriptorCount = actual.sampler,
            };
        }
        if (actual.inputAttachment) {
            sizes[npools++] = {
                .type = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                .descriptorCount = actual.inputAttachment,
            };
        }
        if (UTILS_VERY_UNLIKELY(npools == 0)) {
            // Vulkan requires poolSizeCount > 0 (VUID-VkDescriptorPoolCreateInfo-poolSizeCount-arraylength).
            // A broken or malicious material can produce an empty descriptor set layout; provide a
            // minimal pool size so vkCreateDescriptorPool and vkAllocateDescriptorSets succeed.
            sizes[npools++] = {
                .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                .descriptorCount = 1,
            };
        }
        VkDescriptorPoolCreateInfo info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .pNext = nullptr,
            // Every set in this pool shares the exact same DescriptorCount, so the Vulkan spec
            // guarantees freeing purged sets cannot cause fragmentation failures.
            .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
            .maxSets = capacity,
            .poolSizeCount = npools,
            .pPoolSizes = sizes,
        };
        vkCreateDescriptorPool(mDevice, &info, VKALLOC, &mPool);
    }

    DescriptorPool(DescriptorPool const&) = delete;
    DescriptorPool& operator=(DescriptorPool const&) = delete;

    ~DescriptorPool() {
        vkDestroyDescriptorPool(mDevice, mPool, VKALLOC);
    }

    uint16_t capacity() const noexcept {
        return mCapacity;
    }

    bool isIdle() const noexcept {
        return mLiveCount == 0;
    }

    // A convenience method for checking if this pool can allocate sets for a given layout.
    inline bool canAllocate(DescriptorCount const& count) const noexcept {
        return count == mCount;
    }

    VkDescriptorSet obtainSet(VkDescriptorSetLayout vklayout) {
        auto itr = findSets(vklayout);
        if (itr != mUnused.end() && !itr->second.empty()) {
            std::vector<VkDescriptorSet>& sets = itr->second;
            VkDescriptorSet const set = sets.back();
            sets.pop_back();
            if (sets.empty()) {
                mUnused.erase(itr);
            }
            assert_invariant(mUnusedCount > 0);
            --mUnusedCount;
            ++mLiveCount;
            return set;
        }
        if (mSize >= mCapacity) {
            return VK_NULL_HANDLE;
        }
        // Creating a new set
        VkDescriptorSetLayout layouts[1] = { vklayout };
        VkDescriptorSetAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .pNext = nullptr,
            .descriptorPool = mPool,
            .descriptorSetCount = 1,
            .pSetLayouts = layouts,
        };
        VkDescriptorSet vkSet;
        UTILS_UNUSED VkResult result = vkAllocateDescriptorSets(mDevice, &allocInfo, &vkSet);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Failed to allocate descriptor set code=" << result << " size=" << mSize
                << " capacity=" << mCapacity << " unused=" << mUnusedCount
                << " live=" << mLiveCount;
        ++mSize;
        ++mLiveCount;
        return vkSet;
    }

    void recycle(VkDescriptorSetLayout vklayout, VkDescriptorSet vkSet) noexcept {
        assert_invariant(mLiveCount > 0);
        --mLiveCount;
        // We are recycling - release the set back into the pool. Note that the
        // vk handle has not changed, but we need to change the backend handle to allow
        // for proper refcounting of resources referenced in this set.
        auto itr = findSets(vklayout);
        if (itr != mUnused.end()) {
            itr->second.push_back(vkSet);
        } else {
            mUnused.push_back(std::make_pair(vklayout, std::vector<VkDescriptorSet>{ vkSet }));
        }
        ++mUnusedCount;
    }

    void purgeLayout(VkDescriptorSetLayout vklayout) noexcept {
        auto itr = findSets(vklayout);
        if (itr != mUnused.end()) {
            std::vector<VkDescriptorSet>& sets = itr->second;
            if (!sets.empty()) {
                uint16_t const purged = static_cast<uint16_t>(sets.size());
                vkFreeDescriptorSets(mDevice, mPool, static_cast<uint32_t>(sets.size()),
                        sets.data());
                assert_invariant(mUnusedCount >= purged);
                assert_invariant(mSize >= purged);
                mUnusedCount -= purged;
                mSize -= purged;
            }
            mUnused.erase(itr);
        }
    }

    size_t getUnusedCountForLayout(VkDescriptorSetLayout vklayout) const noexcept {
        for (auto const& entry: mUnused) {
            if (entry.first == vklayout) {
                return entry.second.size();
            }
        }
        return 0;
    }

private:
    using UnusedSets = std::pair<VkDescriptorSetLayout, std::vector<VkDescriptorSet>>;
    using UnusedSetMap = std::vector<UnusedSets>;

    inline UnusedSetMap::iterator findSets(VkDescriptorSetLayout vklayout) {
        return std::find_if(mUnused.begin(), mUnused.end(), [vklayout](auto const& value) {
            return value.first == vklayout;
        });
    }

    VkDevice mDevice;
    VkDescriptorPool mPool;
    DescriptorCount const mCount;
    uint16_t const mCapacity;

    // Invariant: mSize == mLiveCount + mUnusedCount.
    uint16_t mSize = 0;
    uint16_t mLiveCount = 0;
    uint16_t mUnusedCount = 0;

    // This maps a layout to a list of descriptor sets allocated for that layout.
    UnusedSetMap mUnused;
};

// This is an ever-expanding pool of sets where it
//    1. Keeps a list of smaller pools of different layout-dimensions.
//    2. Will add a pool if existing pools are not compatible with the requested layout or run out.
class VulkanDescriptorSetCache::DescriptorInfinitePool {
private:
    static constexpr uint16_t EXPECTED_SET_COUNT = 10;
    static constexpr uint16_t MAX_POOL_CAPACITY = 4096;
    static constexpr float SET_COUNT_GROWTH_FACTOR = 1.5f;

public:
    struct AllocatedSet {
        VkDescriptorSet vkSet = VK_NULL_HANDLE;
        DescriptorPool* pool = nullptr;
    };

    explicit DescriptorInfinitePool(VkDevice device)
        : mDevice(device) {}

    AllocatedSet obtainSet(DescriptorCount const& count, VkDescriptorSetLayout vklayout) {
        DescriptorPool* sameTypePool = nullptr;
        for (auto& pool: mPools) {
            if (!pool->canAllocate(count)) {
                continue;
            }
            if (VkDescriptorSet const set = pool->obtainSet(vklayout); set != VK_NULL_HANDLE) {
                return { set, pool.get() };
            }
            if (!sameTypePool || sameTypePool->capacity() < pool->capacity()) {
                sameTypePool = pool.get();
            }
        }

        uint16_t capacity = EXPECTED_SET_COUNT;
        if (sameTypePool) {
            // Exponentially increase the size of the pool (capped to avoid uint16_t overflow).
            uint32_t const grown =
                    static_cast<uint32_t>(std::ceil(sameTypePool->capacity() * SET_COUNT_GROWTH_FACTOR));
            capacity = static_cast<uint16_t>(std::min<uint32_t>(grown, MAX_POOL_CAPACITY));
        }

        // We need to increase the set of pools by one.
        mPools.push_back(std::make_unique<DescriptorPool>(mDevice, count, capacity));
        auto& pool = mPools.back();
        VkDescriptorSet const ret = pool->obtainSet(vklayout);
        assert_invariant(ret != VK_NULL_HANDLE && "failed to obtain a set?");
        return { ret, pool.get() };
    }

    void recycle(DescriptorPool* ownerPool, VkDescriptorSetLayout vklayout,
            VkDescriptorSet vkSet) noexcept {
        assert_invariant(ownerPool != nullptr);
        ownerPool->recycle(vklayout, vkSet);
    }

    void purgeLayout(VkDescriptorSetLayout vklayout) noexcept {
        for (auto& pool: mPools) {
            pool->purgeLayout(vklayout);
        }
    }

    void evictAll() noexcept {
        size_t write = 0;
        for (size_t i = 0; i < mPools.size(); ++i) {
            if (!mPools[i]->isIdle()) {
                if (write != i) {
                    mPools[write] = std::move(mPools[i]);
                }
                ++write;
            }
        }
        mPools.erase(mPools.begin() + write, mPools.end());
    }

    size_t getUnusedCountForLayout(VkDescriptorSetLayout vklayout) const noexcept {
        size_t total = 0;
        for (auto const& pool: mPools) {
            total += pool->getUnusedCountForLayout(vklayout);
        }
        return total;
    }

    size_t getPoolCount() const noexcept { return mPools.size(); }

    size_t getTotalCapacity() const noexcept {
        size_t total = 0;
        for (auto const& pool: mPools) {
            total += pool->capacity();
        }
        return total;
    }

private:
    VkDevice mDevice;
    std::vector<std::unique_ptr<DescriptorPool>> mPools;
};


VulkanDescriptorSetCache::VulkanDescriptorSetCache(VkDevice device,
        fvkmemory::ResourceManager* resourceManager,
        fvkutils::CommandBufferAgeCounter const& ageCounter,
        VulkanDescriptorSetLayoutCache* layoutCache)
    : mDevice(device),
      mResourceManager(resourceManager),
      mAgeCounter(ageCounter),
      mLayoutCache(layoutCache),
      mDescriptorPool(std::make_unique<DescriptorInfinitePool>(device)) {}

VulkanDescriptorSetCache::~VulkanDescriptorSetCache() = default;

void VulkanDescriptorSetCache::terminate() noexcept{
    mSetsWithRetired.clear();
    mDescriptorPool.reset();
    mStashedSets = {};
    mLastBoundInfo = {};
}

// bind() is not really binding the set but just stashing until we have all the info
// (pipelinelayout).
void VulkanDescriptorSetCache::bind(uint8_t setIndex,
        fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        backend::DescriptorSetOffsetArray&& offsets) {
    set->setOffsets(std::move(offsets));
    mStashedSets[setIndex] = set;
}

void VulkanDescriptorSetCache::unbind(uint8_t setIndex) {
    assert_invariant(setIndex < UNIQUE_DESCRIPTOR_SET_COUNT);
    mStashedSets[setIndex] = {};
    mLastBoundInfo.boundSets[setIndex] = {};
    mLastBoundInfo.boundVkSets[setIndex] = VK_NULL_HANDLE;
    mLastBoundInfo.boundWithLayout.unset(setIndex);
}

void VulkanDescriptorSetCache::commit(VulkanCommandBuffer* commands,
        VkPipelineLayout pipelineLayout, fvkutils::DescriptorSetMask const& setMask) {
    auto& last = mLastBoundInfo;

    // Bindings do not carry over to another command buffer. Rather than relying on every caller
    // that switches command buffers (a flush, or the switch between the regular and the protected
    // command buffer) to call resetCachedState(), detect the switch here. Ages are unique across
    // both command buffer pools.
    if (UTILS_UNLIKELY(last.age != commands->age())) {
        last = {};
        last.age = commands->age();
    }

    bool const sameLayout = last.pipelineLayout == pipelineLayout;

    // The set this draw executes with at `index`: the one stashed by bind() since the last commit,
    // or else the one left bound by an earlier commit.
    //
    // The frontend does not re-bind a set that it expects to still be bound, even across a
    // pipeline layout change (e.g. the per-view set in the shadow, structure, SSR, and
    // post-process passes, see RenderPass::Executor::execute()). This relies on the Vulkan
    // pipeline layout compatibility rules, which keep set N bound as long as the layouts are
    // compatible for set N.
    auto const getSet =
            [&](size_t index) -> fvkmemory::resource_ptr<VulkanDescriptorSet> const& {
        return mStashedSets[index] ? mStashedSets[index] : last.boundSets[index];
    };

    // Work out which sets need to be bound. setMask indicates the sets the draw uses, and
    // bindMask the ones that actually need a vkCmdBindDescriptorSets. This must go in ascending
    // order for `disturbedFrom` to work.
    fvkutils::DescriptorSetMask bindMask;
    // The lowest index > any set bound with a different pipeline layout. In Vulkan, binding set N
    // with a pipeline layout incompatible with the previous layout for set N disturbs all sets
    // > N. Since we do not inspect layout compatibility directly, treat any bind with !sameLayout
    // as disturbing all higher sets. Lower sets are not disturbed, since the frontend relies on
    // the layouts being compatible for set N.
    size_t disturbedFrom = UNIQUE_DESCRIPTOR_SET_COUNT;
    setMask.forEachSetBit([&](size_t index) {
        auto const& set = getSet(index);
        if (!set) {
            return;
        }
        // Compare the VkDescriptorSet rather than the wrapper, since cloneSet() (for external
        // samplers) changes the VkDescriptorSet of a wrapper in place.
        bool const sameVkSet = set->getVkSet() == last.boundVkSets[index];
        bool needsBind;
        if (mStashedSets[index]) {
            // Sets with dynamic UBOs are always re-bound, since bind() may have changed their
            // offsets.
            bool const alreadyBound = sameLayout && last.boundWithLayout[index] && sameVkSet;
            needsBind = !alreadyBound || set->uniqueDynamicUboCount > 0;
        } else {
            // Still bound from an earlier commit, with unchanged offsets. It only needs to be
            // re-bound if its VkDescriptorSet has changed (or was cleared by a prior disturbance).
            needsBind = !sameVkSet;
        }
        if (needsBind || index >= disturbedFrom) {
            bindMask.set(index);
            if (!sameLayout && index + 1 < disturbedFrom) {
                disturbedFrom = index + 1;
            }
        }
    });

    if (bindMask.any()) {
        VkCommandBuffer const cmdbuffer = commands->buffer();
        bindMask.forEachSetBit([&](size_t index) {
            // Copy, since getSet() may return a reference to last.boundSets[index], which is
            // overwritten below.
            fvkmemory::resource_ptr<VulkanDescriptorSet> set = getSet(index);
            VkDescriptorSet const vkset = set->getVkSet();
            commands->acquire(set);
            vkCmdBindDescriptorSets(cmdbuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout,
                    index, 1, &vkset, set->uniqueDynamicUboCount, set->getOffsets()->data());
            set->referencedBy(*commands, mAgeCounter);
            if (mLayoutCache) {
                mLayoutCache->referencedBy(set->boundLayout, commands->age());
            }
            last.boundSets[index] = set;
            last.boundVkSets[index] = vkset;
        });

        // Any set above `disturbedFrom` that was not re-bound in this commit may have been
        // disturbed in Vulkan, so forget its bound VkDescriptorSet (while keeping boundSets so a
        // later draw can re-bind it).
        for (size_t index = disturbedFrom; index < UNIQUE_DESCRIPTOR_SET_COUNT; ++index) {
            if (!bindMask[index]) {
                last.boundVkSets[index] = VK_NULL_HANDLE;
            }
        }

        last.boundWithLayout = sameLayout ? (last.boundWithLayout | bindMask) : bindMask;
        last.pipelineLayout = pipelineLayout;
    }

    // Only clear stashed sets that this draw actually consumed; sets outside setMask remain
    // stashed for a subsequent draw that uses them.
    setMask.forEachSetBit([&](size_t index) {
        mStashedSets[index] = {};
    });
}

void VulkanDescriptorSetCache::updateBuffer(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        uint8_t binding, fvkmemory::resource_ptr<VulkanBufferObject> bufferObject,
        VkDeviceSize offset, VkDeviceSize size) noexcept {
    auto const& bitmask = set->getLayout()->bitmask;
    size_t const vbit = binding + fvkutils::getVertexStageShift<fvkutils::UniformBufferBitmask>();
    size_t const fbit = binding + fvkutils::getFragmentStageShift<fvkutils::UniformBufferBitmask>();
    bool const isDynamic = set->dynamicUboMask.test(vbit) || set->dynamicUboMask.test(fbit);
    bool const isStatic = bitmask.ubo.test(vbit) || bitmask.ubo.test(fbit);
    if (UTILS_VERY_UNLIKELY(!isDynamic && !isStatic)) {
        return;
    }

    VkDescriptorBufferInfo const info = {
        .buffer = bufferObject->getVkBuffer(),
        .offset = offset,
        .range = size,
    };
    VkDescriptorType const type = isDynamic
            ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
            : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    VkWriteDescriptorSet descriptorWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set->getVkSet(),
        .dstBinding = binding,
        .descriptorCount = 1,
        .descriptorType = type,
        .pBufferInfo = &info,
    };
    vkUpdateDescriptorSets(mDevice, 1, &descriptorWrite, 0, nullptr);
    set->acquire(bufferObject);
}

void VulkanDescriptorSetCache::updateSampler(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        uint8_t binding, fvkmemory::resource_ptr<VulkanTexture> texture,
        VkSampler sampler, bool isExternal) noexcept {
    auto const& samplerMask = set->getLayout()->bitmask.sampler;
    size_t const vbit = binding + fvkutils::getVertexStageShift<fvkutils::SamplerBitmask>();
    size_t const fbit = binding + fvkutils::getFragmentStageShift<fvkutils::SamplerBitmask>();
    if (UTILS_VERY_UNLIKELY(!samplerMask.test(vbit) && !samplerMask.test(fbit))) {
        return;
    }

    VkDescriptorSet const vkset = set->getVkSet();
    VkImageSubresourceRange const range = texture->getPrimaryViewRange();
    VkDescriptorImageInfo info = {
        .sampler = sampler,
        .imageView = texture->getView(range),
        .imageLayout = fvkutils::getVkLayout(texture->getSamplerLayout()),
    };
    VkWriteDescriptorSet descriptorWrite = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = vkset,
        .dstBinding = binding,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &info,
    };
    vkUpdateDescriptorSets(mDevice, 1, &descriptorWrite, 0, nullptr);
    if (isExternal || texture->isExternallySampled()) {
        set->acquireExternalTexture(texture);
    } else {
        set->acquire(texture);
    }
}

void VulkanDescriptorSetCache::updateInputAttachment(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        VulkanAttachment const& attachment) noexcept {
    // TOOD: fill this in.
}


fvkmemory::resource_ptr<VulkanDescriptorSet> VulkanDescriptorSetCache::createSet(
        Handle<HwDescriptorSet> handle, fvkmemory::resource_ptr<VulkanDescriptorSetLayout> layout) {
    auto const& count = layout->count;
    auto const vklayout = layout->getVkLayout();
    auto const allocated = mDescriptorPool->obtainSet(count, vklayout);
    if (mLayoutCache) {
        mLayoutCache->acquire(vklayout);
    }
    auto set = fvkmemory::resource_ptr<VulkanDescriptorSet>::make(
            mResourceManager, handle, layout,
            [vkSet = allocated.vkSet, ownerPool = allocated.pool, vklayout, this](
                    VulkanDescriptorSet*) { this->recycleSet(ownerPool, vklayout, vkSet); },
            allocated.vkSet, this);
    return set;
}

void VulkanDescriptorSetCache::cloneSet(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        fvkutils::SamplerBitmask samplerMask) noexcept {
    auto const& layout = set->getLayout();
    // Build a new descriptor set from layout
    VkDescriptorSetLayout const genLayout = set->boundLayout;
    auto const allocated = mDescriptorPool->obtainSet(layout->count, genLayout);
    if (mLayoutCache) {
        mLayoutCache->acquire(genLayout);
    }

    // Each bitmask denotes a binding index, and separated into two stages - vertex and buffer
    // We fold the two stages into just the lower half of the bits to denote a combined set of
    // bindings.
    Bitmask const ubo = layout->bitmask.ubo | layout->bitmask.dynamicUbo;
    // Don't copy the samplers in the mask
    Bitmask samplers = layout->bitmask.sampler ^ samplerMask;
    Bitmask const copyBindings = foldBitsInHalf(ubo | samplers);

    VkDescriptorSet const srcSet = set->getVkSet();
    copySet(srcSet, allocated.vkSet, copyBindings);
    set->addNewSet(allocated.vkSet,
            [this, ownerPool = allocated.pool, genLayout, newSet = allocated.vkSet](
                    VulkanDescriptorSet*) { this->recycleSet(ownerPool, genLayout, newSet); },
            mAgeCounter);
    if (set->hasRetiredSets()) {
        VulkanDescriptorSet* const rawSet = set.get();
        if (std::find(mSetsWithRetired.begin(), mSetsWithRetired.end(), rawSet) ==
                mSetsWithRetired.end()) {
            mSetsWithRetired.push_back(rawSet);
        }
    }
}

void VulkanDescriptorSetCache::recycleSet(DescriptorPool* ownerPool,
        VkDescriptorSetLayout vklayout, VkDescriptorSet vkSet) noexcept {
    // Note that mDescriptorPool could be gone due to terminate (when the backend shuts
    // down).
    if (mDescriptorPool) {
        mDescriptorPool->recycle(ownerPool, vklayout, vkSet);
    }
    if (mLayoutCache) {
        mLayoutCache->release(vklayout);
    }
}

void VulkanDescriptorSetCache::gc() {
    mStashedSets = {};
    size_t write = 0;
    for (size_t i = 0; i < mSetsWithRetired.size(); ++i) {
        if (mSetsWithRetired[i]->recycleCompletedRetiredSets(mAgeCounter)) {
            mSetsWithRetired[write++] = mSetsWithRetired[i];
        }
    }
    mSetsWithRetired.erase(mSetsWithRetired.begin() + write, mSetsWithRetired.end());
}

void VulkanDescriptorSetCache::evictAll() noexcept {
    if (mDescriptorPool) {
        mDescriptorPool->evictAll();
    }
}

void VulkanDescriptorSetCache::purgeLayout(VkDescriptorSetLayout vklayout) noexcept {
    if (mDescriptorPool) {
        mDescriptorPool->purgeLayout(vklayout);
    }
}

size_t VulkanDescriptorSetCache::getUnusedSetCountForLayout(
        VkDescriptorSetLayout vklayout) const noexcept {
    return mDescriptorPool ? mDescriptorPool->getUnusedCountForLayout(vklayout) : 0;
}

size_t VulkanDescriptorSetCache::getDescriptorPoolCount() const noexcept {
    return mDescriptorPool ? mDescriptorPool->getPoolCount() : 0;
}

size_t VulkanDescriptorSetCache::getDescriptorPoolTotalCapacity() const noexcept {
    return mDescriptorPool ? mDescriptorPool->getTotalCapacity() : 0;
}

void VulkanDescriptorSetCache::clearPipelineLayout(VkPipelineLayout pipelineLayout) noexcept {
    if (mLastBoundInfo.pipelineLayout == pipelineLayout) {
        mLastBoundInfo.pipelineLayout = VK_NULL_HANDLE;
        mLastBoundInfo.boundWithLayout.reset();
    }
}

void VulkanDescriptorSetCache::unregisterSet(VulkanDescriptorSet* set) noexcept {
    for (size_t i = 0; i < mSetsWithRetired.size(); ++i) {
        if (mSetsWithRetired[i] == set) {
            mSetsWithRetired[i] = mSetsWithRetired.back();
            mSetsWithRetired.pop_back();
            return;
        }
    }
}

void VulkanDescriptorSetCache::copySet(VkDescriptorSet srcSet, VkDescriptorSet dstSet,
        fvkutils::SamplerBitmask bindings) const {
    // TODO: fix the size for better memory management
    std::vector<VkCopyDescriptorSet> copies;
    bindings.forEachSetBit([&](size_t index) {
        copies.push_back({
            .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
            .srcSet = srcSet,
            .srcBinding = (uint32_t) index,
            .dstSet = dstSet,
            .dstBinding = (uint32_t) index,
            .descriptorCount = 1,
        });
    });
    vkUpdateDescriptorSets(mDevice, 0, nullptr, copies.size(), copies.data());
}


} // namespace filament::backend
