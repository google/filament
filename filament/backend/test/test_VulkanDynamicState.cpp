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
#include "Shader.h"
#include "Skip.h"
#include "TrianglePrimitive.h"
#include "Workarounds.h"

#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanPipelineCache.h"

#include <backend/DriverEnums.h>
#include <backend/Handle.h>
#include <backend/PipelineState.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/TargetBufferInfo.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <math/vec2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct VulkanDynamicStateTestPeer {
    static VulkanContext const& context(VulkanDriver const& driver) { return driver.mContext; }

    static VulkanCommands& commands(VulkanDriver& driver) { return driver.mCommands; }

    static VulkanPipelineCache& cache(VulkanDriver& driver) { return driver.mPipelineCache; }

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

using Peer = VulkanDynamicStateTestPeer;

constexpr uint32_t TARGET_SIZE = 8;

using Calls = std::vector<std::string>;
using Color = std::array<uint8_t, 4>;

constexpr Color BLACK = { 0, 0, 0, 255 };
constexpr Color RED = { 255, 0, 0, 255 };
constexpr Color GREEN = { 0, 255, 0, 255 };
constexpr Color BLUE = { 0, 0, 255, 255 };

// Appends the arguments that are numbers, but not the pointers and handles.
template<typename... Args>
void describe(std::string& out, Args... args) {
    auto const append = [&out](auto arg) {
        if constexpr (std::is_enum_v<decltype(arg)>) {
            out += " " + std::to_string(uint32_t(arg));
        } else if constexpr (std::is_arithmetic_v<decltype(arg)>) {
            out += " " + std::to_string(arg);
        }
    };
    (append(args), ...);
}

// vkCmdBindPipeline(). VkPipeline is a number on 32-bit platforms.
void describe(std::string&, VkPipelineBindPoint, VkPipeline) {}

// vkCmdSetColorWriteEnableEXT()
void describe(std::string& out, uint32_t count, VkBool32 const* enables) {
    for (uint32_t i = 0; i < count; i++) {
        out += enables[i] ? " on" : " off";
    }
}

Calls* sCalls = nullptr;

// Replaces a function of bluevk with one that also adds the call to sCalls.
template<auto* FUNCTION, typename = std::remove_pointer_t<decltype(FUNCTION)>>
class Hook;

template<auto* FUNCTION, typename... Args>
class Hook<FUNCTION, void(VKAPI_PTR*)(VkCommandBuffer, Args...)> {
public:
    explicit Hook(char const* name) {
        sName = name;
        sOriginal = std::exchange(*FUNCTION, record);
    }

    ~Hook() { *FUNCTION = sOriginal; }

    Hook(Hook const&) = delete;
    Hook& operator=(Hook const&) = delete;

private:
    static VKAPI_ATTR void VKAPI_CALL record(VkCommandBuffer commands, Args... args) {
        std::string call = sName;
        describe(call, args...);
        sCalls->push_back(std::move(call));
        sOriginal(commands, args...);
    }

    static inline char const* sName = nullptr;
    static inline void(VKAPI_PTR* sOriginal)(VkCommandBuffer, Args...) = nullptr;
};

// Records the binds of pipelines and the dynamic state set by the pipeline cache while in scope.
class StateRecorder {
public:
    StateRecorder() { sCalls = &mCalls; }

    ~StateRecorder() { sCalls = nullptr; }

    StateRecorder(StateRecorder const&) = delete;
    StateRecorder& operator=(StateRecorder const&) = delete;

    // Returns the calls since the last time that this was called, sorted because their order does
    // not matter. If `prefix` is given, only returns the ones that start with it.
    Calls take(std::string const& prefix = {}) {
        Calls calls = std::exchange(mCalls, {});
        calls.erase(std::remove_if(calls.begin(), calls.end(),
                [&prefix](auto const& call) { return call.compare(0, prefix.size(), prefix); }),
                calls.end());
        std::sort(calls.begin(), calls.end());
        return calls;
    }

private:
    Calls mCalls;

