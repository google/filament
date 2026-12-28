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
#include "ShaderGenerator.h"
#include "Skip.h"
#include "TrianglePrimitive.h"
#include "Workarounds.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/utils/Definitions.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanDescriptorSetLayoutCache.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"

#include <backend/BufferDescriptor.h>
#include <backend/DescriptorSetOffsetArray.h>
#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <utils/CString.h>
#include <utils/Panic.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

using VulkanSetPtr = fvkmemory::resource_ptr<VulkanDescriptorSet>;

struct VulkanDescriptorSetCacheTestPeer {
    static VulkanDescriptorSetCache& cache(VulkanDriver& driver) {
        return driver.mDescriptorSetCache;
    }

    static VulkanCommands& commands(VulkanDriver& driver) { return driver.mCommands; }

    static VulkanDescriptorSetLayoutCache& layoutCache(VulkanDriver& driver) {
        return driver.mDescriptorSetLayoutCache;
    }

    static VulkanSetPtr set(VulkanDriver& driver, DescriptorSetHandle dsh) {
        return VulkanSetPtr::cast(&driver.mResourceManager, dsh);
    }

    static bool isMultiviewEnabled(VulkanDriver const& driver) {
        return driver.mContext.isMultiviewEnabled();
    }

    static void setSubpassMask(VulkanDriver& driver, uint16_t subpassMask) {
        driver.mCurrentRenderPass.params.subpassMask = subpassMask;
    }

    // A second pool that shares the age counter with the regular one, like the protected pool does.
    static std::unique_ptr<CommandBufferPool> createSecondPool(VulkanDriver& driver) {
        auto& counter = const_cast<fvkutils::CommandBufferAgeCounter&>(
                driver.mCommands.getAgeCounter());
        return std::make_unique<CommandBufferPool>(driver.mContext, driver.mPlatform->getDevice(),
                driver.mPlatform->getGraphicsQueue(),
                uint8_t(driver.mPlatform->getGraphicsQueueFamilyIndex()),
                &driver.mSemaphoreManager, false, counter, [] {});
    }
};

namespace {

using Peer = VulkanDescriptorSetCacheTestPeer;

// The uniform buffer holds one color per slot. A dynamic offset selects the slot.
constexpr uint32_t SLOT_SIZE = 256;
constexpr uint32_t SLOT_COUNT = 6;
constexpr uint32_t TARGET_SIZE = 4;

struct BindCall {
    VkCommandBuffer commands;
    uint32_t firstSet;
    std::vector<VkDescriptorSet> sets;
    std::vector<uint32_t> offsets;
};

// Records the calls to vkCmdBindDescriptorSets() while in scope.
class BindRecorder {
public:
    enum class Mode : uint8_t {
        FORWARD, // also call the driver
        SWALLOW, // the driver doesn't see the calls, so that the pipeline layouts can be made up
    };

    explicit BindRecorder(Mode mode) {
        sCalls.clear();
        sOriginal = bluevk::vkCmdBindDescriptorSets;
        sMode = mode;
        bluevk::vkCmdBindDescriptorSets = record;
    }

    ~BindRecorder() { bluevk::vkCmdBindDescriptorSets = sOriginal; }

    BindRecorder(BindRecorder const&) = delete;
    BindRecorder& operator=(BindRecorder const&) = delete;

    // Returns the calls since the last time that this was called.
    std::vector<BindCall> take() { return std::exchange(sCalls, {}); }

private:
    static VKAPI_ATTR void VKAPI_CALL record(VkCommandBuffer commands,
            VkPipelineBindPoint bindPoint, VkPipelineLayout layout, uint32_t firstSet,
            uint32_t setCount, VkDescriptorSet const* sets, uint32_t offsetCount,
            uint32_t const* offsets) {
        sCalls.push_back({ commands, firstSet, { sets, sets + setCount },
            { offsets, offsets + offsetCount } });
        if (sMode == Mode::FORWARD) {
            sOriginal(commands, bindPoint, layout, firstSet, setCount, sets, offsetCount, offsets);
        }
    }

