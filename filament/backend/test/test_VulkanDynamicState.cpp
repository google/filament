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
#include "vulkan/utils/DynamicStateWorkarounds.h"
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

#include <utils/Condition.h>
#include <utils/Mutex.h>

#include <math/vec2.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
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

    static void setLosesDynamicStateOnPipelineBind(VulkanDriver& driver, bool losesState) {
        driver.mPipelineCache.mLosesDynamicStateOnPipelineBind = losesState;
    }

    static bool hasCompilerThread(VulkanDriver const& driver) {
        return driver.mPipelineCache.mCompilerThreadPoolInitialized;
    }

    // Waits for the pipeline that is being created, if any, and drops the next ones.
    static void terminateCompilerThread(VulkanDriver& driver) {
        driver.mPipelineCache.mCompilerThreadPool.terminate();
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

// Records what matters about the pipelines created while in scope, which can be by another thread.
class PipelineRecorder {
public:
    struct Pipeline {
        bool usesRenderPass;
        std::vector<VkDynamicState> dynamicStates; // sorted
        VkPipelineRasterizationStateCreateInfo raster;
        VkPipelineDepthStencilStateCreateInfo depthStencil;
    };

    explicit PipelineRecorder(VulkanDriver& driver) : mDriver(driver) {
        sPipelines.clear();
        sOriginal = std::exchange(bluevk::vkCreateGraphicsPipelines, record);
    }

    ~PipelineRecorder() {
        // The compiler thread may still be creating a pipeline if the test failed.
        Peer::terminateCompilerThread(mDriver);
        bluevk::vkCreateGraphicsPipelines = sOriginal;
    }

    PipelineRecorder(PipelineRecorder const&) = delete;
    PipelineRecorder& operator=(PipelineRecorder const&) = delete;

    // Waits until there are at least `count` pipelines and returns them. All are forgotten.
    std::vector<Pipeline> take(size_t count = 0) {
        std::unique_lock<utils::Mutex> lock(sLock);
        sCreated.wait_for(lock, std::chrono::seconds(10),
                [&] { return sPipelines.size() >= count; });
        return std::exchange(sPipelines, {});
    }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL record(VkDevice device, VkPipelineCache cache,
            uint32_t count, VkGraphicsPipelineCreateInfo const* infos,
            VkAllocationCallbacks const* allocator, VkPipeline* pipelines) {
        VkResult const result =
                sOriginal(device, cache, count, infos, allocator, pipelines);
        std::lock_guard<utils::Mutex> const lock(sLock);
        for (uint32_t i = 0; i < count; i++) {
            VkPipelineDynamicStateCreateInfo const& dynamicState = *infos[i].pDynamicState;
            std::vector<VkDynamicState> states(dynamicState.pDynamicStates,
                    dynamicState.pDynamicStates + dynamicState.dynamicStateCount);
            std::sort(states.begin(), states.end());
            sPipelines.push_back({ infos[i].renderPass != VK_NULL_HANDLE,
                std::move(states), *infos[i].pRasterizationState, *infos[i].pDepthStencilState });
        }
        sCreated.notify_all();
        return result;
    }

    VulkanDriver& mDriver;

    static inline utils::Mutex sLock;
    static inline utils::Condition sCreated;
    static inline std::vector<Pipeline> sPipelines;
    static inline PFN_vkCreateGraphicsPipelines sOriginal = nullptr;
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

char const* const GREEN_SHADER = R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(0.0, 1.0, 0.0, 1.0); }
)";

char const* const RED_SHADER = R"(#version 450 core
layout(location = 0) out vec4 color;
void main() { color = vec4(1.0, 0.0, 0.0, 1.0); }
)";

} // namespace

class VulkanPipelineStateTest : public BackendTest {
protected:
    explicit VulkanPipelineStateTest(bool dynamicState, bool prewarming = false)
            : BackendTest(makeConfig(dynamicState, prewarming)) {}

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

