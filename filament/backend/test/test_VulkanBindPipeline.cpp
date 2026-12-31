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
#include "ShaderGenerator.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/memory/Resource.h"
#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <utils/FixedCapacityVector.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct VulkanBindPipelineTestPeer {
    static VulkanProgram const* boundProgram(VulkanDriver const& driver) {
        auto const& program = driver.mPipelineState.program;
        return program ? program.get() : nullptr;
    }

    static VkPipelineLayout boundPipelineLayout(VulkanDriver const& driver) {
        return driver.mPipelineState.pipelineLayout;
    }

    static VkCommandBuffer currentCommandBuffer(VulkanDriver const& driver) {
        return driver.mCurrentRenderPass.commandBuffer->buffer();
    }

    static bool isBindDeferred(VulkanDriver const& driver) {
        return driver.mPipelineState.bindInDraw.first;
    }

    static PipelineLayout::SetLayout const& cachedSetLayouts(VulkanDriver const& driver) {
        return driver.mLastPipelineLayout.setLayouts;
    }

    static VkDescriptorSetLayout cachedVkLayout(VulkanDriver const& driver, size_t set) {
        return driver.mLastPipelineLayout.vkLayouts[set];
    }

    static Handle<HwProgram> cachedProgram(VulkanDriver const& driver) {
        return driver.mLastPipelineLayout.program;
    }

    static VkDescriptorSetLayout vkLayout(VulkanDriver& driver,
            Handle<HwDescriptorSetLayout> handle) {
        return fvkmemory::resource_ptr<VulkanDescriptorSetLayout>::cast(
                &driver.mResourceManager, handle)->getVkLayout();
    }

    // Makes the driver consider that the descriptor set has an external texture. We don't want to
    // depend on the device supporting YCbCr conversions.
    static void setExternalSamplerBound(VulkanDriver& driver, Handle<HwDescriptorSet> handle) {
        fvkmemory::resource_ptr<VulkanDescriptorSet>::cast(
                &driver.mResourceManager, handle)->isAnExternalSamplerBound = true;
    }
};

namespace {

using Peer = VulkanBindPipelineTestPeer;

constexpr uint32_t SIZE = 64;

std::string const FULLSCREEN_VERTEX_SHADER(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const GREEN_FRAGMENT_SHADER(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

std::string const PUSH_CONSTANT_FRAGMENT_SHADER(R"(#version 450 core
layout(push_constant) uniform PushConstants {
    float red;
    float blue;
} pushConstants;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(pushConstants.red, 0.0, pushConstants.blue, 1.0);
}
)");

constexpr uint8_t RED = 0;
constexpr uint8_t BLUE = 1;

// Checks the push constants recorded while in scope, by intercepting the Vulkan entry point.
class ScopedPushConstantChecker {
public:
    explicit ScopedPushConstantChecker(VulkanDriver const& driver) noexcept
            : mPrevious(bluevk::vkCmdPushConstants) {
        sDriver = &driver;
        sCount = 0;
        sNext = mPrevious;
        bluevk::vkCmdPushConstants = &hook;
    }

    ~ScopedPushConstantChecker() { bluevk::vkCmdPushConstants = mPrevious; }

    ScopedPushConstantChecker(ScopedPushConstantChecker const&) = delete;
    ScopedPushConstantChecker& operator=(ScopedPushConstantChecker const&) = delete;

    size_t getCount() const noexcept { return sCount; }

private:
    static VKAPI_ATTR void VKAPI_CALL hook(VkCommandBuffer cmdbuf, VkPipelineLayout layout,
            VkShaderStageFlags stages, uint32_t offset, uint32_t size, void const* values) {
        sCount++;
        EXPECT_NE(layout, VkPipelineLayout(VK_NULL_HANDLE));
        EXPECT_EQ(layout, Peer::boundPipelineLayout(*sDriver));
        EXPECT_EQ(cmdbuf, Peer::currentCommandBuffer(*sDriver));
        sNext(cmdbuf, layout, stages, offset, size, values);
    }

    static inline size_t sCount = 0;
    static inline VulkanDriver const* sDriver = nullptr;
    static inline PFN_vkCmdPushConstants sNext = nullptr;
    PFN_vkCmdPushConstants const mPrevious;
};

} // anonymous namespace

// ------------------------------------------------------------------------------------------------

class VulkanResourcePtrTest : public ::testing::Test {
protected:
    using Layout = VulkanDescriptorSetLayout;
    using LayoutPtr = fvkmemory::resource_ptr<Layout>;
    using ResourcePtr = fvkmemory::resource_ptr<fvkmemory::Resource>;