    static inline std::vector<BindCall> sCalls;
    static inline PFN_vkCmdBindDescriptorSets sOriginal = nullptr;
    static inline Mode sMode = Mode::FORWARD;
};

void expectCall(BindCall const& call, uint32_t firstSet, std::vector<VkDescriptorSet> const& sets,
        std::vector<uint32_t> const& offsets) {
    EXPECT_EQ(call.firstSet, firstSet);
    EXPECT_EQ(call.sets, sets);
    EXPECT_EQ(call.offsets, offsets);
}

} // anonymous namespace

class VulkanDescriptorSetCacheTest : public BackendTest {
protected:
    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan descriptor set cache");
        mUbo = createUbo();
        mDynamicLayout = createLayout(0, 1);
        mStaticLayout = createLayout(0, 0);
    }

    VulkanDriver& getVulkanDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    BufferObjectHandle createUbo() {
        return addCleanup(getDriverApi().createBufferObject(SLOT_SIZE * SLOT_COUNT,
                BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    }

    // Returns a layout with a static uniform buffer at `firstBinding` if `dynamicCount` is 0, and
    // `dynamicCount` dynamic ones starting there otherwise.
    static DescriptorSetLayout makeLayout(descriptor_binding_t firstBinding, uint8_t dynamicCount) {
        DescriptorSetLayout layout;
        uint8_t const count = dynamicCount ? dynamicCount : 1;
        layout.descriptors.reserve(count);
        for (uint8_t i = 0; i < count; i++) {
            layout.descriptors.push_back({
                .type = DescriptorType::UNIFORM_BUFFER,
                .stageFlags = ShaderStageFlags::FRAGMENT,
                .binding = descriptor_binding_t(firstBinding + i),
                .flags = dynamicCount ? DescriptorFlags::DYNAMIC_OFFSET : DescriptorFlags::NONE,
            });
        }
        return layout;
    }

    DescriptorSetLayoutHandle createLayout(descriptor_binding_t firstBinding,
            uint8_t dynamicCount) {
        return addCleanup(getDriverApi().createDescriptorSetLayout(
                makeLayout(firstBinding, dynamicCount)));
    }

    DescriptorSetHandle createSet(DescriptorSetLayoutHandle layout,
            descriptor_binding_t firstBinding = 0, uint8_t count = 1) {
        auto& api = getDriverApi();
        DescriptorSetHandle const set = addCleanup(api.createDescriptorSet(layout));
        for (uint8_t i = 0; i < count; i++) {
            api.updateDescriptorSetBuffer(set, firstBinding + i, mUbo, 0, sizeof(float4));
        }
        return set;
    }

    void bind(uint8_t index, DescriptorSetHandle set, std::initializer_list<uint32_t> offsets) {
        auto& api = getDriverApi();
        api.bindDescriptorSet(set, index, DescriptorSetOffsetArray{ offsets, api });
    }

    // Like bind(), but executes the command and then overwrites the offsets, which is what happens
    // to them when the command stream is reused.
    void bindAndClobberOffset(uint8_t index, DescriptorSetHandle set, uint32_t offset) {
        auto& api = getDriverApi();
        DescriptorSetOffsetArray offsets{ { offset }, api };
        uint32_t* const data = offsets.data();
        api.bindDescriptorSet(set, index, std::move(offsets));
        executeCommands();
        *data = 0xBADBAD00;
    }

    // executeCommands() blocks when there is nothing to execute, so this adds a command that does
    // nothing.
    void executePendingCommands() {
        getDriverApi().resetState();
        executeCommands();
    }

    // Executes the pending commands, and then does what a draw does before vkCmdDraw(). `layout`
    // stands for a pipeline layout.
    void commit(uintptr_t layout, uint8_t setMask, VulkanCommandBuffer* commands = nullptr) {
        executePendingCommands();
        VulkanDriver& driver = getVulkanDriver();
        Peer::cache(driver).commit(commands ? commands : &Peer::commands(driver).get(),
                (VkPipelineLayout) layout, fvkutils::DescriptorSetMask(setMask));
    }

    // A target with several layers is rendered with multiview.
    RenderTargetHandle createTarget(uint8_t layerCount) {
        auto& api = getDriverApi();
        auto color = addCleanup(api.createTexture(
                layerCount > 1 ? SamplerType::SAMPLER_2D_ARRAY : SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, TARGET_SIZE, TARGET_SIZE, layerCount,
                TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
        return addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, TARGET_SIZE,
                TARGET_SIZE, 1, layerCount, { { color } }, {}, {}));
    }

    void beginRenderPass(RenderTargetHandle target) {
        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport = { 0, 0, TARGET_SIZE, TARGET_SIZE };
        getDriverApi().beginRenderPass(target, params);
    }

    VulkanSetPtr getSet(DescriptorSetHandle set) {
        executePendingCommands();
        return Peer::set(getVulkanDriver(), set);
    }

    VkDescriptorSet getVkSet(DescriptorSetHandle set) { return getSet(set)->getVkSet(); }

    BufferObjectHandle mUbo;
    DescriptorSetLayoutHandle mDynamicLayout;
    DescriptorSetLayoutHandle mStaticLayout;
};

TEST_F(VulkanDescriptorSetCacheTest, SkipsTheBindWhenNothingChanged) {
    DescriptorSetHandle const ds0 = createSet(mStaticLayout);
    DescriptorSetHandle const ds1 = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, ds0, {});
    bind(1, ds1, { 256 });
    commit(1, 0b11);
    EXPECT_EQ(recorder.take().size(), 1u);

    bind(0, ds0, {});
    bind(1, ds1, { 256 });
    commit(1, 0b11);
    bind(1, ds1, { 256 });
    commit(1, 0b11);
    commit(1, 0b11);
    EXPECT_TRUE(recorder.take().empty());

    // Unbinding a set makes the next bind happen, even with the same offsets.
    getDriverApi().bindDescriptorSet({}, 1, {});
    bind(1, ds1, { 256 });
    commit(1, 0b11);
    auto const calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 1, { getVkSet(ds1) }, { 256 });
}

