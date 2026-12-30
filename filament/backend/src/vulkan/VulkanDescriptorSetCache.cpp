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
#include "VulkanHandles.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Definitions.h"

#include <utils/compiler.h>
#include <utils/debug.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Hash.h>
#include <utils/Panic.h>

#include <tsl/robin_map.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <limits>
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
class VulkanDescriptorPool {
public:
    VulkanDescriptorPool(VkDevice device, DescriptorCount const& count, uint16_t capacity)
        : mDevice(device),
          mCapacity(capacity) {
        DescriptorCount const actual = count * capacity;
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
            .flags = 0,
            .maxSets = capacity,
            .poolSizeCount = npools,
            .pPoolSizes = sizes,
        };
        VkResult const result = vkCreateDescriptorPool(mDevice, &info, VKALLOC, &mPool);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Failed to create descriptor pool code=" << result << " capacity=" << mCapacity;
    }

    VulkanDescriptorPool(VulkanDescriptorPool const&) = delete;
    VulkanDescriptorPool& operator=(VulkanDescriptorPool const&) = delete;

    ~VulkanDescriptorPool() {
        vkDestroyDescriptorPool(mDevice, mPool, VKALLOC);
    }

    uint16_t capacity() const noexcept { return mCapacity; }

    // Returns true if none of the sets allocated from this pool are in use. A set is only recycled
    // once no command buffer can use it, so an idle pool can safely be reset or destroyed.
    bool isIdle() const noexcept { return mUnusedCount == mSize; }

    // The last frame at which a set was obtained from, or recycled into, this pool.
    uint64_t lastUsedFrame() const noexcept { return mLastUsedFrame; }

    // Returns VK_NULL_HANDLE if the pool cannot provide another set for this layout.
    VkDescriptorSet obtainSet(VkDescriptorSetLayout vklayout, uint64_t currentFrame) {
        if (auto itr = mUnused.find(vklayout); itr != mUnused.end() && !itr->second.empty()) {
            std::vector<VkDescriptorSet>& sets = itr.value();
            VkDescriptorSet const set = sets.back();
            sets.pop_back();
            mUnusedCount--;
            mLastUsedFrame = currentFrame;
            return set;
        }
        if (mSize + 1 > mCapacity || isExhausted(vklayout)) {
            return VK_NULL_HANDLE;
        }
        // Creating a new set
        VkDescriptorSetLayout layouts[1] = {vklayout};
        VkDescriptorSetAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .pNext = nullptr,
            .descriptorPool = mPool,
            .descriptorSetCount = 1,
            .pSetLayouts = layouts,
        };
        VkDescriptorSet vkSet = VK_NULL_HANDLE;
        VkResult const result = vkAllocateDescriptorSets(mDevice, &allocInfo, &vkSet);
        if (UTILS_VERY_UNLIKELY(mSize > 0 && (result == VK_ERROR_OUT_OF_POOL_MEMORY ||
                                                     result == VK_ERROR_FRAGMENTED_POOL))) {
            // A combined image sampler with a YCbCr conversion may consume several descriptors (see
            // combinedImageSamplerDescriptorCount), so the pool can run out of descriptors before
            // reaching its capacity. Remember this, to not ask the driver again for each new set.
            mExhaustedLayouts.push_back(vklayout);
            return VK_NULL_HANDLE;
        }
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Failed to allocate descriptor set code=" << result << " size=" << mSize
                << " capacity=" << mCapacity << " unused=" << mUnusedCount;
        mSize++;
        mLastUsedFrame = currentFrame;
        return vkSet;
    }

    // `vkSet` must have been obtained from this pool.
    void recycle(VkDescriptorSetLayout vklayout, VkDescriptorSet vkSet, uint64_t currentFrame) {
        assert_invariant(mUnusedCount < mSize);
        // We are recycling - release the set back into the pool. Note that the
        // vk handle has not changed, but we need to change the backend handle to allow
        // for proper refcounting of resources referenced in this set.
        mUnused[vklayout].push_back(vkSet);
        mUnusedCount++;
        mLastUsedFrame = currentFrame;
    }

    // Returns all of the sets to the driver. The pool must be idle.
    void reset() {
        assert_invariant(isIdle());
        if (mSize == 0) {
            return;
        }
        VkResult const result = vkResetDescriptorPool(mDevice, mPool, 0);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Failed to reset descriptor pool code=" << result;
        mUnused.clear();
        mExhaustedLayouts.clear();
        mUnusedCount = 0;
        mSize = 0;
    }