    PipelineState createPipelineState(char const* fragmentShader, TrianglePrimitive& triangle,
            char const* vertexShader = VERTEX_SHADER) {
        static constexpr float2 FULL_SCREEN[3] = {
            { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f }
        };
        triangle.updateVertices(FULL_SCREEN);

        Shader const shader(getDriverApi(), *mCleanup, ShaderConfig{
            .vertexShader = vertexShader,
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

    // Same as draw(), but only to one column of pixels.
    void drawColumn(uint32_t column, PipelineState const& ps, TrianglePrimitive const& triangle) {
        getDriverApi().scissor({ int32_t(column), 0, 1, TARGET_SIZE });
        draw(ps, triangle);
    }

    // Returns the middle row of a color attachment. This submits the command buffer.
    std::array<Color, TARGET_SIZE> readRow(TextureHandle color) {
        auto& api = getDriverApi();
        RenderTargetHandle const target = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR0, TARGET_SIZE, TARGET_SIZE, 1, 1, { { color } }, {}, {}));
        std::array<Color, TARGET_SIZE> row{};
        api.readPixels(target, 0, TARGET_SIZE / 2, TARGET_SIZE, 1,
                PixelBufferDescriptor(row.data(), sizeof(row), PixelDataFormat::RGBA,
                        PixelDataType::UBYTE));
        flushAndWait();
        return row;
    }

    // Returns the first and last pixels of readRow().
    std::pair<Color, Color> readPixels(TextureHandle color) {
        auto const row = readRow(color);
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

    // Returns the calls expected for state that was already set when another pipeline was bound.
    Calls afterPipelineBind(Calls const& calls) {
        return getContext().losesDynamicStateOnPipelineBind() ? calls : Calls{};
    }

    // Draws with several depth biases, which must not need more than the given number of pipelines.
    void drawDepthBiases(size_t pipelineCount) {
        // The depth goes from 0.25 to 0.5 from left to right, so the slope is 1/32 per pixel.
        constexpr char const* SLOPED_VERTEX_SHADER = R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.x, -mesh_position.y, 0.375 + 0.125 * mesh_position.x, 1.0);
})";
        auto& api = getDriverApi();
        TrianglePrimitive triangle(api);
        PipelineState red = createPipelineState(RED_SHADER, triangle, SLOPED_VERTEX_SHADER);
        red.rasterState.depthWrite = true;
        // Only visible when the depth bias brings it closer.
        PipelineState green = createPipelineState(GREEN_SHADER, triangle, SLOPED_VERTEX_SHADER);
        green.rasterState.depthFunc = SamplerCompareFunc::L;
        auto const withBias = [&green](float constant, float slope) {
            PipelineState ps = green;
            ps.polygonOffset = { .slope = slope, .constant = constant };
            return ps;
        };
        Target const target = createTarget(1, TextureFormat::DEPTH16);
        Target const otherTarget = createTarget(1, TextureFormat::DEPTH16);
        executeCommands();

        StateRecorder recorder;
        PipelineRecorder pipelines(getVulkanDriver());
        // The space is to ignore DepthBiasEnable.
        std::string const prefix = "DepthBias ";
        beginRenderPass(target);
        draw(red, triangle);
        // The values aren't needed when the depth bias is disabled.
        EXPECT_EQ(recorder.take(prefix), Calls{});
        drawColumn(0, withBias(-16, 0), triangle);
        Calls const closer{ "DepthBias -16.000000 0.000000 0.000000" };
        EXPECT_EQ(recorder.take(prefix), closer);
        drawColumn(1, withBias(-16, 0), triangle);
        EXPECT_EQ(recorder.take(prefix), Calls{});
        EXPECT_EQ(pipelines.take().size(), 2u);

        drawColumn(2, withBias(16, 0), triangle);
        EXPECT_EQ(recorder.take(prefix), Calls{ "DepthBias 16.000000 0.000000 0.000000" });
        drawColumn(3, withBias(0, -1), triangle);
        EXPECT_EQ(recorder.take(prefix), Calls{ "DepthBias 0.000000 0.000000 -1.000000" });
        drawColumn(4, withBias(0, 1), triangle);
        EXPECT_EQ(recorder.take(prefix), Calls{ "DepthBias 0.000000 0.000000 1.000000" });
        drawColumn(5, withBias(-16, 0), triangle);
        EXPECT_EQ(recorder.take(prefix), closer);
        EXPECT_EQ(pipelines.take().size(), 0u);

        // Disabling the depth bias must not use the previous values, but it doesn't change them.
        drawColumn(6, green, triangle);
        drawColumn(7, withBias(-16, 0), triangle);
        EXPECT_EQ(recorder.take(prefix), afterPipelineBind(closer));
        EXPECT_EQ(pipelines.take().size(), pipelineCount - 2);
        api.endRenderPass();

        // They also carry over to the next render pass, but not to the next command buffer.
        beginRenderPass(otherTarget);
        draw(red, triangle);
        draw(withBias(-16, 0), triangle);
        api.endRenderPass();
        EXPECT_EQ(recorder.take(prefix), afterPipelineBind(closer));
        EXPECT_EQ(readRow(target.colors[0]),
                (std::array{ GREEN, GREEN, RED, GREEN, RED, GREEN, RED, GREEN }));
        recorder.take();

        beginRenderPass(target);
        draw(red, triangle);
        EXPECT_EQ(recorder.take(prefix), Calls{});
        draw(withBias(-16, 0), triangle);
        EXPECT_EQ(recorder.take(prefix), closer);
        api.endRenderPass();
        flushAndWait();
        recorder.take();