TEST_F(VulkanDescriptorSetCacheTest, BindsAgainWhenOnlyAnOffsetChanged) {
    constexpr uint8_t MAX_COUNT = VulkanDescriptorSetLayout::MAX_DYNAMIC_UBO_COUNT;
    static_assert(MAX_COUNT == 8);
    DescriptorSetHandle const ds = createSet(createLayout(0, MAX_COUNT), 0, MAX_COUNT);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, ds, { 0, 0, 0, 0, 0, 0, 0, 256 });
    commit(1, 0b1);
    auto calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds) }, { 0, 0, 0, 0, 0, 0, 0, 256 });

    // Only the last offset changes, then only the first one.
    bind(0, ds, { 0, 0, 0, 0, 0, 0, 0, 512 });
    commit(1, 0b1);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds) }, { 0, 0, 0, 0, 0, 0, 0, 512 });

    bind(0, ds, { 256, 0, 0, 0, 0, 0, 0, 512 });
    commit(1, 0b1);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds) }, { 256, 0, 0, 0, 0, 0, 0, 512 });
}

#if GTEST_HAS_EXCEPTIONS
TEST_F(VulkanDescriptorSetCacheTest, RejectsTooManyDynamicUniformBuffers) {
    // The offsets would not fit in the arrays of the cache.
    EXPECT_THROW(Peer::layoutCache(getVulkanDriver()).createLayout({},
            makeLayout(0, VulkanDescriptorSetLayout::MAX_DYNAMIC_UBO_COUNT + 1)),
            utils::PreconditionPanic);
}
#endif

