/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "BackendTest.h"
#include "Lifetimes.h"
#include "Shader.h"
#include "SharedShaders.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <utils/Panic.h>

#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct VulkanDescriptorSetPoolTestPeer {
    static VkDevice device(VulkanDriver const& driver) {
        return driver.mPlatform->getDevice();
    }

    static fvkmemory::ResourceManager& resourceManager(VulkanDriver& driver) {
        return driver.mResourceManager;
    }

    static VulkanDescriptorSetCache& cache(VulkanDriver& driver) {
        return driver.mDescriptorSetCache;
    }

    static VulkanCommandBuffer& commands(VulkanDriver& driver) {
        return driver.mCommands.get();
    }

    static fvkutils::CommandBufferAgeCounter const& ageCounter(VulkanDriver& driver) {
        return driver.mCommands.getAgeCounter();
    }
};

namespace {

using Peer = VulkanDescriptorSetPoolTestPeer;

constexpr uint32_t SIZE = 64;

// These match the values in VulkanDescriptorSetCache.cpp.
constexpr size_t FIRST_POOL_CAPACITY = 10;
constexpr size_t SECOND_POOL_CAPACITY = 15;
constexpr size_t THIRD_POOL_CAPACITY = 23;
constexpr int TIME_BEFORE_EVICTION = 3;

// Intercepts the Vulkan entry points that deal with descriptor pools, to observe the lifetime of
// the pools and which pool each set is allocated from. Only one can exist at a time.
class DescriptorPoolTracker {
public:
    DescriptorPoolTracker()
        : mCreate(bluevk::vkCreateDescriptorPool),
          mDestroy(bluevk::vkDestroyDescriptorPool),
          mReset(bluevk::vkResetDescriptorPool),
          mAllocate(bluevk::vkAllocateDescriptorSets),
          mGetFenceStatus(bluevk::vkGetFenceStatus) {
        sInstance = this;
        bluevk::vkCreateDescriptorPool = createDescriptorPool;
        bluevk::vkDestroyDescriptorPool = destroyDescriptorPool;
        bluevk::vkResetDescriptorPool = resetDescriptorPool;
        bluevk::vkAllocateDescriptorSets = allocateDescriptorSets;
        bluevk::vkGetFenceStatus = getFenceStatus;
    }

    ~DescriptorPoolTracker() {
        bluevk::vkCreateDescriptorPool = mCreate;
        bluevk::vkDestroyDescriptorPool = mDestroy;
        bluevk::vkResetDescriptorPool = mReset;
        bluevk::vkAllocateDescriptorSets = mAllocate;
        bluevk::vkGetFenceStatus = mGetFenceStatus;
        sInstance = nullptr;
    }

    DescriptorPoolTracker(DescriptorPoolTracker const&) = delete;
    DescriptorPoolTracker& operator=(DescriptorPoolTracker const&) = delete;

    // The capacities of the pools that currently exist, in increasing order.
    std::vector<size_t> liveCapacities() const {
        std::vector<size_t> capacities;
        for (auto const& [pool, info]: mPools) {
            capacities.push_back(info.capacity);
        }
        std::sort(capacities.begin(), capacities.end());
        return capacities;
    }

    // The capacity of the pool that `vkSet` was allocated from, or 0 if the set no longer exists.
    size_t capacityOf(VkDescriptorSet vkSet) const {
        for (auto const& [pool, info]: mPools) {
            if (info.sets.count(vkSet)) {
                return info.capacity;
            }
        }
        return 0;
    }

    size_t created = 0;
    size_t destroyed = 0;
    size_t reset = 0;
    size_t allocatedSets = 0;
    size_t failedAllocations = 0;

    // Allocating from a pool fails with `allocationError` once it has this many sets.
    size_t maxSetsPerPool = std::numeric_limits<size_t>::max();
    VkResult allocationError = VK_ERROR_OUT_OF_POOL_MEMORY;
    // While this is set, creating a pool fails.
    bool failPoolCreation = false;
    // While this is set, submitted command buffers never appear to complete.
    bool holdFences = false;

private:
    struct PoolInfo {
        size_t capacity;
        std::set<VkDescriptorSet> sets;
    };