    ~VulkanResourcePtrTest() override { mResourceManager.terminate(); }

    LayoutPtr makeLayout() {
        return LayoutPtr::construct(&mResourceManager, DescriptorSetLayout{},
                VkDescriptorSetLayout(VK_NULL_HANDLE));
    }

    fvkmemory::ResourceManager mResourceManager{ 1024 * 1024, false, false };
};

TEST_F(VulkanResourcePtrTest, ConvertingMoveConstructorTransfersReference) {
    LayoutPtr layout = makeLayout();
    Layout const* const object = layout.get();
    ASSERT_EQ(object->getCount(), 1u);

    ResourcePtr const base(std::move(layout));
    EXPECT_FALSE(layout);
    EXPECT_EQ(base.get(), object);
    EXPECT_EQ(object->getCount(), 1u);
}

TEST_F(VulkanResourcePtrTest, ConvertingMoveAssignment) {
    LayoutPtr first = makeLayout();
    LayoutPtr second = makeLayout();
    LayoutPtr const secondOwner = second;
    ASSERT_EQ(first->getCount(), 1u);
    ASSERT_EQ(second->getCount(), 2u);

    // Assigning to an empty pointer transfers the reference.
    ResourcePtr base;
    base = std::move(second);
    EXPECT_FALSE(second);
    EXPECT_EQ(base.get(), secondOwner.get());
    EXPECT_EQ(secondOwner->getCount(), 2u);

    // Assigning over another object releases that object.
    LayoutPtr const firstOwner = first;
    base = std::move(first);
    EXPECT_FALSE(first);
    EXPECT_EQ(base.get(), firstOwner.get());
    EXPECT_EQ(firstOwner->getCount(), 2u);
    EXPECT_EQ(secondOwner->getCount(), 1u);

    // Assigning an empty pointer releases the object as well.
    base = std::move(first);
    EXPECT_FALSE(base);
    EXPECT_EQ(firstOwner->getCount(), 1u);
}

TEST_F(VulkanResourcePtrTest, ConvertingMoveAssignmentOfSameObjectReleasesOneReference) {
    LayoutPtr layout = makeLayout();
    LayoutPtr const owner = layout;
    ResourcePtr base = layout;
    ASSERT_EQ(owner->getCount(), 3u);

    base = std::move(layout);
    EXPECT_FALSE(layout);
    EXPECT_EQ(base.get(), owner.get());
    EXPECT_EQ(owner->getCount(), 2u);
}

TEST_F(VulkanResourcePtrTest, PeekDoesNotReference) {
    LayoutPtr const layout = makeLayout();
    EXPECT_EQ(LayoutPtr::peek(&mResourceManager, Handle<Layout>(layout.id())), layout.get());
    EXPECT_EQ(layout->getCount(), 1u);
}

TEST_F(VulkanResourcePtrTest, Rebind) {
    LayoutPtr const first = makeLayout();
    LayoutPtr const second = makeLayout();

    LayoutPtr bound;
    bound.rebind(&mResourceManager, Handle<Layout>(first.id()));
    EXPECT_EQ(bound.get(), first.get());
    EXPECT_EQ(first->getCount(), 2u);

    bound.rebind(&mResourceManager, Handle<Layout>(first.id()));
    EXPECT_EQ(bound.get(), first.get());
    EXPECT_EQ(first->getCount(), 2u);

    bound.rebind(&mResourceManager, Handle<Layout>(second.id()));
    EXPECT_EQ(bound.get(), second.get());
    EXPECT_EQ(first->getCount(), 1u);
    EXPECT_EQ(second->getCount(), 2u);

    // Handles are only unique within a ResourceManager.
    fvkmemory::ResourceManager otherManager{ 1024 * 1024, false, false };
    {
        LayoutPtr const other = LayoutPtr::construct(&otherManager, DescriptorSetLayout{},
                VkDescriptorSetLayout(VK_NULL_HANDLE));
        ASSERT_EQ(other.id(), first.id());
        bound.rebind(&mResourceManager, Handle<Layout>(first.id()));
        bound.rebind(&otherManager, Handle<Layout>(other.id()));
        EXPECT_EQ(bound.get(), other.get());
        bound = {};
    }
    otherManager.terminate();
}

// ------------------------------------------------------------------------------------------------

class VulkanBindPipelineTest : public BackendTest {
protected:
    VulkanDriver& getVulkanDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    // Must be called first, this can't be done by SetUp() because the backend may not be Vulkan.
    void init() {
        DriverApi& api = getDriverApi();
        mSwapChain = addCleanup(api.createSwapChainHeadless(SIZE, SIZE, 0));
        api.makeCurrent(mSwapChain, mSwapChain);
        auto const color = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
        mRenderTarget = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, SIZE, SIZE, 1,
                1, {{ color }}, {}, {}));
    }

    Handle<HwProgram> createGreenProgram() {
        ShaderGenerator generator(FULLSCREEN_VERTEX_SHADER, GREEN_FRAGMENT_SHADER, sBackend,
                sIsMobilePlatform);
        return getDriverApi().createProgram(generator.getProgram(getDriverApi()));
    }

    Handle<HwProgram> createPushConstantProgram() {
        ShaderGenerator generator(FULLSCREEN_VERTEX_SHADER, PUSH_CONSTANT_FRAGMENT_SHADER,
                sBackend, sIsMobilePlatform);
        ShaderGenerator::PushConstants constants(2);
        constants[RED] = { "pushConstants.red", ConstantType::FLOAT };
        constants[BLUE] = { "pushConstants.blue", ConstantType::FLOAT };
        ShaderGenerator::PushConstants const none;
        return getDriverApi().createProgram(
                generator.getProgramWithPushConstants(getDriverApi(), { none, constants, none }));
    }

    Handle<HwDescriptorSetLayout> createLayout(DescriptorType type) {
        utils::FixedCapacityVector<DescriptorSetLayoutDescriptor> descriptors(1);
        descriptors[0] = { type, ShaderStageFlags::ALL_SHADER_STAGE_FLAGS, 0 };
        return getDriverApi().createDescriptorSetLayout({ .descriptors = std::move(descriptors) });
    }

    static PipelineState makePipelineState(TrianglePrimitive const& triangle,
            Handle<HwProgram> program, Handle<HwDescriptorSetLayout> layout) {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        ps.program = program;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        ps.pipelineLayout.setLayout[0] = layout;
        return ps;
    }

    // From now on, the driver defers binding the pipelines whose layouts have external samplers.
    // `layout` must have one of them.
    void bindExternalImage(Handle<HwDescriptorSetLayout> layout) {
        DriverApi& api = getDriverApi();
        auto const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, 1, TextureUsage::SAMPLEABLE));
        auto const stream = api.createStreamAcquired();
        mCleanup->addPostCall([this, stream] { getDriverApi().destroyStream(stream); });
        api.setExternalStream(texture, stream);
        auto const set = addCleanup(api.createDescriptorSet(layout));
        api.updateDescriptorSetTexture(set, 0, texture, {});
    }

    void beginPass(TargetBufferFlags clear) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = clear;
        params.clearColor = { 0.0, 0.0, 0.0, 1.0 };
        params.viewport = { 0, 0, SIZE, SIZE };
        getDriverApi().beginRenderPass(mRenderTarget, params);
    }

    void draw(TrianglePrimitive const& triangle, bool rightHalf) {
        DriverApi& api = getDriverApi();
        api.scissor({ rightHalf ? int32_t(SIZE / 2) : 0, 0, SIZE / 2, SIZE });
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
    }

    // Binds the pipeline in a render pass of its own, without drawing.
    void bindOnly(PipelineState const& ps) {
        DriverApi& api = getDriverApi();
        {
            RenderFrame frame(api);
            beginPass(TargetBufferFlags::NONE);
            api.bindPipeline(ps);
            api.endRenderPass();
            api.commit(mSwapChain);
        }
        flushAndWait();
    }

    void readPixels() {
        mPixels.assign(SIZE * SIZE * 4, 0);
        PixelBufferDescriptor descriptor(mPixels.data(), mPixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE);
        getDriverApi().readPixels(mRenderTarget, 0, 0, SIZE, SIZE, std::move(descriptor));
    }

    void expectColors(uint32_t left, uint32_t right) const {
        EXPECT_EQ(getColor(SIZE / 4), left);
        EXPECT_EQ(getColor(3 * SIZE / 4), right);
    }

    static constexpr uint32_t COLOR_RED = 0xFF0000;
    static constexpr uint32_t COLOR_GREEN = 0x00FF00;
    static constexpr uint32_t COLOR_BLUE = 0x0000FF;

    Handle<HwSwapChain> mSwapChain;
    Handle<HwRenderTarget> mRenderTarget;