    Hook<&bluevk::vkCmdBindPipeline> mBindPipeline{ "BindPipeline" };
    Hook<&bluevk::vkCmdSetVertexInputEXT> mVertexInput{ "VertexInput" };
    Hook<&bluevk::vkCmdSetDepthBias> mDepthBias{ "DepthBias" };
    Hook<&bluevk::vkCmdSetCullModeEXT> mCullMode{ "CullMode" };
    Hook<&bluevk::vkCmdSetFrontFaceEXT> mFrontFace{ "FrontFace" };
    Hook<&bluevk::vkCmdSetPrimitiveTopologyEXT> mTopology{ "PrimitiveTopology" };
    Hook<&bluevk::vkCmdSetDepthTestEnableEXT> mDepthTest{ "DepthTestEnable" };
    Hook<&bluevk::vkCmdSetDepthWriteEnableEXT> mDepthWrite{ "DepthWriteEnable" };
    Hook<&bluevk::vkCmdSetDepthCompareOpEXT> mDepthCompare{ "DepthCompareOp" };
    Hook<&bluevk::vkCmdSetDepthBiasEnableEXT> mDepthBiasEnable{ "DepthBiasEnable" };
    Hook<&bluevk::vkCmdSetColorWriteEnableEXT> mColorWrite{ "ColorWriteEnable" };
    Hook<&bluevk::vkCmdSetStencilTestEnableEXT> mStencilTest{ "StencilTestEnable" };
    Hook<&bluevk::vkCmdSetStencilOpEXT> mStencilOp{ "StencilOp" };
    Hook<&bluevk::vkCmdSetStencilCompareMask> mStencilCompareMask{ "StencilCompareMask" };
    Hook<&bluevk::vkCmdSetStencilWriteMask> mStencilWriteMask{ "StencilWriteMask" };
    Hook<&bluevk::vkCmdSetStencilReference> mStencilReference{ "StencilReference" };
};

struct Target {
    std::vector<TextureHandle> colors;
    RenderTargetHandle handle;
};

// The backend can't create valid render passes with two subpasses yet (see
// isFrameBufferFetchSupported()). While this is in scope, vkCmdNextSubpass() does nothing and the
// pipelines are created for the first subpass, so only the driver believes that there is a second
// one.
class FakeSecondSubpass {
public:
    explicit FakeSecondSubpass(VulkanDriver& driver) {
        Peer::setSubpassMask(driver, 1);
        sNextSubpass = std::exchange(bluevk::vkCmdNextSubpass, nextSubpass);
        sCreatePipelines = std::exchange(bluevk::vkCreateGraphicsPipelines, createPipelines);
    }

    ~FakeSecondSubpass() {
        bluevk::vkCmdNextSubpass = sNextSubpass;
        bluevk::vkCreateGraphicsPipelines = sCreatePipelines;
    }

    FakeSecondSubpass(FakeSecondSubpass const&) = delete;
    FakeSecondSubpass& operator=(FakeSecondSubpass const&) = delete;

private:
    static VKAPI_ATTR void VKAPI_CALL nextSubpass(VkCommandBuffer, VkSubpassContents) {}

    static VKAPI_ATTR VkResult VKAPI_CALL createPipelines(VkDevice device, VkPipelineCache cache,
            uint32_t count, VkGraphicsPipelineCreateInfo const* infos,
            VkAllocationCallbacks const* allocator, VkPipeline* pipelines) {
        std::vector<VkGraphicsPipelineCreateInfo> patched(infos, infos + count);
        for (auto& info : patched) {
            info.subpass = 0;
        }
        return sCreatePipelines(device, cache, count, patched.data(), allocator, pipelines);
    }

    static inline PFN_vkCmdNextSubpass sNextSubpass = nullptr;
    static inline PFN_vkCreateGraphicsPipelines sCreatePipelines = nullptr;
};