    static VKAPI_ATTR VkResult VKAPI_CALL createDescriptorPool(VkDevice device,
            VkDescriptorPoolCreateInfo const* info, VkAllocationCallbacks const* allocator,
            VkDescriptorPool* pool) {
        if (sInstance->failPoolCreation) {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        VkResult const result = sInstance->mCreate(device, info, allocator, pool);
        if (result == VK_SUCCESS) {
            sInstance->mPools[*pool] = { info->maxSets, {} };
            sInstance->created++;
        }
        return result;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyDescriptorPool(VkDevice device, VkDescriptorPool pool,
            VkAllocationCallbacks const* allocator) {
        EXPECT_EQ(sInstance->mPools.erase(pool), 1u);
        sInstance->destroyed++;
        sInstance->mDestroy(device, pool, allocator);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL resetDescriptorPool(VkDevice device,
            VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
        sInstance->mPools.at(pool).sets.clear();
        sInstance->reset++;
        return sInstance->mReset(device, pool, flags);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL allocateDescriptorSets(VkDevice device,
            VkDescriptorSetAllocateInfo const* info, VkDescriptorSet* sets) {
        PoolInfo& pool = sInstance->mPools.at(info->descriptorPool);
        if (pool.sets.size() >= sInstance->maxSetsPerPool) {
            sInstance->failedAllocations++;
            return sInstance->allocationError;
        }
        EXPECT_LT(pool.sets.size(), pool.capacity);
        VkResult const result = sInstance->mAllocate(device, info, sets);
        if (result == VK_SUCCESS) {
            pool.sets.insert(sets, sets + info->descriptorSetCount);
            sInstance->allocatedSets += info->descriptorSetCount;
        }
        return result;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL getFenceStatus(VkDevice device, VkFence fence) {
        return sInstance->holdFences ? VK_NOT_READY : sInstance->mGetFenceStatus(device, fence);
    }

    static inline DescriptorPoolTracker* sInstance = nullptr;

    PFN_vkCreateDescriptorPool const mCreate;
    PFN_vkDestroyDescriptorPool const mDestroy;
    PFN_vkResetDescriptorPool const mReset;
    PFN_vkAllocateDescriptorSets const mAllocate;
    PFN_vkGetFenceStatus const mGetFenceStatus;
    std::map<VkDescriptorPool, PoolInfo> mPools;
};

class VulkanDescriptorSetPoolTest : public BackendTest {
protected:
    using Capacities = std::vector<size_t>;

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific descriptor pool verification");
        mTracker.emplace();
    }

    // Stop tracking before the driver is terminated.
    void TearDown() override { mTracker.reset(); }

    DescriptorPoolTracker& tracker() { return *mTracker; }

    VulkanDriver& vkDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    fvkmemory::ResourceManager& resourceManager() { return Peer::resourceManager(vkDriver()); }

    // Creates a layout with `count` descriptors of a given type. The sets of the layouts that have
    // the same type and count are allocated from the same pools, regardless of the bindings.
    DescriptorSetLayoutHandle createLayout(descriptor_binding_t firstBinding = 0, size_t count = 1,
            DescriptorType type = DescriptorType::UNIFORM_BUFFER) {
        DescriptorSetLayout layout;
        layout.descriptors.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            layout.descriptors.push_back({
                .type = type,
                .stageFlags = ShaderStageFlags::FRAGMENT,
                .binding = descriptor_binding_t(firstBinding + i),
            });
        }
        return addCleanup(getDriverApi().createDescriptorSetLayout(std::move(layout)));
    }

    std::vector<DescriptorSetHandle> createSets(DescriptorSetLayoutHandle layout, size_t count) {
        std::vector<DescriptorSetHandle> sets;
        for (size_t i = 0; i < count; ++i) {
            sets.push_back(getDriverApi().createDescriptorSet(layout));
        }
        executeCommands();
        return sets;
    }

    void destroySets(std::vector<DescriptorSetHandle> const& sets) {
        for (DescriptorSetHandle const handle: sets) {
            getDriverApi().destroyDescriptorSet(handle);
        }
        executeCommands();
    }

    void skipFrames(SkipFrameFlags flags, int count = 1) {
        for (int i = 0; i < count; ++i) {
            getDriverApi().skipFrame(flags);
        }
        executeCommands();
    }

    fvkmemory::resource_ptr<VulkanDescriptorSet> getSet(DescriptorSetHandle handle) {
        return fvkmemory::resource_ptr<VulkanDescriptorSet>::cast(&resourceManager(), handle);
    }

    size_t capacityOf(DescriptorSetHandle handle) {
        return tracker().capacityOf(getSet(handle)->getVkSet());
    }

private:
    std::optional<DescriptorPoolTracker> mTracker;
};

// Everything that is needed to draw a green triangle using a given descriptor set.
class DrawContext {
public:
    DrawContext(DriverApi& api, Cleanup& cleanup)
        : mApi(api),
          mShader(SharedShaders::makeShader(api, cleanup, ShaderRequest{
                  .mVertexType = VertexShaderType::Simple,
                  .mFragmentType = FragmentShaderType::SolidColored,
                  .mUniformType = ShaderUniformType::Simple,
          })),
          mTriangle(api) {
        TextureUsage const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                TextureUsage::BLIT_SRC;
        Handle<HwTexture> const texture = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, 1, usage));
        mRenderTarget = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR, SIZE, SIZE, 1,
                1, {{ texture }}, {}, {}));
        mUniforms = cleanup.add(api.createBufferObject(sizeof(SimpleMaterialParams),
                BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
        mShader.uploadUniform(api, mUniforms, SimpleMaterialParams{
            .color = float4(0, 1, 0, 1),
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
        });
    }

    // The caller must destroy the returned set.
    DescriptorSetHandle createSet() {
        DescriptorSetHandle const set = mApi.createDescriptorSet(mShader.getDescriptorSetLayout());
        mApi.updateDescriptorSetBuffer(set, 0, mUniforms, 0, sizeof(SimpleMaterialParams));
        return set;
    }

    void beginRenderPass(DescriptorSetHandle set) {
        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR;
        params.flags.discardStart = TargetBufferFlags::ALL;
        params.clearColor = double4(0, 0, 1, 1);
        params.viewport = { 0, 0, SIZE, SIZE };

        PipelineState state;
        state.rasterState.colorWrite = true;
        state.rasterState.depthWrite = false;
        state.rasterState.depthFunc = RasterState::DepthFunc::A;
        state.rasterState.culling = CullingMode::NONE;
        mShader.addProgramToPipelineState(state);
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = mTriangle.getVertexBufferInfo();

        mApi.beginRenderPass(mRenderTarget, params);
        mApi.bindPipeline(state);
        mApi.bindRenderPrimitive(mTriangle.getRenderPrimitive());
        mApi.bindDescriptorSet(set, 0, {});
    }

    void draw() { mApi.draw2(0, 3, 1); }

    // `pixels` must stay valid until the readback has completed.
    void readPixels(std::vector<uint8_t>& pixels) {
        pixels.assign(SIZE * SIZE * 4, 0);
        mApi.readPixels(mRenderTarget, 0, 0, SIZE, SIZE, PixelBufferDescriptor(pixels.data(),
                pixels.size(), PixelDataFormat::RGBA, PixelDataType::UBYTE));
    }

    // Checks a pixel that is inside of the triangle.
    static void expectTriangleDrawn(std::vector<uint8_t> const& pixels) {
        size_t const offset = (SIZE / 2 * SIZE + SIZE / 4) * 4;
        EXPECT_EQ(pixels[offset + 0], 0);
        EXPECT_EQ(pixels[offset + 1], 255);
        EXPECT_EQ(pixels[offset + 2], 0);
        EXPECT_EQ(pixels[offset + 3], 255);
    }

private:
    DriverApi& mApi;
    Shader mShader;
    TrianglePrimitive mTriangle;
    Handle<HwRenderTarget> mRenderTarget;
    Handle<HwBufferObject> mUniforms;
};

} // anonymous namespace

// Recycling a set and then reusing it must not prevent the rest of the pool from being used.
TEST_F(VulkanDescriptorSetPoolTest, ReusedSetDoesNotStrandPoolCapacity) {
    DescriptorSetLayoutHandle const layout = createLayout();

    destroySets(createSets(layout, 1));
    skipFrames(SkipFrameFlags::KEEP_CACHES);

    std::vector<DescriptorSetHandle> const sets = createSets(layout, FIRST_POOL_CAPACITY);
    std::set<VkDescriptorSet> vkSets;
    for (DescriptorSetHandle const handle: sets) {
        vkSets.insert(getSet(handle)->getVkSet());
    }
    EXPECT_EQ(vkSets.size(), FIRST_POOL_CAPACITY);
    EXPECT_EQ(tracker().allocatedSets, FIRST_POOL_CAPACITY);
    EXPECT_EQ(tracker().created, 1u);

    destroySets(sets);
}

// Layouts with the same descriptor counts share a pool, but a recycled set may only be reused with
// the layout that it was allocated with.
TEST_F(VulkanDescriptorSetPoolTest, RecycledSetsAreKeyedByLayout) {
    DescriptorSetLayoutHandle const layoutA = createLayout(0);
    DescriptorSetLayoutHandle const layoutB = createLayout(1);

    std::vector<DescriptorSetHandle> sets = createSets(layoutA, 1);
    VkDescriptorSet const vkSetA = getSet(sets[0])->getVkSet();
    destroySets(sets);
    skipFrames(SkipFrameFlags::KEEP_CACHES);

    sets = createSets(layoutB, 1);
    EXPECT_NE(getSet(sets[0])->getVkSet(), vkSetA);
    sets.push_back(createSets(layoutA, 1)[0]);
    EXPECT_EQ(getSet(sets[1])->getVkSet(), vkSetA);
    EXPECT_EQ(tracker().created, 1u);
    EXPECT_EQ(tracker().allocatedSets, 2u);

    destroySets(sets);
}

// Sets must be returned to the pool that they were allocated from, and a pool is only reclaimed
// after it has been idle for several frames.
TEST_F(VulkanDescriptorSetPoolTest, IdlePoolsAreReclaimedAfterSeveralFrames) {
    DescriptorSetLayoutHandle const layout = createLayout();

    std::vector<DescriptorSetHandle> const first = createSets(layout, FIRST_POOL_CAPACITY);
    std::vector<DescriptorSetHandle> const second = createSets(layout, SECOND_POOL_CAPACITY);
    std::vector<DescriptorSetHandle> const third = createSets(layout, 1);
    ASSERT_EQ(tracker().liveCapacities(),
            (Capacities{ FIRST_POOL_CAPACITY, SECOND_POOL_CAPACITY, THIRD_POOL_CAPACITY }));
    EXPECT_EQ(capacityOf(first.back()), FIRST_POOL_CAPACITY);
    EXPECT_EQ(capacityOf(second.front()), SECOND_POOL_CAPACITY);
    EXPECT_EQ(capacityOf(second.back()), SECOND_POOL_CAPACITY);
    EXPECT_EQ(capacityOf(third.front()), THIRD_POOL_CAPACITY);

    // Pools that are in use are never reclaimed.
    skipFrames(SkipFrameFlags::NONE, 2 * TIME_BEFORE_EVICTION);
    EXPECT_EQ(tracker().destroyed, 0u);

    // Make the second pool idle. KEEP_CACHES returns its sets, but neither reclaims nor ages pools.
    destroySets(second);
    skipFrames(SkipFrameFlags::KEEP_CACHES, 5 * TIME_BEFORE_EVICTION);
    skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION);
    skipFrames(SkipFrameFlags::KEEP_CACHES, 5 * TIME_BEFORE_EVICTION);
    EXPECT_EQ(tracker().destroyed, 0u);
    skipFrames(SkipFrameFlags::NONE);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY, THIRD_POOL_CAPACITY }));

    // The other pools are unaffected, and their sets are still valid.
    EXPECT_EQ(capacityOf(first.front()), FIRST_POOL_CAPACITY);
    EXPECT_EQ(capacityOf(third.front()), THIRD_POOL_CAPACITY);

    // Once every pool is idle, the smallest one is retained. It is reset only once.
    destroySets(first);
    destroySets(third);
    skipFrames(SkipFrameFlags::NONE, 5 * TIME_BEFORE_EVICTION);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
    EXPECT_EQ(tracker().reset, 1u);

    // The full capacity of the retained pool is available again.
    std::vector<DescriptorSetHandle> const sets = createSets(layout, FIRST_POOL_CAPACITY);
    EXPECT_EQ(tracker().created, 3u);
    EXPECT_EQ(capacityOf(sets.front()), FIRST_POOL_CAPACITY);
    EXPECT_EQ(capacityOf(sets.back()), FIRST_POOL_CAPACITY);
    destroySets(sets);
}