private:
    uint32_t getColor(uint32_t x) const {
        uint8_t const* const p = mPixels.data() + (SIZE / 2 * SIZE + x) * 4;
        return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | uint32_t(p[2]);
    }

    std::vector<uint8_t> mPixels;
};

// Alternates programs that share their set layouts, and changes the dynamic state in between.
TEST_F(VulkanBindPipelineTest, ConsecutiveBinds) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    DriverApi& api = getDriverApi();
    auto const green = addCleanup(createGreenProgram());
    auto const pushConstant = addCleanup(createPushConstantProgram());
    auto const layout = addCleanup(createLayout(DescriptorType::UNIFORM_BUFFER));
    TrianglePrimitive triangle(api);
    PipelineState const greenState = makePipelineState(triangle, green, layout);
    PipelineState const pushConstantState = makePipelineState(triangle, pushConstant, layout);
    PipelineState noColorState = pushConstantState;
    noColorState.rasterState.colorWrite = false;

    {
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);
        api.bindPipeline(greenState);
        draw(triangle, /*rightHalf=*/false);
        draw(triangle, /*rightHalf=*/true);
        api.bindPipeline(pushConstantState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 1.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 0.0f);
        draw(triangle, /*rightHalf=*/true);
        api.bindPipeline(noColorState);
        draw(triangle, /*rightHalf=*/false);
        api.endRenderPass();
        readPixels();
        api.commit(mSwapChain);
    }
    flushAndWait();

    expectColors(COLOR_GREEN, COLOR_RED);
    EXPECT_EQ(Peer::cachedProgram(getVulkanDriver()), pushConstant);
    EXPECT_EQ(Peer::cachedSetLayouts(getVulkanDriver())[0], layout);

    // Binding the same program again doesn't look it up.
    VulkanProgram const* const program = Peer::boundProgram(getVulkanDriver());
    VkPipelineLayout const pipelineLayout = Peer::boundPipelineLayout(getVulkanDriver());
    bindOnly(pushConstantState);
    EXPECT_EQ(Peer::boundProgram(getVulkanDriver()), program);
    EXPECT_EQ(Peer::boundPipelineLayout(getVulkanDriver()), pipelineLayout);

    // Neither does the same program with other set layouts.
    auto const otherLayout = addCleanup(createLayout(DescriptorType::SAMPLER_2D_FLOAT));
    bindOnly(makePipelineState(triangle, pushConstant, otherLayout));
    EXPECT_EQ(Peer::boundProgram(getVulkanDriver()), program);
    EXPECT_NE(Peer::boundPipelineLayout(getVulkanDriver()), pipelineLayout);

    // The push constants are part of the pipeline layout.
    bindOnly(greenState);
    EXPECT_NE(Peer::boundProgram(getVulkanDriver()), program);
    EXPECT_NE(Peer::boundPipelineLayout(getVulkanDriver()), pipelineLayout);
}