        // Same when the first draw uses it.
        beginRenderPass(target);
        draw(withBias(-16, 0), triangle);
        EXPECT_EQ(recorder.take(prefix), closer);
        api.endRenderPass();
        EXPECT_EQ(pipelines.take().size(), 0u);
    }

    // Draws with several stencil masks and references, which must not need more pipelines.
    void drawStencilMasksAndReferences(TextureFormat depthStencilFormat) {
        auto& api = getDriverApi();
        TrianglePrimitive triangle(api);
        PipelineState const red = createPipelineState(RED_SHADER, triangle);
        PipelineState const green = createPipelineState(GREEN_SHADER, triangle);
        auto const write = [&red](uint8_t ref, uint8_t mask) {
            PipelineState ps = red;
            ps.stencilState.stencilWrite = true;
            ps.stencilState.front.stencilOpDepthStencilPass = StencilOperation::REPLACE;
            ps.stencilState.front.ref = ref;
            ps.stencilState.front.writeMask = mask;
            ps.stencilState.back = ps.stencilState.front;
            return ps;
        };
        auto const test = [&green](uint8_t ref, uint8_t mask) {
            PipelineState ps = green;
            ps.stencilState.front.stencilFunc = SamplerCompareFunc::E;
            ps.stencilState.front.ref = ref;
            ps.stencilState.front.readMask = mask;
            ps.stencilState.back = ps.stencilState.front;
            return ps;
        };
        auto const calls = [](std::string const& readMask, std::string const& ref,
                                   std::string const& writeMask) {
            return Calls{
                "StencilCompareMask 3 " + readMask,
                "StencilReference 3 " + ref,
                "StencilWriteMask 3 " + writeMask,
            };
        };
        std::array<Target, 4> targets;
        for (Target& target : targets) {
            target = createTarget(1, depthStencilFormat);
        }
        executeCommands();

        StateRecorder recorder;
        PipelineRecorder pipelines(getVulkanDriver());
        // Ignores the state that comes from VK_EXT_extended_dynamic_state.
        auto const takeStencil = [&recorder] {
            Calls result = recorder.take("Stencil");
            result.erase(std::remove_if(result.begin(), result.end(), [](auto const& call) {
                return call.find("StencilOp") == 0 || call.find("StencilTestEnable") == 0;
            }), result.end());
            return result;
        };
        auto const drawTarget = [&](Target const& target, uint8_t ref, uint8_t readMask) {
            beginRenderPass(target);
            // Sets the stencil to 1, 3, 1, 2, 2 and 0.
            drawColumn(0, write(1, 0xff), triangle);
            drawColumn(1, write(3, 0xff), triangle);
            drawColumn(2, write(3, 0x01), triangle);
            drawColumn(3, write(2, 0xff), triangle);
            drawColumn(4, write(3, 0x02), triangle);
            drawColumn(5, write(3, 0x00), triangle);
            api.scissor({ 0, 0, TARGET_SIZE, TARGET_SIZE });
            draw(test(ref, readMask), triangle);
            api.endRenderPass();
        };

        // None of it is needed when the stencil test is disabled.
        beginRenderPass(targets[3]);
        draw(red, triangle);
        api.endRenderPass();
        EXPECT_EQ(takeStencil(), Calls{});
        EXPECT_EQ(pipelines.take().size(), 1u);

        beginRenderPass(targets[3]);
        draw(write(1, 0xff), triangle);
        EXPECT_EQ(takeStencil(), calls("255", "1", "255"));
        draw(test(1, 0xff), triangle);
        EXPECT_EQ(takeStencil(), calls("255", "1", "0"));
        pipelines.take();
        draw(write(7, 0x0f), triangle);
        EXPECT_EQ(takeStencil(), calls("255", "7", "15"));
        draw(test(3, 0x03), triangle);
        EXPECT_EQ(takeStencil(), calls("3", "3", "0"));
        draw(red, triangle);
        EXPECT_EQ(takeStencil(), Calls{});
        draw(test(3, 0x03), triangle);
        EXPECT_EQ(takeStencil(), afterPipelineBind(calls("3", "3", "0")));

        // The faces are set separately when they differ.
        PipelineState twoSided = test(3, 0x03);
        twoSided.stencilState.back.ref = 2;
        draw(twoSided, triangle);
        EXPECT_EQ(takeStencil(), (Calls{
            "StencilCompareMask 1 3",
            "StencilCompareMask 2 3",
            "StencilReference 1 3",
            "StencilReference 2 2",
            "StencilWriteMask 1 0",
            "StencilWriteMask 2 0",
        }));
        api.endRenderPass();

        drawTarget(targets[0], 1, 0xff);
        drawTarget(targets[1], 1, 0x01);
        drawTarget(targets[2], 2, 0x02);
        EXPECT_EQ(pipelines.take().size(), 0u);

        EXPECT_EQ(readRow(targets[0].colors[0]),
                (std::array{ GREEN, RED, GREEN, RED, RED, RED, BLACK, BLACK }));
        recorder.take();

        // The state doesn't carry over to another command buffer.
        beginRenderPass(targets[3]);
        draw(red, triangle);
        EXPECT_EQ(takeStencil(), Calls{});
        draw(write(1, 0xff), triangle);
        EXPECT_EQ(takeStencil(), calls("255", "1", "255"));
        api.endRenderPass();
        flushAndWait();
        recorder.take();

        // Same when the first draw enables the test, even with the default masks and reference.
        beginRenderPass(targets[3]);
        draw(test(0, 0xff), triangle);
        EXPECT_EQ(takeStencil(), calls("255", "0", "0"));
        api.endRenderPass();
        EXPECT_EQ(pipelines.take().size(), 0u);

        EXPECT_EQ(readRow(targets[1].colors[0]),
                (std::array{ GREEN, GREEN, GREEN, RED, RED, RED, BLACK, BLACK }));
        EXPECT_EQ(readRow(targets[2].colors[0]),
                (std::array{ RED, GREEN, RED, GREEN, GREEN, RED, BLACK, BLACK }));
    }