// Using a set must restart the idle period of its pool.
TEST_F(VulkanDescriptorSetPoolTest, RecentlyUsedPoolIsNotReset) {
    DescriptorSetLayoutHandle const layout = createLayout();
    for (int i = 0; i < 5; ++i) {
        destroySets(createSets(layout, 1));
        skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION);
    }
    EXPECT_EQ(tracker().reset, 0u);
    EXPECT_EQ(tracker().allocatedSets, 1u);
    skipFrames(SkipFrameFlags::NONE);
    EXPECT_EQ(tracker().reset, 1u);
}

// EVICT_CACHES must immediately destroy the idle pools, and only those.
TEST_F(VulkanDescriptorSetPoolTest, EvictCachesDestroysIdlePools) {
    DescriptorSetLayoutHandle const layout = createLayout();

    std::vector<DescriptorSetHandle> const first = createSets(layout, FIRST_POOL_CAPACITY);
    std::vector<DescriptorSetHandle> const second = createSets(layout, SECOND_POOL_CAPACITY);
    ASSERT_EQ(tracker().created, 2u);

    destroySets(first);
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ SECOND_POOL_CAPACITY }));
    EXPECT_EQ(capacityOf(second.front()), SECOND_POOL_CAPACITY);

    // The last pool is not retained.
    destroySets(second);
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});

    // A pool that has been reset, and therefore has no sets, is destroyed too.
    destroySets(createSets(layout, 1));
    skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION + 1);
    EXPECT_EQ(tracker().reset, 1u);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});

    // Sets can still be created after everything has been evicted.
    std::vector<DescriptorSetHandle> const sets = createSets(layout, 1);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
    destroySets(sets);
}