// Handles are recycled, so what's known of a destroyed layout must not be used for another one that
// got the same handle.
TEST_F(VulkanBindPipelineTest, RecycledSetLayoutHandle) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    auto const program = addCleanup(createGreenProgram());
    TrianglePrimitive triangle(getDriverApi());

    auto const uniformLayout = createLayout(DescriptorType::UNIFORM_BUFFER);
    bindOnly(makePipelineState(triangle, program, uniformLayout));
    VkDescriptorSetLayout const uniformVkLayout = Peer::cachedVkLayout(getVulkanDriver(), 0);
    VkPipelineLayout const uniformPipelineLayout = Peer::boundPipelineLayout(getVulkanDriver());
    ASSERT_NE(uniformVkLayout, VkDescriptorSetLayout(VK_NULL_HANDLE));

    // The handle comes back once its age has wrapped around. Handles are freed by endFrame().
    constexpr size_t MAX_ATTEMPTS = 64;
    Handle<HwDescriptorSetLayout> samplerLayout = uniformLayout;
    for (size_t i = 0; i < MAX_ATTEMPTS; i++) {
        getDriverApi().destroyDescriptorSetLayout(samplerLayout);
        { RenderFrame frame(getDriverApi()); }
        flushAndWait();
        samplerLayout = createLayout(DescriptorType::SAMPLER_2D_FLOAT);
        flushAndWait();
        if (samplerLayout == uniformLayout) {
            break;
        }
    }
    addCleanup(samplerLayout);
    ASSERT_EQ(samplerLayout, uniformLayout);
    ASSERT_NE(Peer::vkLayout(getVulkanDriver(), samplerLayout), uniformVkLayout);

    bindOnly(makePipelineState(triangle, program, samplerLayout));
    EXPECT_EQ(Peer::cachedVkLayout(getVulkanDriver(), 0),
            Peer::vkLayout(getVulkanDriver(), samplerLayout));
    EXPECT_NE(Peer::boundPipelineLayout(getVulkanDriver()), uniformPipelineLayout);
}