TEST_F(VulkanDescriptorSetCacheTest, BindsNeighbouringSetsTogether) {
    DescriptorSetHandle const ds0 = createSet(mDynamicLayout);
    DescriptorSetHandle const ds1 = createSet(createLayout(0, 2), 0, 2);
    DescriptorSetHandle const ds2 = createSet(mStaticLayout);
    DescriptorSetHandle const ds3 = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, ds0, { 256 });
    bind(1, ds1, { 512, 768 });
    bind(2, ds2, {});
    bind(3, ds3, { 1024 });
    commit(1, 0b1111);
    auto calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds0), getVkSet(ds1), getVkSet(ds2), getVkSet(ds3) },
            { 256, 512, 768, 1024 });

    // Set 2 doesn't change, which splits the sets in two runs.
    bind(0, ds0, { 0 });
    bind(1, ds1, { 512, 0 });
    bind(2, ds2, {});
    bind(3, ds3, { 0 });
    commit(1, 0b1111);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 2u);
    expectCall(calls[0], 0, { getVkSet(ds0), getVkSet(ds1) }, { 0, 512, 0 });
    expectCall(calls[1], 3, { getVkSet(ds3) }, { 0 });

    // A run that doesn't start at 0.
    DescriptorSetHandle const otherDs2 = createSet(mStaticLayout);
    bind(1, ds1, { 256, 0 });
    bind(2, otherDs2, {});
    commit(1, 0b1111);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 1, { getVkSet(ds1), getVkSet(otherDs2) }, { 256, 0 });
}

TEST_F(VulkanDescriptorSetCacheTest, KeepsTheOffsetsOfEachIndex) {
    // The same set is bound at two indices.
    DescriptorSetHandle const ds = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, ds, { 256 });
    bind(1, ds, { 512 });
    commit(1, 0b11);
    auto const calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds), getVkSet(ds) }, { 256, 512 });
}

TEST_F(VulkanDescriptorSetCacheTest, KeepsTheOffsetsAfterTheCommandStreamIsReused) {
    DescriptorSetHandle const ds0 = createSet(mStaticLayout);
    DescriptorSetHandle const ds1 = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    // This draw doesn't use set 1, which stays stashed for the next one.
    bind(0, ds0, {});
    bindAndClobberOffset(1, ds1, 512);
    commit(1, 0b01);
    ASSERT_EQ(recorder.take().size(), 1u);
    commit(1, 0b11);
    auto calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 1, { getVkSet(ds1) }, { 512 });

    // Binding set 0 with another pipeline layout disturbs set 1, which must be bound again.
    bind(0, ds0, {});
    commit(2, 0b11);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds0), getVkSet(ds1) }, { 512 });
}

TEST_F(VulkanDescriptorSetCacheTest, BindsAgainWhenAHigherSetWasBoundWithAnotherLayout) {
    DescriptorSetHandle const ds0 = createSet(mDynamicLayout);
    DescriptorSetHandle const ds1 = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, ds0, { 256 });
    bind(1, ds1, { 512 });
    commit(1, 0b11);
    ASSERT_EQ(recorder.take().size(), 1u);

    bind(1, ds1, { 512 });
    commit(2, 0b11);
    auto calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 1, { getVkSet(ds1) }, { 512 });

    // The previous bind may have disturbed set 0, which was last bound with layout 1.
    bind(0, ds0, { 256 });
    bind(1, ds1, { 512 });
    commit(2, 0b11);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(ds0) }, { 256 });
}