private:
    static Platform::DriverConfig makeConfig(bool dynamicState, bool prewarming) {
        static utils::FeatureFlagManager flags[2][2];
        utils::FeatureFlagManager& manager = flags[dynamicState][prewarming];
        manager.features.backend.vulkan.enable_pipeline_dynamic_state = dynamicState;
        manager.features.backend.vulkan.enable_pipeline_cache_prewarming = prewarming;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &manager;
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

class VulkanPrewarmedDynamicStateTest : public VulkanPipelineStateTest {
protected:
    VulkanPrewarmedDynamicStateTest() : VulkanPipelineStateTest(true, true) {}
};

class VulkanPrewarmedStaticStateTest : public VulkanPipelineStateTest {
protected:
    VulkanPrewarmedStaticStateTest() : VulkanPipelineStateTest(false, true) {}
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
        "StencilCompareMask 3 255",
        "StencilOp 1 0 0 0 2",
        "StencilOp 2 0 0 0 5",
        "StencilReference 3 1",
        "StencilWriteMask 3 0",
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

    // The operations are set by one call per face, and the masks and the reference by three.
    using Operations = StencilState::StencilOperations;
    struct {
        void (*apply)(Operations&);
        size_t callCount;
    } const changes[] = {
        { [](Operations& back) { back.stencilFunc = SamplerCompareFunc::E; }, 1 },
        { [](Operations& back) { back.stencilOpStencilFail = StencilOperation::ZERO; }, 1 },
        { [](Operations& back) { back.stencilOpDepthFail = StencilOperation::ZERO; }, 1 },
        { [](Operations& back) { back.stencilOpDepthStencilPass = StencilOperation::ZERO; }, 1 },
        { [](Operations& back) { back.ref = 1; }, 3 },
        { [](Operations& back) { back.readMask = 1; }, 3 },
        { [](Operations& back) { back.writeMask = 1; }, 3 },
    };
    for (size_t i = 0; i < std::size(changes); i++) {
        PipelineState changed = ps;
        changes[i].apply(changed.stencilState.back);
        draw(changed, triangle);
        EXPECT_EQ(recorder.take("Stencil").size(), 2 * changes[i].callCount) << "change " << i;
        draw(ps, triangle);
        EXPECT_EQ(recorder.take("Stencil").size(), changes[i].callCount) << "change " << i;
    }

    // The padding is ignored, but stencilWrite isn't.
    ps.stencilState.front.padding0 = 1;
    ps.stencilState.back.padding1 = 1;
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 0u);
    ps.stencilState.front.stencilFunc = SamplerCompareFunc::E;
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 2u);
    ps.stencilState.stencilWrite = false;
    draw(ps, triangle);
    EXPECT_EQ(recorder.take("Stencil").size(), 3u);
    getDriverApi().endRenderPass();
}