TEST_F(VulkanBindPipelineTest, DestroyedProgramIsForgotten) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    DriverApi& api = getDriverApi();
    auto const layout = addCleanup(createLayout(DescriptorType::UNIFORM_BUFFER));
    TrianglePrimitive triangle(api);

    auto const green = createGreenProgram();
    bindOnly(makePipelineState(triangle, green, layout));
    EXPECT_EQ(Peer::cachedProgram(getVulkanDriver()), green);

    api.destroyProgram(green);
    flushAndWait();
    EXPECT_FALSE(Peer::cachedProgram(getVulkanDriver()));

    // The replacement has push constants, so it needs another pipeline layout.
    auto const pushConstant = addCleanup(createPushConstantProgram());
    {
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);
        api.bindPipeline(makePipelineState(triangle, pushConstant, layout));
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 1.0f);
        draw(triangle, /*rightHalf=*/false);
        draw(triangle, /*rightHalf=*/true);
        api.endRenderPass();
        readPixels();
        api.commit(mSwapChain);
    }
    flushAndWait();
    expectColors(COLOR_BLUE, COLOR_BLUE);
}

// When external samplers are used, the pipeline is only bound when drawing. The push constants
// written in the meantime must reach the draw.
TEST_F(VulkanBindPipelineTest, PushConstantsWithDeferredBind) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    DriverApi& api = getDriverApi();
    auto const green = addCleanup(createGreenProgram());
    auto const pushConstant = addCleanup(createPushConstantProgram());
    auto const layout = addCleanup(createLayout(DescriptorType::SAMPLER_EXTERNAL));
    auto const set = addCleanup(api.createDescriptorSet(layout));
    TrianglePrimitive triangle(api);
    PipelineState const greenState = makePipelineState(triangle, green, layout);
    PipelineState const pushConstantState = makePipelineState(triangle, pushConstant, layout);

    // Nothing external is bound yet, so this isn't deferred.
    bindOnly(pushConstantState);
    EXPECT_FALSE(Peer::isBindDeferred(getVulkanDriver()));
    EXPECT_NE(Peer::boundPipelineLayout(getVulkanDriver()), VkPipelineLayout(VK_NULL_HANDLE));

    bindExternalImage(layout);

    bindOnly(greenState);
    EXPECT_TRUE(Peer::isBindDeferred(getVulkanDriver()));
    EXPECT_EQ(Peer::boundPipelineLayout(getVulkanDriver()), VkPipelineLayout(VK_NULL_HANDLE));

    ScopedPushConstantChecker const checker(getVulkanDriver());
    {
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);
        api.bindDescriptorSet(set, 0, {});

        api.bindPipeline(pushConstantState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 1.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 0.0f);
        draw(triangle, /*rightHalf=*/false);

        // The pipeline is now bound, these are written immediately.
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 1.0f);
        draw(triangle, /*rightHalf=*/true);
        api.endRenderPass();
        readPixels();
        api.commit(mSwapChain);
    }
    flushAndWait();
    EXPECT_EQ(checker.getCount(), 4u);
    expectColors(COLOR_RED, COLOR_BLUE);
}