// An idle pool must be reclaimed even if it is the smallest one. A large pool that was only needed
// for a spike in the number of sets must not be retained, even if it is the last one.
TEST_F(VulkanDescriptorSetPoolTest, SpikePoolIsNotRetained) {
    DescriptorSetLayoutHandle const layout = createLayout();

    std::vector<DescriptorSetHandle> const first = createSets(layout, FIRST_POOL_CAPACITY);
    std::vector<DescriptorSetHandle> const second = createSets(layout, SECOND_POOL_CAPACITY);
    std::vector<DescriptorSetHandle> const third = createSets(layout, 1);

    destroySets(first);
    skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION);
    EXPECT_EQ(tracker().destroyed, 0u);
    skipFrames(SkipFrameFlags::NONE);
    EXPECT_EQ(tracker().liveCapacities(),
            (Capacities{ SECOND_POOL_CAPACITY, THIRD_POOL_CAPACITY }));

    destroySets(second);
    skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION + 1);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ THIRD_POOL_CAPACITY }));
    EXPECT_EQ(capacityOf(third.front()), THIRD_POOL_CAPACITY);

    destroySets(third);
    skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ THIRD_POOL_CAPACITY }));
    skipFrames(SkipFrameFlags::NONE);
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});
    EXPECT_EQ(tracker().reset, 0u);

    // Start over from the initial capacity.
    skipFrames(SkipFrameFlags::NONE);
    std::vector<DescriptorSetHandle> const sets = createSets(layout, 1);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
    destroySets(sets);
}