char const* const VERTEX_SHADER = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
    // In Vulkan, clip space is upside down, which would make the triangle a back face.
    gl_Position.y = -gl_Position.y;
})";

} // namespace

class VulkanPipelineStateTest : public BackendTest {
protected:
    explicit VulkanPipelineStateTest(bool dynamicState) : BackendTest(makeConfig(dynamicState)) {}

    void SetUp() override {
        SKIP_IF_NOT(Backend::VULKAN, "Tests the state recorded by the Vulkan pipeline cache");
    }

    VulkanDriver& getVulkanDriver() { return static_cast<VulkanDriver&>(getDriver()); }

    VulkanContext const& getContext() { return Peer::context(getVulkanDriver()); }

    // Returns UNUSED if there is no supported format.
    TextureFormat getDepthStencilFormat() {
        for (TextureFormat const format :
                { TextureFormat::DEPTH32F_STENCIL8, TextureFormat::DEPTH24_STENCIL8 }) {
            if (getDriverApi().isRenderTargetFormatSupported(format)) {
                return format;
            }
        }
        return TextureFormat::UNUSED;
    }

    // A target with several layers is rendered with multiview.
    Target createTarget(uint32_t colorCount,
            TextureFormat depthStencilFormat = TextureFormat::UNUSED, uint8_t layerCount = 1) {
        auto& api = getDriverApi();
        Target target;
        TargetBufferFlags flags = TargetBufferFlags::NONE;
        MRT mrt;
        for (uint32_t i = 0; i < colorCount; i++) {
            TextureHandle const color = addCleanup(api.createTexture(
                    layerCount > 1 ? SamplerType::SAMPLER_2D_ARRAY : SamplerType::SAMPLER_2D, 1,
                    TextureFormat::RGBA8, 1, TARGET_SIZE, TARGET_SIZE, layerCount,
                    TextureUsage::COLOR_ATTACHMENT TEXTURE_USAGE_READ_PIXELS));
            target.colors.push_back(color);
            mrt[i] = { color };
            flags |= getTargetBufferFlagsAt(i);
        }
        TargetBufferInfo depth;
        TargetBufferInfo stencil;
        if (depthStencilFormat != TextureFormat::UNUSED) {
            bool const hasStencil = isStencilFormat(depthStencilFormat);
            TextureHandle const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                    depthStencilFormat, 1, TARGET_SIZE, TARGET_SIZE, 1,
                    hasStencil ? TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT
                               : TextureUsage::DEPTH_ATTACHMENT));
            depth = { texture };
            flags |= TargetBufferFlags::DEPTH;
            if (hasStencil) {
                stencil = { texture };
                flags |= TargetBufferFlags::STENCIL;
            }
        }
        target.handle = addCleanup(api.createRenderTarget(flags, TARGET_SIZE, TARGET_SIZE, 1,
                layerCount, mrt, depth, stencil));
        return target;
    }

    PipelineState createPipelineState(char const* fragmentShader, TrianglePrimitive& triangle) {
        static constexpr float2 FULL_SCREEN[3] = {
            { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f }
        };
        triangle.updateVertices(FULL_SCREEN);

        Shader const shader(getDriverApi(), *mCleanup, ShaderConfig{
            .vertexShader = VERTEX_SHADER,
            .fragmentShader = fragmentShader,
        });
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    // Everything is cleared, with black as the color.
    void beginRenderPass(Target const& target) {
        RenderPassParams params = getClearColorDepthRenderPass({ 0, 0, 0, 1 });
        params.flags.clear = TargetBufferFlags::ALL;
        params.viewport = { 0, 0, TARGET_SIZE, TARGET_SIZE };
        getDriverApi().beginRenderPass(target.handle, params);
        // The scissor set by beginRenderPass() is undefined in a multiview render pass.
        getDriverApi().scissor(params.viewport);
    }

    void draw(PipelineState const& ps, TrianglePrimitive const& triangle) {
        auto& api = getDriverApi();
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        executeCommands();
    }

    void drawInNewPass(Target const& target, PipelineState const& ps,
            TrianglePrimitive const& triangle) {
        beginRenderPass(target);
        draw(ps, triangle);
        getDriverApi().endRenderPass();
    }

    // Returns the first and last pixels of the middle row of a color attachment. This submits the
    // command buffer.
    std::pair<Color, Color> readPixels(TextureHandle color) {
        auto& api = getDriverApi();
        RenderTargetHandle const target = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0, TARGET_SIZE, TARGET_SIZE, 1, 1, { { color } }, {}, {}));
        std::array<Color, TARGET_SIZE> row{};
        api.readPixels(target, 0, TARGET_SIZE / 2, TARGET_SIZE, 1,
                PixelBufferDescriptor(row.data(), sizeof(row), PixelDataFormat::RGBA,
                        PixelDataType::UBYTE));
        flushAndWait();
        return { row.front(), row.back() };
    }

    // Draws twice, each time in a new subpass or in a new render pass, and returns the calls made
    // for each draw.
    std::pair<Calls, Calls> drawTwice(uint8_t layerCount, bool useSubpasses) {
        TrianglePrimitive triangle(getDriverApi());
        PipelineState const ps = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)", triangle);
        Target const target = createTarget(1, TextureFormat::UNUSED, layerCount);
        executeCommands();

        StateRecorder recorder;
        beginRenderPass(target);
        draw(ps, triangle);
        // Binding the same state again in the same subpass doesn't do anything.
        Calls const first = recorder.take();
        draw(ps, triangle);
        EXPECT_EQ(recorder.take(), Calls{});

        if (useSubpasses) {
            FakeSecondSubpass const fake(getVulkanDriver());
            getDriverApi().nextSubpass();
            draw(ps, triangle);
        } else {
            getDriverApi().endRenderPass();
            beginRenderPass(target);
            draw(ps, triangle);
        }
        Calls const second = recorder.take();
        getDriverApi().endRenderPass();
        flushAndWait();
        return { first, second };
    }