private:
    bool isExhausted(VkDescriptorSetLayout vklayout) const noexcept {
        return std::find(mExhaustedLayouts.begin(), mExhaustedLayouts.end(), vklayout) !=
                mExhaustedLayouts.end();
    }

    VkDevice const mDevice;
    VkDescriptorPool mPool = VK_NULL_HANDLE;
    uint16_t const mCapacity;

    // Tracks the number of allocated descriptor sets, whether they are in use or not.
    uint16_t mSize = 0;
    // Tracks the number of allocated descriptor sets that have been recycled and are waiting to be
    // reused, i.e. the number of sets in mUnused.
    uint16_t mUnusedCount = 0;

    uint64_t mLastUsedFrame = 0;

    // This maps a layout to a list of recycled descriptor sets that were allocated for that layout.
    tsl::robin_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>,
            utils::hash::MurmurHashFn<VkDescriptorSetLayout>> mUnused;

    // The layouts for which the driver could not allocate a set from this pool, despite it being
    // below its capacity. Individual sets are never freed, so this stays true until reset(). This
    // is almost always empty.
    std::vector<VkDescriptorSetLayout> mExhaustedLayouts;
};

// This is a growing pool of sets where it
//    1. Keeps a list of smaller pools for each layout-dimension.
//    2. Will add a pool if the existing pools of the requested layout-dimension run out.
//    3. Will reclaim the pools that have been idle for several frames.
class VulkanDescriptorSetCache::DescriptorInfinitePool {
private:
    static constexpr uint16_t EXPECTED_SET_COUNT = 10;
    static constexpr float SET_COUNT_GROWTH_FACTOR = 1.5;
    static constexpr uint64_t TIME_BEFORE_EVICTION = 3;

public:
    struct PooledDescriptorSet {
        VkDescriptorSet vkSet;
        VulkanDescriptorPool* pool;
    };

    DescriptorInfinitePool(VkDevice device)
        : mDevice(device) {}

    PooledDescriptorSet obtainSet(DescriptorCount const& count, VkDescriptorSetLayout vklayout) {
        uint16_t capacity = EXPECTED_SET_COUNT;
        if (auto const itr = mPools.find(count); itr != mPools.end()) {
            PoolBucket const& bucket = itr->second;
            // This favors the smaller pools, which lets the larger ones become idle.
            for (auto const& pool: bucket) {
                if (VkDescriptorSet const vkSet = pool->obtainSet(vklayout, mCurrentFrame);
                        vkSet != VK_NULL_HANDLE) {
                    return { vkSet, pool.get() };
                }
            }
            // Exponentially increase the size of the pool to ensure we don't hit this too often.
            uint32_t const grown =
                    uint32_t(std::ceil(bucket.back()->capacity() * SET_COUNT_GROWTH_FACTOR));
            capacity = uint16_t(
                    std::min<uint32_t>(grown, std::numeric_limits<uint16_t>::max()));
        }

        // We need to increase the set of pools by one. Only add the pool once nothing can fail
        // anymore, since a panic may be an exception and must not leave an empty bucket behind.
        auto newPool = std::make_unique<VulkanDescriptorPool>(mDevice, count, capacity);
        VkDescriptorSet const vkSet = newPool->obtainSet(vklayout, mCurrentFrame);
        assert_invariant(vkSet != VK_NULL_HANDLE && "failed to obtain a set?");
        VulkanDescriptorPool* const pool = newPool.get();
        mPools[count].push_back(std::move(newPool));
        return { vkSet, pool };
    }

    void recycle(VulkanDescriptorPool* pool, VkDescriptorSetLayout vklayout,
            VkDescriptorSet vkSet) {
        pool->recycle(vklayout, vkSet, mCurrentFrame);
    }

    // Advances the current frame and reclaims the pools that have been idle for several frames. For
    // each layout-dimension, one pool of the initial capacity is retained even if it is idle, to
    // avoid re-creating it when a layout is used again. Larger pools are not, since they are only
    // needed for a spike in the number of sets.
    void gc() {
        mCurrentFrame++;
        auto const isExpired = [this](std::unique_ptr<VulkanDescriptorPool> const& pool) {
            return pool->isIdle() && mCurrentFrame - pool->lastUsedFrame() > TIME_BEFORE_EVICTION;
        };
        for (auto itr = mPools.begin(); itr != mPools.end();) {
            PoolBucket& bucket = itr.value();
            assert_invariant(!bucket.empty());
            // If any of the pools are in use, then there is no need to retain an idle one.
            bool const retainSmallest = bucket.front()->capacity() <= EXPECTED_SET_COUNT &&
                    std::all_of(bucket.begin(), bucket.end(),
                            [](auto const& pool) { return pool->isIdle(); });
            if (retainSmallest && isExpired(bucket.front())) {
                bucket.front()->reset();
            }
            auto const first = retainSmallest ? std::next(bucket.begin()) : bucket.begin();
            bucket.erase(std::remove_if(first, bucket.end(), isExpired), bucket.end());
            if (bucket.empty()) {
                itr = mPools.erase(itr);
            } else {
                ++itr;
            }
        }
    }