// Pools with different descriptor counts are reclaimed independently of each other.
TEST_F(VulkanDescriptorSetPoolTest, DescriptorCountsAreReclaimedIndependently) {
    constexpr size_t LAYOUT_COUNT = 8;
    std::vector<DescriptorSetHandle> kept;
    std::vector<DescriptorSetHandle> dropped;
    for (size_t i = 0; i < LAYOUT_COUNT; ++i) {
        DescriptorSetHandle const set = createSets(createLayout(0, i + 1), 1)[0];
        (i % 2 ? kept : dropped).push_back(set);
    }
    EXPECT_EQ(tracker().created, LAYOUT_COUNT);

    destroySets(dropped);
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), Capacities(kept.size(), FIRST_POOL_CAPACITY));
    for (DescriptorSetHandle const handle: kept) {
        EXPECT_EQ(capacityOf(handle), FIRST_POOL_CAPACITY);
    }

    // Collecting must still work after some, and then all, of the pools have been evicted.
    skipFrames(SkipFrameFlags::NONE);
    destroySets(kept);
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});
    skipFrames(SkipFrameFlags::NONE);
}

// A pool may run out of descriptors before reaching its capacity, in which case another pool must
// be used. The driver must not be asked again for each set.
TEST_F(VulkanDescriptorSetPoolTest, ExhaustedPoolAddsPool) {
    DescriptorSetLayoutHandle const layout = createLayout(0);
    DescriptorSetLayoutHandle const otherLayout = createLayout(1);

    for (VkResult const error: { VK_ERROR_OUT_OF_POOL_MEMORY, VK_ERROR_FRAGMENTED_POOL }) {
        tracker().allocationError = error;
        tracker().maxSetsPerPool = 3;
        tracker().failedAllocations = 0;
        tracker().reset = 0;

        std::vector<DescriptorSetHandle> sets = createSets(layout, 6);
        EXPECT_EQ(tracker().liveCapacities(),
                (Capacities{ FIRST_POOL_CAPACITY, SECOND_POOL_CAPACITY }));
        EXPECT_EQ(capacityOf(sets[2]), FIRST_POOL_CAPACITY);
        EXPECT_EQ(capacityOf(sets[3]), SECOND_POOL_CAPACITY);
        EXPECT_EQ(capacityOf(sets[5]), SECOND_POOL_CAPACITY);
        EXPECT_EQ(tracker().failedAllocations, 1u);

        // The sets that have been recycled into an exhausted pool can still be reused.
        destroySets({ sets[0] });
        skipFrames(SkipFrameFlags::KEEP_CACHES);
        sets[0] = createSets(layout, 1)[0];
        EXPECT_EQ(capacityOf(sets[0]), FIRST_POOL_CAPACITY);
        EXPECT_EQ(tracker().failedAllocations, 1u);

        // A layout that needs fewer descriptors may still fit.
        tracker().maxSetsPerPool = std::numeric_limits<size_t>::max();
        sets.push_back(createSets(otherLayout, 1)[0]);
        EXPECT_EQ(capacityOf(sets.back()), FIRST_POOL_CAPACITY);

        // The pool can be used again after it has been reset.
        destroySets(sets);
        skipFrames(SkipFrameFlags::NONE, TIME_BEFORE_EVICTION + 1);
        EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
        EXPECT_EQ(tracker().reset, 1u);
        sets = createSets(layout, FIRST_POOL_CAPACITY);
        EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));

        destroySets(sets);
        skipFrames(SkipFrameFlags::EVICT_CACHES);
        EXPECT_EQ(tracker().liveCapacities(), Capacities{});
    }
}