private:
    static Platform::DriverConfig makeConfig(bool dynamicState) {
        static utils::FeatureFlagManager flags[2];
        flags[dynamicState].features.backend.vulkan.enable_pipeline_dynamic_state = dynamicState;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &flags[dynamicState];
        return config;
    }
};

class VulkanDynamicStateTest : public VulkanPipelineStateTest {
protected:
    VulkanDynamicStateTest() : VulkanPipelineStateTest(true) {}
};

class VulkanStaticStateTest : public VulkanPipelineStateTest {
protected:
    VulkanStaticStateTest() : VulkanPipelineStateTest(false) {}
};

TEST_F(VulkanDynamicStateTest, KeepsStateAcrossRenderPasses) {
    if (!getContext().isExtendedDynamicStateSupported()) {
        GTEST_SKIP() << "VK_EXT_extended_dynamic_state isn't supported";
    }

    TrianglePrimitive triangle(getDriverApi());
    PipelineState const ps = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)", triangle);
    PipelineState culled = ps;
    culled.rasterState.culling = CullingMode::FRONT;
    std::array<Target, 5> targets;
    for (Target& target : targets) {
        target = createTarget(1);
    }
    executeCommands();

    StateRecorder recorder;
    drawInNewPass(targets[0], ps, triangle);
    Calls const all = recorder.take();
    EXPECT_EQ(std::count(all.begin(), all.end(), "BindPipeline"), 1);
    EXPECT_GT(all.size(), 1u);

    drawInNewPass(targets[1], ps, triangle);
    EXPECT_EQ(recorder.take(), Calls{});

    // Only what changed is set.
    drawInNewPass(targets[2], culled, triangle);
    EXPECT_EQ(recorder.take(), Calls{ "CullMode 1" });
    drawInNewPass(targets[3], ps, triangle);
    EXPECT_EQ(recorder.take(), Calls{ "CullMode 0" });

    // The state doesn't carry over to another command buffer.
    flushAndWait();
    recorder.take();
    drawInNewPass(targets[4], ps, triangle);
    EXPECT_EQ(recorder.take(), all);

    for (size_t i = 0; i < targets.size(); i++) {
        EXPECT_EQ(readPixels(targets[i].colors[0]).first, i == 2 ? BLACK : GREEN) << "pass " << i;
    }
}