TEST_F(VulkanDescriptorSetCacheTest, DoesNotBindASetThatNoDrawUsesWithTheNewLayout) {
    // Layout 1 has set layouts { static, dynamic, static }. Layout 2 has a different set layout at
    // index 0 and a static one at index 1, and its programs don't use set 1.
    DescriptorSetHandle const ds0 = createSet(mStaticLayout);
    DescriptorSetHandle const otherDs0 = createSet(createLayout(1, 0), 1);
    DescriptorSetHandle const ds1 = createSet(mDynamicLayout);
    DescriptorSetHandle const ds2 = createSet(mStaticLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, ds0, {});
    bind(1, ds1, { 256 });
    bind(2, ds2, {});
    commit(1, 0b111);
    ASSERT_EQ(recorder.take().size(), 1u);

    // This program doesn't use set 0 either. Vulkan now considers the sets 0 and 1 to be bound with
    // layout 2, but their contents are undefined.
    bind(2, ds2, {});
    commit(2, 0b111);
    auto calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 2, { getVkSet(ds2) }, {});

    // So binding set 0 with layout 2 doesn't disturb set 2. It must not bind set 1 either, because
    // ds1 isn't compatible with layout 2.
    bind(0, otherDs0, {});
    bind(2, ds2, {});
    commit(2, 0b111);
    calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { getVkSet(otherDs0) }, {});
}

TEST_F(VulkanDescriptorSetCacheTest, KeepsTheBindingsAcrossRenderPasses) {
    DescriptorSetHandle const ds = createSet(mDynamicLayout);
    RenderTargetHandle const target = createTarget(1);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    for (size_t expectedCalls : { 1, 0 }) {
        beginRenderPass(target);
        bind(0, ds, { 256 });
        commit(1, 0b1);
        EXPECT_EQ(recorder.take().size(), expectedCalls);
        getDriverApi().endRenderPass();
    }
}

TEST_F(VulkanDescriptorSetCacheTest, BindsAgainInEveryMultiviewSubpass) {
    // With multiview, Vulkan makes the bindings undefined at the start of every subpass.
    if (!Peer::isMultiviewEnabled(getVulkanDriver())) {
        GTEST_SKIP() << "Multiview isn't supported";
    }

    DescriptorSetHandle const ds0 = createSet(mStaticLayout);
    DescriptorSetHandle const ds1 = createSet(mDynamicLayout);
    RenderTargetHandle const target = createTarget(2);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    auto const expectBothSets = [&]() {
        commit(1, 0b11);
        auto const calls = recorder.take();
        ASSERT_EQ(calls.size(), 1u);
        expectCall(calls[0], 0, { getVkSet(ds0), getVkSet(ds1) }, { 256 });
        // Nothing changed since the last draw.
        commit(1, 0b11);
        EXPECT_TRUE(recorder.take().empty());
    };

    beginRenderPass(target);
    bind(0, ds0, {});
    bind(1, ds1, { 256 });
    expectBothSets();

    // The backend can't create valid render passes with two subpasses yet (see
    // isFrameBufferFetchSupported()), so only the driver believes that there is a second one.
    // Neither set is given to bind() again.
    Peer::setSubpassMask(getVulkanDriver(), 1);
    auto const vkCmdNextSubpass = std::exchange(bluevk::vkCmdNextSubpass,
            [](VkCommandBuffer, VkSubpassContents) {});
    getDriverApi().nextSubpass();
    executeCommands();
    bluevk::vkCmdNextSubpass = vkCmdNextSubpass;
    expectBothSets();
    getDriverApi().endRenderPass();

    // The same set and offset are given to bind() again, before the render pass starts.
    bind(1, ds1, { 256 });
    beginRenderPass(target);
    expectBothSets();
    getDriverApi().endRenderPass();
}

TEST_F(VulkanDescriptorSetCacheTest, HoldsASetOncePerCommandBuffer) {
    DescriptorSetHandle const dsh = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, dsh, { 0 });
    commit(1, 0b1);
    VulkanSetPtr const set = getSet(dsh);
    EXPECT_TRUE(set->isReferencedBy(Peer::commands(getVulkanDriver()).get()));
    uint32_t const refCount = set->getCount();

    for (uint32_t i = 1; i <= 10; i++) {
        bind(0, dsh, { SLOT_SIZE * (i % SLOT_COUNT) });
        commit(1, 0b1);
    }
    EXPECT_EQ(recorder.take().size(), 11u);
    EXPECT_EQ(set->getCount(), refCount);

    // The next command buffer has to hold it too.
    flushAndWait();
    EXPECT_FALSE(set->isReferencedBy(Peer::commands(getVulkanDriver()).get()));
    bind(0, dsh, { SLOT_SIZE * (10 % SLOT_COUNT) });
    commit(1, 0b1);
    EXPECT_EQ(recorder.take().size(), 1u);
    EXPECT_TRUE(set->isReferencedBy(Peer::commands(getVulkanDriver()).get()));
    EXPECT_EQ(set->getCount(), refCount);
}