#if defined(__EXCEPTIONS)
// Failing to create a pool must leave the cache in a valid state.
TEST_F(VulkanDescriptorSetPoolTest, PoolCreationFailureIsRecoverable) {
    DescriptorSetLayoutHandle const layoutHandle = createLayout();
    executeCommands();

    VulkanDescriptorSetCache cache(Peer::device(vkDriver()), &resourceManager(),
            Peer::ageCounter(vkDriver()));
    {
        auto const layout = fvkmemory::resource_ptr<VulkanDescriptorSetLayout>::cast(
                &resourceManager(), layoutHandle);
        Handle<VulkanDescriptorSet> const handle =
                resourceManager().allocHandle<VulkanDescriptorSet>();

        tracker().failPoolCreation = true;
        EXPECT_THROW(cache.createSet(handle, layout), utils::PostconditionPanic);
        cache.gc();
        cache.evictAll();

        tracker().failPoolCreation = false;
        auto const set = cache.createSet(handle, layout);
        EXPECT_EQ(tracker().capacityOf(set->getVkSet()), FIRST_POOL_CAPACITY);
    }
    resourceManager().drain();
    cache.evictAll();
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});
    cache.terminate();
}
#endif

// Cloning a set, as is done for external samplers, retires its VkDescriptorSet. The latter must not
// be reused while a command buffer still refers to it, but it must be reused afterwards.
TEST_F(VulkanDescriptorSetPoolTest, ClonedSetsAreRecycledOnceUnused) {
    DriverApi& api = getDriverApi();
    auto const swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    DrawContext context(api, *mCleanup);
    DescriptorSetHandle const handle = context.createSet();
    executeCommands();
    VulkanDescriptorSetCache& cache = Peer::cache(vkDriver());

    // Use a different VkDescriptorSet for each draw of a single command buffer. All of them must be
    // distinct, since they are used by a command buffer that is still recording.
    constexpr size_t DRAW_COUNT = 5;
    std::set<VkDescriptorSet> vkSets;
    std::vector<uint8_t> pixels;
    {
        RenderFrame const frame(api);
        context.beginRenderPass(handle);
        for (size_t i = 0; i < DRAW_COUNT; ++i) {
            context.draw();
            executeCommands();
            vkSets.insert(getSet(handle)->getVkSet());
            cache.cloneSet(getSet(handle), {});
        }
        api.endRenderPass();
        context.readPixels(pixels);
    }
    flushAndWait();
    EXPECT_EQ(vkSets.size(), DRAW_COUNT);
    DrawContext::expectTriangleDrawn(pixels);

    // The command buffer has completed, so the sets it used are available again. From now on, there
    // is no need for more sets.
    cache.cloneSet(getSet(handle), {});
    size_t const allocatedSets = tracker().allocatedSets;
    EXPECT_LE(allocatedSets, DRAW_COUNT + 2);
    for (size_t i = 0; i < 30; ++i) {
        {
            RenderFrame const frame(api);
            context.beginRenderPass(handle);
            context.draw();
            api.endRenderPass();
            context.readPixels(pixels);
        }
        flushAndWait();
        DrawContext::expectTriangleDrawn(pixels);
        cache.cloneSet(getSet(handle), {});
    }
    EXPECT_EQ(tracker().allocatedSets, allocatedSets);
    EXPECT_EQ(tracker().created, 1u);

    // Every VkDescriptorSet is returned along with the set, so the pool is idle.
    destroySets({ handle });
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});
}