TEST_F(VulkanDynamicStateTest, SetsStateAgainWhenTheCommandBufferChanges) {
    TrianglePrimitive triangle(getDriverApi());
    PipelineState const ps = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)", triangle);
    Target const target = createTarget(1);
    executeCommands();

    StateRecorder recorder;
    drawInNewPass(target, ps, triangle);
    executeCommands();
    Calls const all = recorder.take();

    // There is one recording command buffer in the regular pool and one in the protected pool.
    // Protected memory is rarely supported, so use another regular pool in its place.
    VulkanDriver& driver = getVulkanDriver();
    auto pool = Peer::createSecondPool(driver);
    VulkanCommandBuffer* const first = &Peer::commands(driver).get();
    VulkanCommandBuffer* const second = &pool->getRecording();
    for (VulkanCommandBuffer* commands : { second, first }) {
        Peer::cache(driver).bindPipeline(commands);
        EXPECT_EQ(recorder.take(), all);
        Peer::cache(driver).bindPipeline(commands);
        EXPECT_EQ(recorder.take(), Calls{});
    }
}

TEST_F(VulkanDynamicStateTest, SetsVertexInputWhenAnythingDiffers) {
    if (!getContext().isVertexInputDynamicStateSupported()) {
        GTEST_SKIP() << "VK_EXT_vertex_input_dynamic_state isn't supported";
    }

    auto& api = getDriverApi();
    auto const createLayout = [&](std::array<uint8_t, 5> const& strides, ElementType type) {
        AttributeArray attributes;
        for (uint8_t i = 0; i < strides.size(); i++) {
            attributes[i] = {
                .offset = 0,
                .stride = strides[i],
                .buffer = i,
                .type = type,
            };
        }
        attributes[5].flags |= Attribute::FLAG_INTEGER_TARGET;
        return addCleanup(api.createVertexBufferInfo(strides.size(), strides.size(), attributes));
    };
    TrianglePrimitive triangle(api);
    PipelineState first = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)", triangle);
    first.vertexBufferInfo = createLayout({ 44, 28, 56, 16, 12 }, ElementType::FLOAT3);
    // The two layouts have the same 32-bit murmur3 hash, so comparing hashes isn't enough.
    PipelineState otherStrides = first;
    otherStrides.vertexBufferInfo = createLayout({ 84, 28, 84, 28, 12 }, ElementType::FLOAT3);
    PipelineState otherType = first;
    otherType.vertexBufferInfo = createLayout({ 44, 28, 56, 16, 12 }, ElementType::FLOAT2);
    Target const target = createTarget(1);
    executeCommands();

    StateRecorder recorder;
    for (PipelineState const& ps : { first, otherStrides, first, otherType }) {
        beginRenderPass(target);
        api.bindPipeline(ps);
        executeCommands();
        EXPECT_EQ(recorder.take("VertexInput").size(), 1u);
        api.bindPipeline(ps);
        executeCommands();
        EXPECT_EQ(recorder.take("VertexInput").size(), 0u);
        api.endRenderPass();
    }
}