TEST_F(VulkanDynamicStateTest, KeepsStateInTheNextSubpass) {
    VulkanContext const& context = getContext();
    if (!context.isVertexInputDynamicStateSupported() &&
            !context.isExtendedDynamicStateSupported() &&
            !context.isExtendedDynamicState2Supported() && !context.isColorWriteEnableSupported()) {
        GTEST_SKIP() << "No dynamic state is supported";
    }
    if (context.losesDynamicStateOnPipelineBind()) {
        GTEST_SKIP() << "The driver doesn't keep the state";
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

TEST_F(VulkanDynamicStateTest, ChangesDepthBiasWithoutNewPipelines) {
    // Without VK_EXT_extended_dynamic_state2, disabling the depth bias needs another pipeline.
    drawDepthBiases(getContext().isExtendedDynamicState2Supported() ? 2 : 3);
}

TEST_F(VulkanStaticStateTest, ChangesDepthBiasWithoutNewPipelines) {
    drawDepthBiases(3);
}

TEST_F(VulkanDynamicStateTest, ChangesStencilMasksAndReferencesWithoutNewPipelines) {
    TextureFormat const depthStencilFormat = getDepthStencilFormat();
    if (depthStencilFormat == TextureFormat::UNUSED) {
        GTEST_SKIP() << "No depth-stencil format is supported";
    }
    drawStencilMasksAndReferences(depthStencilFormat);
}

TEST_F(VulkanStaticStateTest, ChangesStencilMasksAndReferencesWithoutNewPipelines) {
    TextureFormat const depthStencilFormat = getDepthStencilFormat();
    if (depthStencilFormat == TextureFormat::UNUSED) {
        GTEST_SKIP() << "No depth-stencil format is supported";
    }
    drawStencilMasksAndReferences(depthStencilFormat);
}

// Everything that comes from an extension is part of the pipeline.
TEST_F(VulkanStaticStateTest, OnlySetsCoreState) {
    TextureFormat const depthStencilFormat = getDepthStencilFormat();
    if (depthStencilFormat == TextureFormat::UNUSED) {
        GTEST_SKIP() << "No depth-stencil format is supported";
    }

    TrianglePrimitive triangle(getDriverApi());
    PipelineState ps = createPipelineState(GREEN_SHADER, triangle);
    ps.polygonOffset.constant = 1;
    ps.stencilState.stencilWrite = true;
    Target const target = createTarget(1, depthStencilFormat);
    executeCommands();

    StateRecorder recorder;
    PipelineRecorder pipelines(getVulkanDriver());
    drawInNewPass(target, ps, triangle);
    EXPECT_EQ(recorder.take(), (Calls{
        "BindPipeline",
        "DepthBias 1.000000 0.000000 0.000000",
        "StencilCompareMask 3 255",
        "StencilReference 3 0",
        "StencilWriteMask 3 255",
    }));
    auto const created = pipelines.take();
    ASSERT_EQ(created.size(), 1u);
    EXPECT_EQ(created[0].dynamicStates, (std::vector<VkDynamicState>{
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    }));
}

TEST_F(VulkanStaticStateTest, SetsStateAgainAfterPipelineBindIfTheDriverLosesIt) {
    TextureFormat const depthStencilFormat = getDepthStencilFormat();
    if (depthStencilFormat == TextureFormat::UNUSED) {
        GTEST_SKIP() << "No depth-stencil format is supported";
    }

    TrianglePrimitive triangle(getDriverApi());
    PipelineState green = createPipelineState(GREEN_SHADER, triangle);
    green.polygonOffset.constant = 1;
    green.stencilState.stencilWrite = true;
    PipelineState red = green;
    red.program = createPipelineState(RED_SHADER, triangle).program;
    Target const target = createTarget(1, depthStencilFormat);
    executeCommands();
    Peer::setLosesDynamicStateOnPipelineBind(getVulkanDriver(), false);

    StateRecorder recorder;
    beginRenderPass(target);
    draw(green, triangle);
    Calls const all = recorder.take();
    EXPECT_EQ(all.size(), 5u);
    draw(red, triangle);
    EXPECT_EQ(recorder.take(), Calls{ "BindPipeline" });

    Peer::setLosesDynamicStateOnPipelineBind(getVulkanDriver(), true);
    draw(green, triangle);
    EXPECT_EQ(recorder.take(), all);
    draw(red, triangle);
    EXPECT_EQ(recorder.take(), all);
    draw(red, triangle);
    EXPECT_EQ(recorder.take(), Calls{});
    getDriverApi().endRenderPass();
}

TEST_F(VulkanDynamicStateTest, DrawsWithoutAttributesAndWithIntegers) {
    if (!getContext().isVertexInputDynamicStateSupported()) {
        GTEST_SKIP() << "VK_EXT_vertex_input_dynamic_state isn't supported";
    }

    auto& api = getDriverApi();
    TrianglePrimitive triangle(api);
    PipelineState noAttributes = createPipelineState(GREEN_SHADER, triangle, R"(#version 450 core
void main() {
    vec2 position = vec2(gl_VertexIndex == 1 ? 3.0 : -1.0, gl_VertexIndex == 2 ? 3.0 : -1.0);
    gl_Position = vec4(position, 0.0, 1.0);
})");
    noAttributes.vertexBufferInfo = addCleanup(api.createVertexBufferInfo(0, 0, {}));

    // Reads the same position as both floats and integers.
    PipelineState integers = createPipelineState(R"(#version 450 core
layout(location = 0) flat in uvec2 bits;
layout(location = 0) out vec4 color;
void main() {
    // This is a float with a value of -1, as seen by the provoking vertex.
    color = bits == uvec2(0xbf800000u) ? vec4(0.0, 0.0, 1.0, 1.0) : vec4(1.0, 0.0, 0.0, 1.0);
})", triangle, R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(location = 1) in uvec4 mesh_bits;
layout(location = 0) flat out uvec2 bits;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
    bits = uvec2(mesh_bits.x | mesh_bits.y << 16, mesh_bits.z | mesh_bits.w << 16);
})");
    AttributeArray attributes;
    attributes[0] = { .stride = sizeof(float2), .buffer = 0, .type = ElementType::FLOAT2 };
    attributes[1] = { .stride = sizeof(float2), .buffer = 0, .type = ElementType::USHORT4,
        .flags = Attribute::FLAG_INTEGER_TARGET };
    integers.vertexBufferInfo = addCleanup(api.createVertexBufferInfo(1, 2, attributes));
    static constexpr float2 VERTICES[3] = { { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
    BufferObjectHandle const buffer = addCleanup(api.createBufferObject(sizeof(VERTICES),
            BufferObjectBinding::VERTEX, BufferUsage::STATIC));
    api.updateBufferObject(buffer, BufferDescriptor(VERTICES, sizeof(VERTICES)), 0);
    VertexBufferHandle const vertexBuffer =
            addCleanup(api.createVertexBuffer(3, integers.vertexBufferInfo));
    api.setVertexBufferObject(vertexBuffer, 0, buffer);
    IndexBufferHandle const indexBuffer = addCleanup(
            api.createIndexBuffer(ElementType::USHORT, 3, BufferUsage::STATIC));
    static constexpr uint16_t INDICES[3] = { 0, 1, 2 };
    api.updateIndexBuffer(indexBuffer, BufferDescriptor(INDICES, sizeof(INDICES)), 0);
    RenderPrimitiveHandle const primitive = addCleanup(
            api.createRenderPrimitive(vertexBuffer, indexBuffer, PrimitiveType::TRIANGLES));

    Target const target = createTarget(1);
    executeCommands();

    StateRecorder recorder;
    beginRenderPass(target);
    drawColumn(0, noAttributes, triangle);
    EXPECT_EQ(recorder.take("VertexInput"), Calls{ "VertexInput 0 0" });

    api.scissor({ 1, 0, 1, TARGET_SIZE });
    api.bindPipeline(integers);
    api.bindRenderPrimitive(primitive);
    api.draw2(0, 3, 1);
    executeCommands();
    EXPECT_EQ(recorder.take("VertexInput").size(), 1u);

    drawColumn(2, noAttributes, triangle);
    EXPECT_EQ(recorder.take("VertexInput"), Calls{ "VertexInput 0 0" });
    api.endRenderPass();

    EXPECT_EQ(readRow(target.colors[0]),
            (std::array{ GREEN, BLUE, GREEN, BLACK, BLACK, BLACK, BLACK, BLACK }));
}

// Drivers can only reuse what they compiled for the prewarmed pipeline if the pipeline used to draw
// has the same dynamic state.
TEST_F(VulkanPrewarmedDynamicStateTest, HasSameDynamicStateAsDraws) {
    if (!getContext().shouldUsePipelineCachePrewarming()) {
        GTEST_SKIP() << "Prewarming the pipeline cache isn't supported";
    }

    PipelineRecorder pipelines(getVulkanDriver());
    TrianglePrimitive triangle(getDriverApi());
    PipelineState ps = createPipelineState(GREEN_SHADER, triangle);
    ps.polygonOffset = { .slope = 1, .constant = 2 };
    ps.stencilState.front.ref = 1;
    ps.stencilState.back.readMask = 2;
    Target const target = createTarget(1);
    executeCommands();
    auto const prewarmed = pipelines.take(1);
    ASSERT_EQ(prewarmed.size(), 1u);
    EXPECT_FALSE(prewarmed[0].usesRenderPass);

    drawInNewPass(target, ps, triangle);
    auto const drawn = pipelines.take(1);
    ASSERT_EQ(drawn.size(), 1u);
    EXPECT_TRUE(drawn[0].usesRenderPass);

    EXPECT_EQ(prewarmed[0].dynamicStates, drawn[0].dynamicStates);
    for (auto const& pipeline : { prewarmed[0], drawn[0] }) {
        EXPECT_EQ(pipeline.raster.depthBiasConstantFactor, 0.0f);
        EXPECT_EQ(pipeline.raster.depthBiasSlopeFactor, 0.0f);
        for (VkStencilOpState const& face :
                { pipeline.depthStencil.front, pipeline.depthStencil.back }) {
            EXPECT_EQ(face.compareMask, 0u);
            EXPECT_EQ(face.writeMask, 0u);
            EXPECT_EQ(face.reference, 0u);
        }
    }
}

// Without the dynamic state, the types of the attributes would have to match the shader, but they
// aren't known yet.
TEST_F(VulkanPrewarmedStaticStateTest, DoesNotGuessVertexInput) {
    EXPECT_FALSE(getContext().shouldUsePipelineCachePrewarming());

    PipelineRecorder pipelines(getVulkanDriver());
    TrianglePrimitive triangle(getDriverApi());
    createPipelineState(GREEN_SHADER, triangle, R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(location = 1) in uvec4 mesh_bone_indices;
void main() { gl_Position = mesh_position + vec4(mesh_bone_indices); }
)");
    flushAndWait();
    EXPECT_FALSE(Peer::hasCompilerThread(getVulkanDriver()));
    EXPECT_EQ(pipelines.take().size(), 0u);
}

namespace {

constexpr uint32_t ARM = 0x13B5;
constexpr uint32_t QUALCOMM = 0x5143;
constexpr uint32_t POWERVR = 0x1010;
constexpr uint32_t SAMSUNG = 0x144D;

// Pretends that the device uses another driver.
class OtherDriverPlatform : public VulkanPlatform {
public:
    OtherDriverPlatform(uint32_t vendorID, VkDriverId driverID, uint32_t driverVersion) noexcept {
        sVendorID = vendorID;
        sDriverID = driverID;
        sDriverVersion = driverVersion;
    }

    ~OtherDriverPlatform() noexcept override {
        if (sGetProperties) {
            bluevk::vkGetPhysicalDeviceProperties2 = std::exchange(sGetProperties, nullptr);
        }
    }

    // The features that the device was created with.
    bool vertexInput = false;
    bool extendedState = false;
    bool extendedState2 = false;
    bool colorWriteEnable = false;

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

    VkPhysicalDevice selectVkPhysicalDevice(VkInstance instance) noexcept override {
        sGetProperties = std::exchange(bluevk::vkGetPhysicalDeviceProperties2, getProperties);
        return VulkanPlatform::selectVkPhysicalDevice(instance);
    }

    VkDevice createVkDevice(VkDeviceCreateInfo const& createInfo) noexcept override {
        // An extension must only be enabled if its feature is.
        auto const isEnabled = [&createInfo](char const* name) {
            return std::any_of(createInfo.ppEnabledExtensionNames,
                    createInfo.ppEnabledExtensionNames + createInfo.enabledExtensionCount,
                    [name](char const* enabled) { return !strcmp(enabled, name); });
        };
        for (auto const* next = static_cast<VkBaseInStructure const*>(createInfo.pNext); next;
                next = next->pNext) {
            void const* const features = next;
            switch (next->sType) {
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT:
                    vertexInput =
                            static_cast<VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT const*>(
                                    features)->vertexInputDynamicState;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT:
                    extendedState =
                            static_cast<VkPhysicalDeviceExtendedDynamicStateFeaturesEXT const*>(
                                    features)->extendedDynamicState;
                    break;
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT: {
                    auto const* const state2 =
                            static_cast<VkPhysicalDeviceExtendedDynamicState2FeaturesEXT const*>(
                                    features);
                    extendedState2 = state2->extendedDynamicState2;
                    EXPECT_FALSE(state2->extendedDynamicState2LogicOp);
                    EXPECT_FALSE(state2->extendedDynamicState2PatchControlPoints);
                    break;
                }
                case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT:
                    colorWriteEnable =
                            static_cast<VkPhysicalDeviceColorWriteEnableFeaturesEXT const*>(
                                    features)->colorWriteEnable;
                    break;
                default:
                    break;
            }
        }
        EXPECT_EQ(isEnabled(VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME), vertexInput);
        EXPECT_EQ(isEnabled(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME), extendedState);
        EXPECT_EQ(isEnabled(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME), extendedState2);
        EXPECT_EQ(isEnabled(VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME), colorWriteEnable);
        return VulkanPlatform::createVkDevice(createInfo);
    }

private:
    static VKAPI_ATTR void VKAPI_CALL getProperties(VkPhysicalDevice device,
            VkPhysicalDeviceProperties2* properties) {
        sGetProperties(device, properties);
        properties->properties.vendorID = sVendorID;
        properties->properties.driverVersion = sDriverVersion;
        for (auto* next = static_cast<VkBaseOutStructure*>(properties->pNext); next;
                next = next->pNext) {
            if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES) {
                void* const driver = next;
                static_cast<VkPhysicalDeviceDriverProperties*>(driver)->driverID = sDriverID;
            }
        }
    }

    static inline uint32_t sVendorID = 0;
    static inline VkDriverId sDriverID = {};
    static inline uint32_t sDriverVersion = 0;
    static inline PFN_vkGetPhysicalDeviceProperties2 sGetProperties = nullptr;
};

} // namespace

TEST(VulkanDynamicStateWorkaroundsTest, DependOnTheDriver) {
    // What must be avoided: vertex input, extended state, extended state 2, color write enable, and
    // relying on the state after a pipeline bind.
    using Result = std::array<bool, 5>;
    auto const get = [](uint32_t vendorID, VkDriverId driverID, uint32_t driverVersion) -> Result {
        auto const workarounds =
                fvkutils::getDynamicStateWorkarounds(vendorID, driverID, driverVersion);
        return { workarounds.disableVertexInputDynamicState,
            workarounds.disableExtendedDynamicState, workarounds.disableExtendedDynamicState2,
            workarounds.disableColorWriteEnable, workarounds.setStateAfterPipelineBind };
    };
    constexpr Result NONE{};

    constexpr VkDriverId MALI = VK_DRIVER_ID_ARM_PROPRIETARY;
    EXPECT_EQ(get(ARM, MALI, VK_MAKE_VERSION(38, 1, 0)), (Result{ 1, 1, 1, 0, 1 }));
    EXPECT_EQ(get(ARM, MALI, VK_MAKE_VERSION(44, 0, 0)), (Result{ 1, 1, 1, 0, 1 }));
    EXPECT_EQ(get(ARM, MALI, VK_MAKE_VERSION(44, 1, 0)), (Result{ 1, 1, 1, 0, 0 }));
    EXPECT_EQ(get(ARM, MALI, VK_MAKE_VERSION(48, 0, 0)), (Result{ 0, 1, 1, 0, 0 }));
    EXPECT_EQ(get(ARM, MALI, VK_MAKE_VERSION(51, 0, 0)), (Result{ 0, 1, 0, 0, 0 }));
    EXPECT_EQ(get(ARM, MALI, VK_MAKE_VERSION(52, 0, 0)), NONE);
    // The driver ID is only available with Vulkan 1.2 or VK_KHR_driver_properties.
    EXPECT_EQ(get(ARM, VkDriverId(0), VK_MAKE_VERSION(38, 1, 0)), (Result{ 1, 1, 1, 0, 1 }));
    EXPECT_EQ(get(ARM, VK_DRIVER_ID_MESA_PANVK, VK_MAKE_VERSION(25, 0, 0)), NONE);
    EXPECT_EQ(get(ARM, VK_DRIVER_ID_MESA_VENUS, VK_MAKE_VERSION(25, 0, 0)), NONE);

    constexpr VkDriverId ADRENO = VK_DRIVER_ID_QUALCOMM_PROPRIETARY;
    EXPECT_EQ(get(QUALCOMM, ADRENO, VK_MAKE_VERSION(512, 776, 9)), (Result{ 1, 0, 0, 0, 0 }));
    EXPECT_EQ(get(QUALCOMM, ADRENO, VK_MAKE_VERSION(512, 777, 0)), NONE);
    EXPECT_EQ(get(QUALCOMM, VK_DRIVER_ID_MESA_TURNIP, VK_MAKE_VERSION(25, 0, 0)), NONE);
    EXPECT_EQ(get(QUALCOMM, VK_DRIVER_ID_MESA_VENUS, VK_MAKE_VERSION(25, 0, 0)), NONE);

    EXPECT_EQ(get(POWERVR, VK_DRIVER_ID_IMAGINATION_PROPRIETARY, 1), (Result{ 1, 1, 0, 0, 0 }));
    EXPECT_EQ(get(POWERVR, VK_DRIVER_ID_IMAGINATION_OPEN_SOURCE_MESA, 1), NONE);

    EXPECT_EQ(get(SAMSUNG, VK_DRIVER_ID_SAMSUNG_PROPRIETARY, 1), (Result{ 0, 1, 0, 0, 0 }));
    EXPECT_EQ(get(SAMSUNG, VK_DRIVER_ID_MESA_VENUS, 1), NONE);

    EXPECT_EQ(get(0x8086, VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, 1), (Result{ 1, 0, 0, 0, 0 }));
    EXPECT_EQ(get(0x8086, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, 1), NONE);
}

// A bug in an extension doesn't prevent from using the other ones.
TEST(VulkanDynamicStateWorkaroundsTest, DisableExtensionsSeparately) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    struct Support {
        bool vertexInput;
        bool extendedState;
        bool extendedState2;
        bool colorWriteEnable;
        bool losesState;
        bool prewarmable;
    };
    auto const check = [](uint32_t vendorID, VkDriverId driverID, uint32_t driverVersion,
                               Support const& expected) {
        SCOPED_TRACE(driverVersion);
        utils::FeatureFlagManager flags;
        flags.features.backend.vulkan.enable_pipeline_dynamic_state = true;
        flags.features.backend.vulkan.enable_pipeline_cache_prewarming = true;
        Platform::DriverConfig config;
        config.featureFlagManager = &flags;

        OtherDriverPlatform platform(vendorID, driverID, driverVersion);
        Driver* const driver = platform.createDriver(nullptr, config);
        ASSERT_NE(driver, nullptr);
        VulkanContext const& context = Peer::context(static_cast<VulkanDriver&>(*driver));
        EXPECT_EQ(context.isVertexInputDynamicStateSupported(), expected.vertexInput);
        EXPECT_EQ(context.isExtendedDynamicStateSupported(), expected.extendedState);
        EXPECT_EQ(context.isExtendedDynamicState2Supported(), expected.extendedState2);
        EXPECT_EQ(context.isColorWriteEnableSupported(), expected.colorWriteEnable);
        EXPECT_EQ(context.losesDynamicStateOnPipelineBind(), expected.losesState);
        EXPECT_EQ(context.shouldUsePipelineCachePrewarming(), expected.prewarmable);
        EXPECT_EQ(platform.vertexInput, expected.vertexInput);
        EXPECT_EQ(platform.extendedState, expected.extendedState);
        EXPECT_EQ(platform.extendedState2, expected.extendedState2);
        EXPECT_EQ(platform.colorWriteEnable, expected.colorWriteEnable);
        driver->terminate();
        delete driver;
    };

    // Find out what the real device supports.
    Support all{};
    {
        OtherDriverPlatform platform(0, VkDriverId(0), 0);
        Driver* const driver = platform.createDriver(nullptr, {});
        ASSERT_NE(driver, nullptr);
        VulkanContext const& context = Peer::context(static_cast<VulkanDriver&>(*driver));
        all = { platform.vertexInput, platform.extendedState, platform.extendedState2,
            platform.colorWriteEnable, false,
            platform.vertexInput && context.isDynamicRenderingSupported() };
        // These are enabled by default.
        EXPECT_TRUE(context.isPipelineDynamicStateEnabled());
        EXPECT_TRUE(context.isPipelineCachePersistenceEnabled());
        driver->terminate();
        delete driver;
    }

    Support expected = all;
    expected.vertexInput = false;
    expected.prewarmable = false;
    check(QUALCOMM, VK_DRIVER_ID_QUALCOMM_PROPRIETARY, VK_MAKE_VERSION(512, 700, 0), expected);

    expected = all;
    expected.extendedState = false;
    check(ARM, VK_DRIVER_ID_ARM_PROPRIETARY, VK_MAKE_VERSION(51, 0, 0), expected);

    expected.extendedState2 = false;
    check(ARM, VK_DRIVER_ID_ARM_PROPRIETARY, VK_MAKE_VERSION(50, 0, 0), expected);

    expected.vertexInput = false;
    expected.prewarmable = false;
    expected.losesState = true;
    check(ARM, VK_DRIVER_ID_ARM_PROPRIETARY, VK_MAKE_VERSION(38, 1, 0), expected);
}

} // namespace test