// Binding an external sampler changes the layout of a set before it is cloned. The retired
// VkDescriptorSet must only be reused with the layout that it was allocated with.
TEST_F(VulkanDescriptorSetPoolTest, ClonedSetsAreRecycledWithTheirOwnLayout) {
    DescriptorSetLayoutHandle const layoutA = createLayout(0, 1, DescriptorType::SAMPLER_2D_FLOAT);
    DescriptorSetLayoutHandle const layoutB = createLayout(1, 1, DescriptorType::SAMPLER_2D_FLOAT);

    // The retired set is recycled when the set is cloned if it is not in flight, and when the set
    // is destroyed otherwise.
    for (bool const inFlight: { false, true }) {
        SCOPED_TRACE(inFlight ? "in flight" : "not in flight");
        DescriptorSetHandle const handle = createSets(layoutA, 1)[0];
        VkDescriptorSet const vkSetA = getSet(handle)->getVkSet();
        VkDescriptorSet vkSetB;
        {
            auto set = getSet(handle);
            if (inFlight) {
                set->referencedBy(Peer::commands(vkDriver()), Peer::ageCounter(vkDriver()));
            }
            set->boundLayout = fvkmemory::resource_ptr<VulkanDescriptorSetLayout>::cast(
                    &resourceManager(), layoutB)->getVkLayout();
            // The binding does not exist in the new layout, so it must not be copied.
            Peer::cache(vkDriver()).cloneSet(set, set->getLayout()->bitmask.sampler);
            vkSetB = set->getVkSet();
        }
        EXPECT_NE(vkSetB, vkSetA);

        flushAndWait();
        destroySets({ handle });
        skipFrames(SkipFrameFlags::KEEP_CACHES);

        std::vector<DescriptorSetHandle> const sets = { createSets(layoutA, 1)[0],
            createSets(layoutB, 1)[0] };
        EXPECT_EQ(getSet(sets[0])->getVkSet(), vkSetA);
        EXPECT_EQ(getSet(sets[1])->getVkSet(), vkSetB);
        EXPECT_EQ(tracker().allocatedSets, 2u);

        destroySets(sets);
        skipFrames(SkipFrameFlags::KEEP_CACHES);
    }
}