// The push constants written after a deferred bind that isn't drawn are not lost if the same
// program is bound again, and stay ordered with the ones that are written immediately.
TEST_F(VulkanBindPipelineTest, QueuedPushConstantsAreFlushedByRegularBind) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    DriverApi& api = getDriverApi();
    auto const program = addCleanup(createPushConstantProgram());
    auto const externalLayout = addCleanup(createLayout(DescriptorType::SAMPLER_EXTERNAL));
    auto const externalSet = addCleanup(api.createDescriptorSet(externalLayout));
    auto const regularLayout = addCleanup(createLayout(DescriptorType::UNIFORM_BUFFER));
    auto const regularSet = addCleanup(api.createDescriptorSet(regularLayout));
    TrianglePrimitive triangle(api);
    PipelineState const regularState = makePipelineState(triangle, program, regularLayout);
    PipelineState const deferredState = makePipelineState(triangle, program, externalLayout);

    bindExternalImage(externalLayout);
    flushAndWait();

    ScopedPushConstantChecker const checker(getVulkanDriver());
    {
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);
        api.bindPipeline(regularState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 1.0f);

        api.bindPipeline(deferredState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 1.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 0.0f);

        api.bindPipeline(regularState);
        api.bindDescriptorSet(regularSet, 0, {{ 0 }, api });
        draw(triangle, /*rightHalf=*/false);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 1.0f);

        api.bindPipeline(deferredState);
        api.bindDescriptorSet(externalSet, 0, {});
        draw(triangle, /*rightHalf=*/true);
        api.endRenderPass();
        readPixels();
        api.commit(mSwapChain);
    }
    flushAndWait();
    EXPECT_EQ(checker.getCount(), 6u);
    expectColors(COLOR_RED, COLOR_BLUE);
}

// The push constants queued for a draw that doesn't happen must not reach a later one.
TEST_F(VulkanBindPipelineTest, AbandonedPushConstants) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    DriverApi& api = getDriverApi();
    auto const green = addCleanup(createGreenProgram());
    auto const pushConstant = addCleanup(createPushConstantProgram());
    auto const externalLayout = addCleanup(createLayout(DescriptorType::SAMPLER_EXTERNAL));
    auto const externalSet = addCleanup(api.createDescriptorSet(externalLayout));
    auto const regularLayout = addCleanup(createLayout(DescriptorType::UNIFORM_BUFFER));
    TrianglePrimitive triangle(api);
    PipelineState const regularState = makePipelineState(triangle, pushConstant, regularLayout);
    PipelineState const deferredState = makePipelineState(triangle, pushConstant, externalLayout);
    PipelineState const greenState = makePipelineState(triangle, green, externalLayout);

    bindExternalImage(externalLayout);
    flushAndWait();

    ScopedPushConstantChecker const checker(getVulkanDriver());
    {
        // Abandoned by the end of the render pass.
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);
        api.bindPipeline(deferredState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 1.0f);
        api.endRenderPass();
        api.commit(mSwapChain);
    }
    {
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);
        api.bindPipeline(regularState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 0.0f);

        // Abandoned by the switch to another program.
        api.bindPipeline(deferredState);
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 1.0f);
        api.bindPipeline(greenState);

        // Only the last value of a constant is written.
        api.bindPipeline(deferredState);
        api.bindDescriptorSet(externalSet, 0, {});
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 1.0f);
        draw(triangle, /*rightHalf=*/false);
        draw(triangle, /*rightHalf=*/true);
        api.endRenderPass();
        readPixels();
        api.commit(mSwapChain);
    }
    flushAndWait();
    EXPECT_EQ(checker.getCount(), 3u);
    expectColors(COLOR_BLUE, COLOR_BLUE);
}