TEST_F(VulkanDescriptorSetCacheTest, BindsAgainWhenTheContentsChanged) {
    DescriptorSetHandle const dsh = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, dsh, { 256 });
    commit(1, 0b1);
    ASSERT_EQ(recorder.take().size(), 1u);

    // The command buffer doesn't hold this buffer yet.
    BufferObjectHandle const otherUbo = createUbo();
    getDriverApi().updateDescriptorSetBuffer(dsh, 0, otherUbo, 0, sizeof(float4));
    VulkanSetPtr const set = getSet(dsh);
    VulkanCommandBuffer& commands = Peer::commands(getVulkanDriver()).get();
    EXPECT_FALSE(set->isReferencedBy(commands));

    bind(0, dsh, { 256 });
    commit(1, 0b1);
    EXPECT_EQ(recorder.take().size(), 1u);
    EXPECT_TRUE(set->isReferencedBy(commands));
}

TEST_F(VulkanDescriptorSetCacheTest, BindsAgainWhenTheSetWasCloned) {
    DescriptorSetHandle const dsh = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    bind(0, dsh, { 256 });
    commit(1, 0b1);
    ASSERT_EQ(recorder.take().size(), 1u);

    // This is what happens when an external image is set.
    VulkanSetPtr const set = getSet(dsh);
    VulkanCommandBuffer& commands = Peer::commands(getVulkanDriver()).get();
    VkDescriptorSet const oldVkSet = set->getVkSet();
    Peer::cache(getVulkanDriver()).cloneSet(set, {});
    ASSERT_NE(set->getVkSet(), oldVkSet);
    EXPECT_FALSE(set->isReferencedBy(commands));

    bind(0, dsh, { 256 });
    commit(1, 0b1);
    auto const calls = recorder.take();
    ASSERT_EQ(calls.size(), 1u);
    expectCall(calls[0], 0, { set->getVkSet() }, { 256 });
    EXPECT_TRUE(set->isReferencedBy(commands));
}

TEST_F(VulkanDescriptorSetCacheTest, TracksTwoCommandBuffersAtOnce) {
    // There is one recording command buffer in the regular pool and one in the protected pool.
    // Protected memory is rarely supported, so use another regular pool in its place.
    VulkanDriver& driver = getVulkanDriver();
    auto pool = Peer::createSecondPool(driver);
    VulkanCommandBuffer& first = Peer::commands(driver).get();
    VulkanCommandBuffer& second = pool->getRecording();
    ASSERT_NE(first.age(), second.age());

    DescriptorSetHandle const dsh = createSet(mDynamicLayout);
    BindRecorder recorder(BindRecorder::Mode::SWALLOW);

    VulkanCommandBuffer* const order[] = { &first, &second, &first };
    for (VulkanCommandBuffer* commands : order) {
        bind(0, dsh, { 256 });
        commit(1, 0b1, commands);
        auto const calls = recorder.take();
        ASSERT_EQ(calls.size(), 1u);
        EXPECT_EQ(calls[0].commands, commands->buffer());
        expectCall(calls[0], 0, { getVkSet(dsh) }, { 256 });
    }

    // Once the first command buffer has completed, the second one still uses the VkDescriptorSet.
    // It must not be recycled when the set is cloned.
    VkDescriptorSet const oldVkSet = getVkSet(dsh);
    flushAndWait();
    Peer::cache(driver).cloneSet(getSet(dsh), {});
    EXPECT_NE(getVkSet(createSet(mDynamicLayout)), oldVkSet);
}