// A set that has been destroyed may still be used by a command buffer. In that case its pool must
// survive EVICT_CACHES.
TEST_F(VulkanDescriptorSetPoolTest, EvictCachesKeepsPoolsOfInFlightSets) {
    DriverApi& api = getDriverApi();
    auto const swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    DrawContext context(api, *mCleanup);
    DescriptorSetHandle const handle = context.createSet();
    context.beginRenderPass(handle);
    context.draw();
    executeCommands();

    // Retire one VkDescriptorSet in addition to the current one.
    Peer::cache(vkDriver()).cloneSet(getSet(handle), {});
    context.draw();
    api.endRenderPass();
    destroySets({ handle });
    ASSERT_EQ(tracker().allocatedSets, 2u);

    // The command buffer is still recording.
    resourceManager().drain();
    Peer::cache(vkDriver()).evictAll();
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));

    // This submits the command buffer, but it does not complete yet.
    tracker().holdFences = true;
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
    skipFrames(SkipFrameFlags::NONE, 2 * TIME_BEFORE_EVICTION);
    EXPECT_EQ(tracker().liveCapacities(), (Capacities{ FIRST_POOL_CAPACITY }));
    EXPECT_EQ(tracker().reset, 0u);

    tracker().holdFences = false;
    flushAndWait();
    skipFrames(SkipFrameFlags::EVICT_CACHES);
    EXPECT_EQ(tracker().liveCapacities(), Capacities{});
}

// When the driver shuts down, the cache is terminated before the remaining sets are destroyed.
TEST_F(VulkanDescriptorSetPoolTest, SetsCanOutliveTerminatedCache) {
    using LayoutPtr = fvkmemory::resource_ptr<VulkanDescriptorSetLayout>;
    using SetPtr = fvkmemory::resource_ptr<VulkanDescriptorSet>;

    DescriptorSetLayoutHandle const layoutHandle = createLayout();
    executeCommands();

    VulkanDescriptorSetCache cache(Peer::device(vkDriver()), &resourceManager(),
            Peer::ageCounter(vkDriver()));
    {
        LayoutPtr const layout = LayoutPtr::cast(&resourceManager(), layoutHandle);
        SetPtr const set = cache.createSet(
                resourceManager().allocHandle<VulkanDescriptorSet>(), layout);
        cache.cloneSet(set, {});
        EXPECT_EQ(tracker().allocatedSets, 2u);
        cache.terminate();
        EXPECT_EQ(tracker().liveCapacities(), Capacities{});
    }
    resourceManager().drain();
    EXPECT_EQ(tracker().created, 1u);
    EXPECT_EQ(tracker().destroyed, 1u);

    // Also leave a set for the driver to destroy when it is terminated.
    destroySets(createSets(layoutHandle, 1));
}

} // namespace test