TEST_F(VulkanDynamicStateTest, SetsColorWriteEnableForEveryColorTarget) {
    if (!getContext().isColorWriteEnableSupported()) {
        GTEST_SKIP() << "VK_EXT_color_write_enable isn't supported";
    }

    TrianglePrimitive triangle(getDriverApi());
    PipelineState const ps = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color0;
layout(location = 1) out vec4 color1;
void main() {
    color0 = vec4(0.0, 1.0, 0.0, 1.0);
    color1 = vec4(0.0, 0.0, 1.0, 1.0);
}
)", triangle);
    PipelineState noColorWrite = ps;
    noColorWrite.rasterState.colorWrite = false;
    Target const depthOnly = createTarget(0, TextureFormat::DEPTH16);
    std::array<Target, 7> targets;
    for (size_t i = 0; i < targets.size(); i++) {
        targets[i] = createTarget(i == 2 ? 2 : 1);
    }
    executeCommands();

    StateRecorder recorder;
    drawInNewPass(targets[0], ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable on" });

    // The pipeline of a depth-only pass invalidates the state, so it must be set again.
    drawInNewPass(depthOnly, ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{});
    drawInNewPass(targets[1], ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable on" });

    // It must be set for every target, so it depends on how many there are.
    drawInNewPass(targets[2], ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable on on" });

    drawInNewPass(targets[3], ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable on" });

    drawInNewPass(targets[4], noColorWrite, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable off" });
    drawInNewPass(depthOnly, noColorWrite, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{});
    drawInNewPass(targets[5], noColorWrite, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable off" });

    // A command buffer that starts with a depth-only pass.
    flushAndWait();
    recorder.take();
    drawInNewPass(depthOnly, ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{});
    drawInNewPass(targets[6], ps, triangle);
    EXPECT_EQ(recorder.take("ColorWriteEnable"), Calls{ "ColorWriteEnable on" });

    EXPECT_EQ(readPixels(targets[0].colors[0]).first, GREEN);
    EXPECT_EQ(readPixels(targets[1].colors[0]).first, GREEN);
    EXPECT_EQ(readPixels(targets[2].colors[0]).first, GREEN);
    EXPECT_EQ(readPixels(targets[2].colors[1]).first, BLUE);
    EXPECT_EQ(readPixels(targets[3].colors[0]).first, GREEN);
    EXPECT_EQ(readPixels(targets[4].colors[0]).first, BLACK);
    EXPECT_EQ(readPixels(targets[5].colors[0]).first, BLACK);
    EXPECT_EQ(readPixels(targets[6].colors[0]).first, GREEN);
}

TEST_F(VulkanDynamicStateTest, SetsStencilStateOnlyWhenNeeded) {
    if (!getContext().isExtendedDynamicStateSupported()) {
        GTEST_SKIP() << "VK_EXT_extended_dynamic_state isn't supported";
    }

    TextureFormat const depthStencilFormat = getDepthStencilFormat();
    if (depthStencilFormat == TextureFormat::UNUSED) {
        GTEST_SKIP() << "No depth-stencil format is supported";
    }

    auto& api = getDriverApi();
    TrianglePrimitive triangle(api);
    PipelineState const green = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)", triangle);
    PipelineState const blue = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 0.0, 1.0, 1.0); }
)", triangle);
    PipelineState const red = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(1.0, 0.0, 0.0, 1.0); }
)", triangle);

    // Sets the stencil to 1. The padding must not make the two faces look different.
    PipelineState write = green;
    write.stencilState.stencilWrite = true;
    write.stencilState.front.stencilOpDepthStencilPass = StencilOperation::REPLACE;
    write.stencilState.front.ref = 1;
    write.stencilState.back = write.stencilState.front;
    write.stencilState.back.padding0 = 1;
    write.stencilState.back.padding1 = 1;

    // The front faces are drawn where the stencil is 1, and the back faces where it isn't.
    PipelineState test = blue;
    test.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    test.stencilState.front.ref = 1;
    test.stencilState.back.stencilFunc = SamplerCompareFunc::NE;
    test.stencilState.back.ref = 1;
    PipelineState testBack = red;
    testBack.stencilState = test.stencilState;
    testBack.rasterState.inverseFrontFaces = true;

    // Enables the stencil test although it always passes and keeps the stencil.
    PipelineState writeOnly = green;
    writeOnly.stencilState.stencilWrite = true;

    Calls const writeCalls{
        "StencilCompareMask 3 255",
        "StencilOp 3 0 2 0 7",
        "StencilReference 3 1",
        "StencilWriteMask 3 255",
    };
    Calls const testCalls{
        "StencilCompareMask 1 255",
        "StencilCompareMask 2 255",
        "StencilOp 1 0 0 0 2",
        "StencilOp 2 0 0 0 5",
        "StencilReference 1 1",
        "StencilReference 2 1",
        "StencilWriteMask 1 0",
        "StencilWriteMask 2 0",
    };
    Calls const disable{ "StencilTestEnable 0" };
    Calls const enable{ "StencilTestEnable 1" };
    auto const both = [](Calls a, Calls const& b) {
        a.insert(a.end(), b.begin(), b.end());
        std::sort(a.begin(), a.end());
        return a;
    };

    Target const target = createTarget(1, depthStencilFormat);
    Target const otherTarget = createTarget(1, depthStencilFormat);
    executeCommands();

    StateRecorder recorder;
    beginRenderPass(target);
    draw(green, triangle);
    EXPECT_EQ(recorder.take("Stencil"), disable);

    api.scissor({ 0, 0, TARGET_SIZE / 2, TARGET_SIZE });
    draw(write, triangle);
    EXPECT_EQ(recorder.take("Stencil"), both(enable, writeCalls));

    // The operations are still set after a draw that doesn't use them.
    draw(green, triangle);
    EXPECT_EQ(recorder.take("Stencil"), disable);
    draw(write, triangle);
    EXPECT_EQ(recorder.take("Stencil"), enable);

    api.scissor({ 0, 0, TARGET_SIZE, TARGET_SIZE });
    draw(test, triangle);
    EXPECT_EQ(recorder.take("Stencil"), testCalls);
    draw(testBack, triangle);
    EXPECT_EQ(recorder.take("Stencil"), Calls{});
    api.endRenderPass();

    // They also carry over to the next render pass.
    beginRenderPass(otherTarget);
    draw(test, triangle);
    EXPECT_EQ(recorder.take("Stencil"), Calls{});
    draw(testBack, triangle);
    EXPECT_EQ(recorder.take("Stencil"), Calls{});
    api.endRenderPass();

    auto const [left, right] = readPixels(target.colors[0]);
    EXPECT_EQ(left, BLUE);
    EXPECT_EQ(right, RED);
    auto const [otherLeft, otherRight] = readPixels(otherTarget.colors[0]);
    EXPECT_EQ(otherLeft, RED);
    EXPECT_EQ(otherRight, RED);
    recorder.take();

    // A new command buffer has no operations, so they are needed as soon as the test is enabled,
    // even if they are the default ones.
    beginRenderPass(target);
    draw(green, triangle);
    EXPECT_EQ(recorder.take("Stencil"), disable);
    draw(writeOnly, triangle);
    EXPECT_EQ(recorder.take("Stencil"), both(enable, {
        "StencilCompareMask 3 255",
        "StencilOp 3 0 0 0 7",
        "StencilReference 3 0",
        "StencilWriteMask 3 255",
    }));
    api.endRenderPass();
    flushAndWait();
    recorder.take();

    // Same when the first draw enables the test.
    beginRenderPass(target);
    draw(write, triangle);
    EXPECT_EQ(recorder.take("Stencil"), both(enable, writeCalls));
    api.endRenderPass();
}