TEST_F(VulkanDescriptorSetCacheTest, DrawsWithTheRightOffsets) {
    static char const* const vs = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
#if defined(TARGET_VULKAN_ENVIRONMENT)
    // In Vulkan, clip space is upside down, which would cull the triangle.
    gl_Position.y = -gl_Position.y;
#endif
})";
    static char const* const fs = R"(#version 450 core
precision mediump int; precision highp float;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Set0 { vec4 color; } s0;
layout(set = 1, binding = 0, std140) uniform Set1 { vec4 color; } s1;
layout(set = 2, binding = 0, std140) uniform Set2 { vec4 color; } s2;
void main() {
    fragColor = vec4(s0.color.r, s1.color.g, s2.color.b, 1.0);
})";

    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    // The color in slot i is 51 * i in all channels.
    std::array<float4, SLOT_COUNT * SLOT_SIZE / sizeof(float4)> slots{};
    for (uint32_t i = 0; i < SLOT_COUNT; i++) {
        slots[i * SLOT_SIZE / sizeof(float4)] = float4(float(i) / 5.0f);
    }
    api.updateBufferObject(mUbo, BufferDescriptor(slots.data(), sizeof(slots)), 0);

    TrianglePrimitive triangle(api);
    static constexpr float2 FULL_SCREEN[3] = { { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
    triangle.updateVertices(FULL_SCREEN);

    ShaderGenerator shaderGen(vs, fs, sBackend, sIsMobilePlatform);
    Program program = shaderGen.getProgram(api);
    static constexpr char const* SET_NAMES[3] = { "Set0", "Set1", "Set2" };
    for (descriptor_set_t i = 0; i < 3; i++) {
        Program::DescriptorBindingsInfo bindings(1);
        bindings[0] = { utils::CString(SET_NAMES[i]), DescriptorType::UNIFORM_BUFFER, 0 };
        program.descriptorBindings(i, std::move(bindings));
    }

    PipelineState ps = getColorWritePipelineState();
    ps.program = addCleanup(api.createProgram(std::move(program)));
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();
    DescriptorSetHandle sets[3];
    for (size_t i = 0; i < 3; i++) {
        ps.pipelineLayout.setLayout[i] = mDynamicLayout;
        sets[i] = createSet(mDynamicLayout);
    }

    struct Draw {
        std::array<uint32_t, 3> slots;
        size_t expectedCalls;
        RenderTargetHandle target;
        std::array<uint8_t, TARGET_SIZE * TARGET_SIZE * 4> pixels;
    };
    std::array<Draw, 5> draws{ {
        { { 1, 2, 3 }, 1 },
        { { 1, 2, 3 }, 0 }, // nothing changed
        { { 1, 4, 3 }, 1 }, // one set
        { { 5, 4, 0 }, 2 }, // two separate sets
        { { 5, 3, 2 }, 1 }, // two neighbours
    } };

    BindRecorder recorder(BindRecorder::Mode::FORWARD);
    api.beginFrame(0, 0, 0);
    for (Draw& draw : draws) {
        draw.target = createTarget(1);
        beginRenderPass(draw.target);
        for (uint8_t i = 0; i < 3; i++) {
            bind(i, sets[i], { draw.slots[i] * SLOT_SIZE });
        }
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        executeCommands();
        EXPECT_EQ(recorder.take().size(), draw.expectedCalls);
    }
    api.commit(swapChain);
    api.endFrame(0);

    for (Draw& draw : draws) {
        api.readPixels(draw.target, 0, 0, TARGET_SIZE, TARGET_SIZE,
                PixelBufferDescriptor(draw.pixels.data(), draw.pixels.size(),
                        PixelDataFormat::RGBA, PixelDataType::UBYTE));
    }
    flushAndWait();

    for (size_t i = 0; i < draws.size(); i++) {
        for (size_t channel = 0; channel < 3; channel++) {
            EXPECT_NEAR(draws[i].pixels[channel], 51 * draws[i].slots[channel], 1)
                    << "draw " << i << " channel " << channel;
        }
    }
}

} // namespace test