// A deferred bind follows a regular one, and the other way around.
TEST_F(VulkanBindPipelineTest, DeferredAndRegularBinds) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    DriverApi& api = getDriverApi();
    auto const green = addCleanup(createGreenProgram());
    auto const pushConstant = addCleanup(createPushConstantProgram());
    auto const externalLayout = addCleanup(createLayout(DescriptorType::SAMPLER_EXTERNAL));
    auto const externalSet = addCleanup(api.createDescriptorSet(externalLayout));
    auto const regularLayout = addCleanup(createLayout(DescriptorType::UNIFORM_BUFFER));
    auto const regularSet = addCleanup(api.createDescriptorSet(regularLayout));
    TrianglePrimitive triangle(api);
    PipelineState const regularState = makePipelineState(triangle, pushConstant, regularLayout);
    PipelineState const deferredState = makePipelineState(triangle, green, externalLayout);

    bindExternalImage(externalLayout);
    flushAndWait();
    Peer::setExternalSamplerBound(getVulkanDriver(), regularSet);

    {
        RenderFrame frame(api);
        beginPass(TargetBufferFlags::COLOR0);

        api.bindPipeline(regularState);
        api.bindDescriptorSet(regularSet, 0, {{ 0 }, api });
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 1.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 0.0f);
        draw(triangle, /*rightHalf=*/false);
        draw(triangle, /*rightHalf=*/true);

        api.bindPipeline(deferredState);
        api.bindDescriptorSet(externalSet, 0, {});
        draw(triangle, /*rightHalf=*/false);
        draw(triangle, /*rightHalf=*/true);

        // A regular bind replaces a deferred bind that hasn't been drawn, and binding the descriptor
        // set must not bring it back.
        api.bindPipeline(deferredState);
        api.bindPipeline(regularState);
        api.bindDescriptorSet(regularSet, 0, {{ 0 }, api });
        api.setPushConstant(ShaderStage::FRAGMENT, RED, 0.0f);
        api.setPushConstant(ShaderStage::FRAGMENT, BLUE, 1.0f);
        draw(triangle, /*rightHalf=*/true);
        api.endRenderPass();
        readPixels();
        api.commit(mSwapChain);
    }
    flushAndWait();
    expectColors(COLOR_GREEN, COLOR_BLUE);
    EXPECT_FALSE(Peer::isBindDeferred(getVulkanDriver()));
}

#if defined(GTEST_HAS_DEATH_TEST) && GTEST_HAS_DEATH_TEST

// Reusing what was resolved by the previous bind must not defeat the use-after-free checks.
class VulkanBindPipelineDeathTest : public VulkanBindPipelineTest {
protected:
    // This binary is multi-threaded, which the default "fast" style doesn't support.
    void SetUp() override {
        mPreviousStyle = GTEST_FLAG_GET(death_test_style);
        GTEST_FLAG_SET(death_test_style, "threadsafe");
    }
    void TearDown() override { GTEST_FLAG_SET(death_test_style, mPreviousStyle); }

private:
    std::string mPreviousStyle;
};

TEST_F(VulkanBindPipelineDeathTest, DestroyedSetLayout) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    auto const program = addCleanup(createGreenProgram());
    auto const layout = createLayout(DescriptorType::UNIFORM_BUFFER);
    TrianglePrimitive triangle(getDriverApi());
    PipelineState const ps = makePipelineState(triangle, program, layout);
    bindOnly(ps);
    getDriverApi().destroyDescriptorSetLayout(layout);
    EXPECT_DEATH(bindOnly(ps), "");
    flushAndWait();
    EXPECT_DEATH(bindOnly(ps), "");
}

TEST_F(VulkanBindPipelineDeathTest, DestroyedProgram) {
    SKIP_IF_NOT(Backend::VULKAN, "Tests the Vulkan backend");
    init();

    auto const program = createGreenProgram();
    auto const layout = addCleanup(createLayout(DescriptorType::UNIFORM_BUFFER));
    TrianglePrimitive triangle(getDriverApi());
    PipelineState const ps = makePipelineState(triangle, program, layout);
    bindOnly(ps);
    getDriverApi().destroyProgram(program);
    EXPECT_DEATH(bindOnly(ps), "");
    flushAndWait();
    EXPECT_DEATH(bindOnly(ps), "");
}

#endif // GTEST_HAS_DEATH_TEST

} // namespace test