TEST_F(VulkanDynamicStateTest, SetsStencilStatePerFaceWhenAnythingDiffers) {
    if (!getContext().isExtendedDynamicStateSupported()) {
        GTEST_SKIP() << "VK_EXT_extended_dynamic_state isn't supported";
    }
    TextureFormat const depthStencilFormat = getDepthStencilFormat();
    if (depthStencilFormat == TextureFormat::UNUSED) {
        GTEST_SKIP() << "No depth-stencil format is supported";
    }

    TrianglePrimitive triangle(getDriverApi());
    PipelineState ps = createPipelineState(R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)", triangle);
    ps.stencilState.stencilWrite = true;
    Target const target = createTarget(1, depthStencilFormat);
    executeCommands();

    StateRecorder recorder;
    beginRenderPass(target);
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 5u); // including StencilTestEnable

    using Operations = StencilState::StencilOperations;
    void (*const changes[])(Operations&) = {
        [](Operations& back) { back.stencilFunc = SamplerCompareFunc::E; },
        [](Operations& back) { back.stencilOpStencilFail = StencilOperation::ZERO; },
        [](Operations& back) { back.stencilOpDepthFail = StencilOperation::ZERO; },
        [](Operations& back) { back.stencilOpDepthStencilPass = StencilOperation::ZERO; },
        [](Operations& back) { back.ref = 1; },
        [](Operations& back) { back.readMask = 1; },
        [](Operations& back) { back.writeMask = 1; },
    };
    for (size_t i = 0; i < std::size(changes); i++) {
        PipelineState changed = ps;
        changes[i](changed.stencilState.back);
        draw(changed, triangle);
        EXPECT_EQ(recorder.take("Stencil").size(), 8u) << "change " << i;
        draw(ps, triangle);
        EXPECT_EQ(recorder.take("Stencil").size(), 4u) << "change " << i;
    }

    // The padding is ignored, but stencilWrite isn't.
    ps.stencilState.front.padding0 = 1;
    ps.stencilState.back.padding1 = 1;
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 0u);
    ps.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 8u);
    ps.stencilState.stencilWrite = false;
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 8u);
    getDriverApi().endRenderPass();
}