    // Destroys all of the idle pools.
    void evictAll() noexcept {
        for (auto itr = mPools.begin(); itr != mPools.end();) {
            PoolBucket& bucket = itr.value();
            bucket.erase(std::remove_if(bucket.begin(), bucket.end(),
                                 [](auto const& pool) { return pool->isIdle(); }),
                    bucket.end());
            if (bucket.empty()) {
                itr = mPools.erase(itr);
            } else {
                ++itr;
            }
        }
    }

private:
    // The pools for a given layout-dimension. There is always at least one, and they are sorted by
    // increasing capacity, since a new pool is never smaller than the last one. The sets refer to
    // the pool that they were allocated from, so the address of a pool must be stable.
    using PoolBucket = std::vector<std::unique_ptr<VulkanDescriptorPool>>;

    VkDevice const mDevice;
    tsl::robin_map<DescriptorCount, PoolBucket, utils::hash::MurmurHashFn<DescriptorCount>> mPools;

    // The number of times gc() has been called.
    uint64_t mCurrentFrame = 0;
};

VulkanDescriptorSetCache::VulkanDescriptorSetCache(VkDevice device,
        fvkmemory::ResourceManager* resourceManager,
        fvkutils::CommandBufferAgeCounter const& ageCounter)
    : mDevice(device),
      mResourceManager(resourceManager),
      mAgeCounter(ageCounter),
      mDescriptorPool(std::make_unique<DescriptorInfinitePool>(device)) {}

VulkanDescriptorSetCache::~VulkanDescriptorSetCache() = default;

void VulkanDescriptorSetCache::terminate() noexcept{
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
        VkSampler sampler) noexcept {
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
    set->acquire(texture);
}

void VulkanDescriptorSetCache::updateInputAttachment(
        fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        VulkanAttachment const& attachment) noexcept {
    // TOOD: fill this in.
}


fvkmemory::resource_ptr<VulkanDescriptorSet> VulkanDescriptorSetCache::createSet(
        Handle<HwDescriptorSet> handle, fvkmemory::resource_ptr<VulkanDescriptorSetLayout> layout) {
    auto const [vkSet, pool] = mDescriptorPool->obtainSet(layout->count, layout->getVkLayout());
    return fvkmemory::resource_ptr<VulkanDescriptorSet>::make(mResourceManager, handle, layout,
            this, pool, vkSet);
}

void VulkanDescriptorSetCache::cloneSet(fvkmemory::resource_ptr<VulkanDescriptorSet> set,
        fvkutils::SamplerBitmask samplerMask) noexcept {
    auto const& layout = set->getLayout();
    // Build a new descriptor set from layout
    auto const [newSet, pool] = mDescriptorPool->obtainSet(layout->count, set->boundLayout);

    // Each bitmask denotes a binding index, and separated into two stages - vertex and buffer
    // We fold the two stages into just the lower half of the bits to denote a combined set of
    // bindings.
    Bitmask const ubo = layout->bitmask.ubo | layout->bitmask.dynamicUbo;
    // Don't copy the samplers in the mask
    Bitmask samplers = layout->bitmask.sampler ^ samplerMask;
    Bitmask const copyBindings = foldBitsInHalf(ubo | samplers);

    VkDescriptorSet const srcSet = set->getVkSet();
    copySet(srcSet, newSet, copyBindings);
    set->addNewSet(this, pool, newSet, mAgeCounter);
}

void VulkanDescriptorSetCache::recycleSet(VulkanDescriptorPool* pool,
        VkDescriptorSetLayout vkLayout, VkDescriptorSet vkSet) noexcept {
    // Note that mDescriptorPool (and therefore `pool`) could be gone due to terminate (when the
    // backend shuts down).
    if (mDescriptorPool) {
        mDescriptorPool->recycle(pool, vkLayout, vkSet);
    }
}

void VulkanDescriptorSetCache::gc() {
    clearStashedSets();
    mDescriptorPool->gc();
}

void VulkanDescriptorSetCache::evictAll() noexcept {
    clearStashedSets();
    resetCachedState();
    mDescriptorPool->evictAll();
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