TEST_F(VulkanDynamicStateTest, KeepsStateInTheNextSubpass) {
    VulkanContext const& context = getContext();
    if (!context.isVertexInputDynamicStateSupported() &&
            !context.isExtendedDynamicStateSupported() &&
            !context.isExtendedDynamicState2Supported() && !context.isColorWriteEnableSupported()) {
        GTEST_SKIP() << "No dynamic state is supported";
    }
    auto const [first, second] = drawTwice(1, true);
    // The subpass is part of the pipeline.
    EXPECT_EQ(second, Calls{ "BindPipeline" });
    EXPECT_NE(second, first);
}

// With multiview, all the state is undefined at the start of every subpass.
TEST_F(VulkanDynamicStateTest, SetsStateAgainInEveryMultiviewSubpass) {
    if (!getContext().isMultiviewEnabled()) {
        GTEST_SKIP() << "Multiview isn't supported";
    }
    for (bool const useSubpasses : { false, true }) {
        auto const [first, second] = drawTwice(2, useSubpasses);
        EXPECT_EQ(std::count(first.begin(), first.end(), "BindPipeline"), 1);
        EXPECT_EQ(second, first) << "useSubpasses=" << useSubpasses;
    }
}

TEST_F(VulkanStaticStateTest, BindsPipelineAgainInEveryMultiviewSubpass) {
    if (!getContext().isMultiviewEnabled()) {
        GTEST_SKIP() << "Multiview isn't supported";
    }
    for (bool const useSubpasses : { false, true }) {
        auto const [first, second] = drawTwice(2, useSubpasses);
        EXPECT_EQ(first, Calls{ "BindPipeline" });
        EXPECT_EQ(second, first) << "useSubpasses=" << useSubpasses;
    }
}

TEST_F(VulkanStaticStateTest, KeepsPipelineAcrossRenderPasses) {
    auto const [first, second] = drawTwice(1, false);
    EXPECT_EQ(first, Calls{ "BindPipeline" });
    EXPECT_EQ(second, Calls{});
}

} // namespace test
