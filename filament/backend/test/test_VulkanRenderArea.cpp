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
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/VulkanContext.h"

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

// Intercepts bluevk::vkCmdBeginRenderPass and bluevk::vkCmdSetScissor while alive so tests can
// inspect the exact renderArea and scissor rectangles submitted to Vulkan.
class VulkanRenderAreaRecorder {
public:
    VulkanRenderAreaRecorder()
            : mOrigBeginRenderPass(bluevk::vkCmdBeginRenderPass),
              mOrigSetScissor(bluevk::vkCmdSetScissor) {
        sActive = this;
        bluevk::vkCmdBeginRenderPass = &onBeginRenderPass;
        bluevk::vkCmdSetScissor = &onSetScissor;
    }

    ~VulkanRenderAreaRecorder() {
        bluevk::vkCmdBeginRenderPass = mOrigBeginRenderPass;
        bluevk::vkCmdSetScissor = mOrigSetScissor;
        sActive = nullptr;
    }

    VulkanRenderAreaRecorder(VulkanRenderAreaRecorder const&) = delete;
    VulkanRenderAreaRecorder& operator=(VulkanRenderAreaRecorder const&) = delete;

    std::vector<VkRect2D> renderAreas;
    std::vector<VkRect2D> scissors;

private:
    static VKAPI_ATTR void VKAPI_CALL onBeginRenderPass(VkCommandBuffer commandBuffer,
            VkRenderPassBeginInfo const* pRenderPassBegin, VkSubpassContents contents) {
        auto* self = sActive;
        self->renderAreas.push_back(pRenderPassBegin->renderArea);
        self->mOrigBeginRenderPass(commandBuffer, pRenderPassBegin, contents);
    }

    static VKAPI_ATTR void VKAPI_CALL onSetScissor(VkCommandBuffer commandBuffer,
            uint32_t firstScissor, uint32_t scissorCount, VkRect2D const* pScissors) {
        auto* self = sActive;
        for (uint32_t i = 0; i < scissorCount; ++i) {
            self->scissors.push_back(pScissors[i]);
        }
        self->mOrigSetScissor(commandBuffer, firstScissor, scissorCount, pScissors);
    }

    PFN_vkCmdBeginRenderPass mOrigBeginRenderPass;
    PFN_vkCmdSetScissor mOrigSetScissor;
    static inline VulkanRenderAreaRecorder* sActive = nullptr;
};

void expectRectEq(VkRect2D const& actual, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    EXPECT_EQ(actual.offset.x, x);
    EXPECT_EQ(actual.offset.y, y);
    EXPECT_EQ(actual.extent.width, w);
    EXPECT_EQ(actual.extent.height, h);
}

void expectRectWithin(VkRect2D const& inner, VkRect2D const& outer) {
    EXPECT_GE(inner.offset.x, outer.offset.x);
    EXPECT_GE(inner.offset.y, outer.offset.y);
    EXPECT_LE(int64_t(inner.offset.x) + inner.extent.width,
            int64_t(outer.offset.x) + outer.extent.width);
    EXPECT_LE(int64_t(inner.offset.y) + inner.extent.height,
            int64_t(outer.offset.y) + outer.extent.height);
}

// TrianglePrimitive uses (-1,-1), (1,-1), (-1,1); scaling by 2 and offsetting covers [-1, 1]^2.
std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.5, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

class VulkanRenderAreaTest : public BackendTest {
protected:
    static constexpr uint32_t kSize = 64;

    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    Handle<HwTexture> createColorTexture(uint8_t samples = 1,
            TextureUsage extraUsage = TextureUsage::NONE) {
        TextureUsage const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC |
                (samples == 1 ? TextureUsage::SAMPLEABLE : TextureUsage::NONE) | extraUsage;
        return addCleanup(getDriverApi().createTexture(
                SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, samples, kSize, kSize, 1, usage));
    }

    Handle<HwTexture> createDepthTexture(TextureFormat format, uint8_t samples = 1,
            TextureUsage extraUsage = TextureUsage::NONE) {
        return addCleanup(getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1, format, samples,
                kSize, kSize, 1, TextureUsage::DEPTH_ATTACHMENT | extraUsage));
    }

    TextureFormat chooseDepthFormat() {
        DriverApi& api = getDriverApi();
        if (api.isRenderTargetFormatSupported(TextureFormat::DEPTH32F)) {
            return TextureFormat::DEPTH32F;
        }
        return TextureFormat::DEPTH16;
    }

    bool chooseDepthStencilFormat(TextureFormat& outFormat) {
        DriverApi& api = getDriverApi();
        if (api.isRenderTargetFormatSupported(TextureFormat::DEPTH24_STENCIL8)) {
            outFormat = TextureFormat::DEPTH24_STENCIL8;
            return true;
        }
        if (api.isRenderTargetFormatSupported(TextureFormat::DEPTH32F_STENCIL8)) {
            outFormat = TextureFormat::DEPTH32F_STENCIL8;
            return true;
        }
        return false;
    }

    static RenderPassParams makePass(TargetBufferFlags clear, TargetBufferFlags discardStart,
            TargetBufferFlags discardEnd, Viewport viewport,
            math::double4 clearColor = { 0.0, 0.0, 0.0, 1.0 }) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = discardStart;
        params.flags.discardEnd = discardEnd;
        params.clearColor = clearColor;
        params.clearDepth = 1.0;
        params.viewport = viewport;
        return params;
    }

    PipelineState makePipeline(Shader const& shader, TrianglePrimitive const& triangle) const {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    void drawTriangle(PipelineState const& ps, TrianglePrimitive const& triangle) {
        DriverApi& api = getDriverApi();
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
    }

    void queueReadback(Handle<HwRenderTarget> rt, std::vector<uint8_t>& pixels, bool& readDone) {
        pixels.assign(kSize * kSize * 4, 0);
        readDone = false;
        PixelBufferDescriptor descriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    *static_cast<bool*>(user) = true;
                },
                &readDone);
        getDriverApi().readPixels(rt, 0, 0, kSize, kSize, std::move(descriptor));
    }

    static void expectPixel(std::vector<uint8_t> const& pixels, uint32_t x, uint32_t y,
            uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        size_t const offset = (y * kSize + x) * 4;
        ASSERT_EQ(pixels[offset + 0], r) << "at (" << x << ", " << y << ")";
        ASSERT_EQ(pixels[offset + 1], g) << "at (" << x << ", " << y << ")";
        ASSERT_EQ(pixels[offset + 2], b) << "at (" << x << ", " << y << ")";
        ASSERT_EQ(pixels[offset + 3], a) << "at (" << x << ", " << y << ")";
    }
};

} // anonymous namespace

// Pure unit tests for extreme/empty viewport clamping, rectangle intersection, and the
// canNarrowRenderArea decision logic (no Vulkan device calls, so invalid VkViewport dimensions
// like 0 or UINT32_MAX are tested without violating Vulkan API constraints).
TEST(VulkanRenderAreaUnitTest, ClampViewportExtremeAndEmptyLimits) {
    constexpr VkExtent2D kExtent = { 64, 64 };
    constexpr uint32_t kMaxUint = std::numeric_limits<uint32_t>::max();
    constexpr int32_t kMinInt = std::numeric_limits<int32_t>::min();
    constexpr int32_t kMaxInt = std::numeric_limits<int32_t>::max();

    expectRectEq(fvkutils::clampViewportToExtent({ 16, 16, 0, 0 }, kExtent), 16, 16, 0, 0);
    expectRectEq(fvkutils::clampViewportToExtent({ 16, 16, 0, 20 }, kExtent), 16, 16, 0, 20);
    expectRectEq(fvkutils::clampViewportToExtent({ 0, 0, kMaxUint, kMaxUint }, kExtent),
            0, 0, 64, 64);
    expectRectEq(fvkutils::clampViewportToExtent({ kMinInt, kMinInt, kMaxUint, kMaxUint }, kExtent),
            0, 0, 64, 64);
    expectRectEq(fvkutils::clampViewportToExtent({ kMaxInt, kMaxInt, kMaxUint, kMaxUint }, kExtent),
            64, 64, 0, 0);
    expectRectEq(fvkutils::clampViewportToExtent({ -64, -64, 32, 32 }, kExtent), 0, 0, 0, 0);
    expectRectEq(fvkutils::clampViewportToExtent({ 128, 128, 32, 32 }, kExtent), 64, 64, 0, 0);
    expectRectEq(fvkutils::clampViewportToExtent({ -16, 40, 40, 40 }, kExtent), 0, 40, 24, 24);
    expectRectEq(fvkutils::clampViewportToExtent({ 10, 10, 20, 20 }, { 0, 0 }), 0, 0, 0, 0);
}

TEST(VulkanRenderAreaUnitTest, IntersectRectsOverlapAndDisjoint) {
    VkRect2D const bounds = { { 16, 32 }, { 24, 20 } };
    expectRectEq(fvkutils::intersectRects({ { 0, 0 }, { 64, 64 } }, bounds), 16, 32, 24, 20);
    expectRectEq(fvkutils::intersectRects({ { 8, 36 }, { 24, 20 } }, bounds), 16, 36, 16, 16);
    expectRectEq(fvkutils::intersectRects({ { 20, 40 }, { 8, 8 } }, bounds), 20, 40, 8, 8);
    expectRectEq(fvkutils::intersectRects({ { 0, 0 }, { 16, 64 } }, bounds), 16, 32, 0, 0);
    expectRectEq(fvkutils::intersectRects({ { 40, 32 }, { 10, 10 } }, bounds), 16, 32, 0, 0);
}

TEST(VulkanRenderAreaUnitTest, CanNarrowRenderAreaDecisionMatrix) {
    constexpr auto kNone = TargetBufferFlags::NONE;
    constexpr auto kColor0 = TargetBufferFlags::COLOR0;
    constexpr auto kColor1 = TargetBufferFlags::COLOR1;
    constexpr auto kDepth = TargetBufferFlags::DEPTH;
    constexpr auto kStencil = TargetBufferFlags::STENCIL;
    constexpr auto kDepthStencil = TargetBufferFlags::DEPTH_AND_STENCIL;

    // Color clear on a present color attachment never narrows, even if discarded at end.
    EXPECT_FALSE(fvkutils::canNarrowRenderArea(kColor0, kColor0, kNone));
    EXPECT_FALSE(fvkutils::canNarrowRenderArea(kColor0, kColor0, kColor0));
    EXPECT_FALSE(fvkutils::canNarrowRenderArea(kColor0 | kDepth, kColor0 | kDepth, kDepth));

    // Clears of non-present attachments do not block narrowing.
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0, kDepthStencil, kNone));
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0, kColor1, kNone));
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0 | kDepth, kStencil, kNone));
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0 | kDepth, kDepthStencil, kDepth));

    // Depth/stencil clear narrows iff every cleared present aspect is also in discardEndVal.
    EXPECT_FALSE(fvkutils::canNarrowRenderArea(kColor0 | kDepth, kDepth, kNone));
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0 | kDepth, kDepth, kDepth));
    // Simulates transient depth/stencil where VulkanDriver adds DEPTH_AND_STENCIL to discardEndVal.
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0 | kDepthStencil, kDepthStencil,
            kDepthStencil));
    EXPECT_FALSE(fvkutils::canNarrowRenderArea(kColor0 | kDepthStencil, kDepthStencil, kDepth));
    EXPECT_FALSE(fvkutils::canNarrowRenderArea(kColor0 | kDepthStencil, kDepthStencil, kStencil));
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0 | kDepthStencil, kDepth, kDepth));
    EXPECT_TRUE(fvkutils::canNarrowRenderArea(kColor0 | kDepthStencil, kStencil, kStencil));
}

// Verifies that a non-clearing sub-viewport pass narrows renderArea (and initial scissor) to the
// platform-transformed viewport and preserves every pixel outside the sub-viewport.
TEST_F(VulkanRenderAreaTest, SubViewportNarrowsRenderAreaAndPreservesSurroundingPixels) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    Viewport const fullVp = { 0, 0, kSize, kSize };
    Viewport const subVp = { 13, 17, 19, 21 };

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, fullVp, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadSubPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE, subVp);

    flushAndWait();
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        VulkanRenderAreaRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, clearPass);
            api.endRenderPass();

            api.beginRenderPass(rt, loadSubPass);
            drawTriangle(ps, triangle);
            api.endRenderPass();

            queueReadback(rt, pixels, readDone);
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_EQ(recorder.renderAreas.size(), 2u);
        expectRectEq(recorder.renderAreas[0], 0, 0, kSize, kSize);
        // Platform Y is flipped: 64 - 17 - 21 = 26.
        expectRectEq(recorder.renderAreas[1], 13, 26, 19, 21);

        ASSERT_EQ(recorder.scissors.size(), 2u);
        expectRectEq(recorder.scissors[0], 0, 0, kSize, kSize);
        expectRectEq(recorder.scissors[1], 13, 26, 19, 21);
    }

    ASSERT_TRUE(readDone);
    // Vulkan readPixels returns rows in top-left image order, so client y in [17, 38) maps to
    // top-left rows [64 - 38, 64 - 17) = [26, 47).
    for (uint32_t y = 0; y < kSize; ++y) {
        for (uint32_t x = 0; x < kSize; ++x) {
            bool const inside = x >= 13 && x < 32 && y >= 26 && y < 47;
            if (inside) {
                expectPixel(pixels, x, y, 0, 255, 0);
            } else {
                expectPixel(pixels, x, y, 255, 0, 0);
            }
        }
    }
}

// Verifies clear gating on color+depth and color-only targets: color clears and kept depth clears
// use the full target, whereas discarded depth clears, non-present attachment clears, and
// READONLY_DEPTH-masked clears allow renderArea to narrow.
TEST_F(VulkanRenderAreaTest, ClearGatingForColorDepthAndReadOnlyDepth) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    // Include SAMPLEABLE so the depth texture does not become transient on lazy-memory devices,
    // which would force discardEnd on depth even for the kept-depth-clear case.
    auto depthTex = createDepthTexture(chooseDepthFormat(), /* samples */ 1,
            TextureUsage::SAMPLEABLE);
    auto colorDepthRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
            {{ colorTex }}, { depthTex }, {}));
    auto colorOnlyRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    Viewport const fullVp = { 0, 0, kSize, kSize };
    Viewport const subVp = { 16, 16, 16, 16 };

    auto const initGreen = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            fullVp, { 0.0, 1.0, 0.0, 1.0 });
    auto const clearColorSubVp = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, subVp, { 0.0, 0.0, 1.0, 1.0 });
    auto const clearDepthKept = makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
            TargetBufferFlags::NONE, subVp);
    auto const clearDepthDiscarded = makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
            TargetBufferFlags::DEPTH, subVp);
    // Depth-only attachment has no stencil, so clearing DEPTH_AND_STENCIL while discarding DEPTH
    // leaves no kept cleared aspect.
    auto const clearDepthStencilOnDepthOnly = makePass(TargetBufferFlags::DEPTH_AND_STENCIL,
            TargetBufferFlags::DEPTH_AND_STENCIL, TargetBufferFlags::DEPTH, subVp);
    auto readOnlyDepthSubVp = makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE, subVp);
    readOnlyDepthSubVp.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    flushAndWait();
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        VulkanRenderAreaRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(colorDepthRt, initGreen);
            api.endRenderPass();

            api.beginRenderPass(colorDepthRt, clearColorSubVp);
            api.endRenderPass();

            api.beginRenderPass(colorDepthRt, clearDepthKept);
            api.endRenderPass();

            api.beginRenderPass(colorDepthRt, clearDepthDiscarded);
            api.endRenderPass();

            api.beginRenderPass(colorDepthRt, clearDepthStencilOnDepthOnly);
            api.endRenderPass();

            api.beginRenderPass(colorDepthRt, readOnlyDepthSubVp);
            api.endRenderPass();

            // Depth clear on a color-only RT clears no present attachment.
            api.beginRenderPass(colorOnlyRt, clearDepthKept);
            api.endRenderPass();

            queueReadback(colorDepthRt, pixels, readDone);
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_EQ(recorder.renderAreas.size(), 7u);
        expectRectEq(recorder.renderAreas[0], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[1], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[2], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[3], 16, 32, 16, 16);
        expectRectEq(recorder.renderAreas[4], 16, 32, 16, 16);
        expectRectEq(recorder.renderAreas[5], 16, 32, 16, 16);
        expectRectEq(recorder.renderAreas[6], 16, 32, 16, 16);
    }

    ASSERT_TRUE(readDone);
    // Corner pixel outside subVp must still have been cleared to blue.
    expectPixel(pixels, 0, 0, 0, 0, 255);
}

// Verifies depth+stencil clear and discardEnd combinations on a DEPTH24_STENCIL8 target, including
// READONLY_DEPTH and READONLY_STENCIL masking.
TEST_F(VulkanRenderAreaTest, DepthStencilClearAndDiscardCombinations) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TextureFormat dsFormat = TextureFormat::DEPTH24_STENCIL8;
    if (!chooseDepthStencilFormat(dsFormat)) {
        GTEST_SKIP() << "Neither DEPTH24_STENCIL8 nor DEPTH32F_STENCIL8 is supported";
    }
    auto colorTex = createColorTexture();
    // Include SAMPLEABLE so the depth+stencil texture does not become transient on lazy-memory
    // devices, which would force discardEnd on both aspects.
    auto dsTex = createDepthTexture(dsFormat, /* samples */ 1, TextureUsage::SAMPLEABLE);
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH | TargetBufferFlags::STENCIL,
            kSize, kSize, 1, 1, {{ colorTex }}, { dsTex }, { dsTex }));

    Viewport const subVp = { 8, 12, 20, 24 };
    constexpr auto kNone = TargetBufferFlags::NONE;
    constexpr auto kDepth = TargetBufferFlags::DEPTH;
    constexpr auto kStencil = TargetBufferFlags::STENCIL;
    constexpr auto kDepthStencil = TargetBufferFlags::DEPTH_AND_STENCIL;

    auto readOnlyDepthDiscardStencil = makePass(kDepthStencil, kDepthStencil, kStencil, subVp);
    readOnlyDepthDiscardStencil.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    auto readOnlyDepthKeepStencil = makePass(kDepthStencil, kDepthStencil, kDepth, subVp);
    readOnlyDepthKeepStencil.readOnlyDepthStencil = RenderPassParams::READONLY_DEPTH;

    auto readOnlyStencilDiscardDepth = makePass(kDepthStencil, kDepthStencil, kDepth, subVp);
    readOnlyStencilDiscardDepth.readOnlyDepthStencil = RenderPassParams::READONLY_STENCIL;

    flushAndWait();
    {
        VulkanRenderAreaRecorder recorder;
        {
            RenderFrame frame(api);
            // 0: depth cleared & discarded -> narrows
            api.beginRenderPass(rt, makePass(kDepth, kDepth, kDepth, subVp));
            api.endRenderPass();
            // 1: stencil cleared & discarded -> narrows
            api.beginRenderPass(rt, makePass(kStencil, kStencil, kStencil, subVp));
            api.endRenderPass();
            // 2: both cleared, only depth discarded (stencil kept) -> full
            api.beginRenderPass(rt, makePass(kDepthStencil, kDepthStencil, kDepth, subVp));
            api.endRenderPass();
            // 3: both cleared, only stencil discarded (depth kept) -> full
            api.beginRenderPass(rt, makePass(kDepthStencil, kDepthStencil, kStencil, subVp));
            api.endRenderPass();
            // 4: both cleared & discarded -> narrows
            api.beginRenderPass(rt, makePass(kDepthStencil, kDepthStencil, kDepthStencil, subVp));
            api.endRenderPass();
            // 5: READONLY_DEPTH clears stencil only, and stencil is discarded -> narrows
            api.beginRenderPass(rt, readOnlyDepthDiscardStencil);
            api.endRenderPass();
            // 6: READONLY_DEPTH clears stencil only, and stencil is kept -> full
            api.beginRenderPass(rt, readOnlyDepthKeepStencil);
            api.endRenderPass();
            // 7: READONLY_STENCIL clears depth only, and depth is discarded -> narrows
            api.beginRenderPass(rt, readOnlyStencilDiscardDepth);
            api.endRenderPass();
            // 8: nothing cleared -> narrows
            api.beginRenderPass(rt, makePass(kNone, kNone, kNone, subVp));
            api.endRenderPass();

            api.commit(swapChain);
        }
        flushAndWait();

        // Platform Y for {8, 12, 20, 24}: 64 - 12 - 24 = 28.
        ASSERT_EQ(recorder.renderAreas.size(), 9u);
        expectRectEq(recorder.renderAreas[0], 8, 28, 20, 24);
        expectRectEq(recorder.renderAreas[1], 8, 28, 20, 24);
        expectRectEq(recorder.renderAreas[2], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[3], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[4], 8, 28, 20, 24);
        expectRectEq(recorder.renderAreas[5], 8, 28, 20, 24);
        expectRectEq(recorder.renderAreas[6], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[7], 8, 28, 20, 24);
        expectRectEq(recorder.renderAreas[8], 8, 28, 20, 24);
    }
}

// Verifies that VulkanDriver::scissor() never emits a VkRect2D exceeding renderArea across
// full-range, partially overlapping, interior, disjoint, and negative offscreen scissor boxes.
TEST_F(VulkanRenderAreaTest, ScissorIsAlwaysClampedToRenderArea) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    // Platform rect: offset (16, 64 - 12 - 20 = 32), extent (24, 20).
    Viewport const subVp = { 16, 12, 24, 20 };
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE, subVp);

    constexpr uint32_t kMaxInt = uint32_t(std::numeric_limits<int32_t>::max());
    constexpr uint32_t kMaxUint = std::numeric_limits<uint32_t>::max();

    flushAndWait();
    {
        VulkanRenderAreaRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, loadPass);
            // Sentinel "no scissor" used by Filament's RenderPass and MaterialInstance.
            api.scissor({ 0, 0, kMaxInt, kMaxInt });
            // Max uint32 dimensions.
            api.scissor({ 0, 0, kMaxUint, kMaxUint });
            // Partially overlapping bottom-left: client [8,32)x[8,28) -> platform [8,32)x[36,56).
            // Intersection with [16,40)x[32,52) is [16,32)x[36,52) -> (16, 36, 16, 16).
            api.scissor({ 8, 8, 24, 20 });
            // Strictly interior: client [20,28)x[16,24) -> platform (20, 40, 8, 8).
            api.scissor({ 20, 16, 8, 8 });
            // Disjoint positive.
            api.scissor({ 0, 0, 8, 8 });
            // Completely offscreen negative.
            api.scissor({ -100, -100, 50, 50 });
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_EQ(recorder.renderAreas.size(), 1u);
        VkRect2D const expectedArea = { { 16, 32 }, { 24, 20 } };
        expectRectEq(recorder.renderAreas[0], 16, 32, 24, 20);

        // 1 initial scissor + 6 explicit api.scissor() calls.
        ASSERT_EQ(recorder.scissors.size(), 7u);
        expectRectEq(recorder.scissors[0], 16, 32, 24, 20);
        expectRectEq(recorder.scissors[1], 16, 32, 24, 20);
        expectRectEq(recorder.scissors[2], 16, 32, 24, 20);
        expectRectEq(recorder.scissors[3], 16, 36, 16, 16);
        expectRectEq(recorder.scissors[4], 20, 40, 8, 8);
        expectRectEq(recorder.scissors[5], 16, 32, 0, 0);
        expectRectEq(recorder.scissors[6], 16, 32, 0, 0);

        for (VkRect2D const& s : recorder.scissors) {
            expectRectWithin(s, expectedArea);
        }
    }
}

// Verifies clipping and fallback behavior for valid partially and completely offscreen viewports.
TEST_F(VulkanRenderAreaTest, OffscreenViewportsAreSafe) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    // Partially offscreen negative left and top overflow:
    // client intersection is [0, 24) x [40, 64) -> platform (0, 0, 24, 24).
    auto const partialNegative = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE, { -16, 40, 40, 40 });
    auto const offscreenPositive = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE, { 128, 128, 32, 32 });
    auto const offscreenNegative = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE, { -64, -64, 32, 32 });

    flushAndWait();
    {
        VulkanRenderAreaRecorder recorder;
        {
            RenderFrame frame(api);
            for (RenderPassParams const& p : {
                    partialNegative,
                    offscreenPositive,
                    offscreenNegative,
            }) {
                api.beginRenderPass(rt, p);
                api.endRenderPass();
            }
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_EQ(recorder.renderAreas.size(), 3u);
        expectRectEq(recorder.renderAreas[0], 0, 0, 24, 24);
        expectRectEq(recorder.renderAreas[1], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[2], 0, 0, kSize, kSize);
    }
}

// Verifies sub-viewport rendering on both auto-resolved (1x color + depth) and explicit 4x MSAA
// targets, including clearing + discarding depth. Pixels outside the sub-viewport must remain
// intact, while pixels inside resolve the new geometry.
TEST_F(VulkanRenderAreaTest, SubViewportMsaaAutoResolveAndExplicitPreserveSurroundingPixels) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    TextureFormat const depthFormat = chooseDepthFormat();
    auto resolveTex = createColorTexture();
    auto autoDepthTex = createDepthTexture(depthFormat, /* samples */ 1);
    auto autoRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ resolveTex }}, { autoDepthTex }, {}));

    Viewport const fullVp = { 0, 0, kSize, kSize };
    Viewport const subVp = { 13, 17, 19, 21 };

    auto const clearPass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            fullVp, { 1.0, 0.0, 0.0, 1.0 });

    // Auto-resolved MSAA: test preserving sidecar, discarding sidecar start (simulating transient
    // LOAD_OP_DONT_CARE sidecars), and clearing+discarding depth.
    struct Case {
        TargetBufferFlags clear;
        TargetBufferFlags discardStart;
        TargetBufferFlags discardEnd;
    };
    Case const cases[] = {
        { TargetBufferFlags::NONE, TargetBufferFlags::NONE, TargetBufferFlags::NONE },
        { TargetBufferFlags::NONE, TargetBufferFlags::COLOR0, TargetBufferFlags::NONE },
        { TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH },
    };

    for (Case const& c : cases) {
        auto const subPass = makePass(c.clear, c.discardStart, c.discardEnd, subVp);

        flushAndWait();
        std::vector<uint8_t> pixels;
        bool readDone = false;
        {
            VulkanRenderAreaRecorder recorder;
            {
                RenderFrame frame(api);
                api.beginRenderPass(autoRt, clearPass);
                api.endRenderPass();

                api.beginRenderPass(autoRt, subPass);
                drawTriangle(ps, triangle);
                api.endRenderPass();

                queueReadback(autoRt, pixels, readDone);
                api.commit(swapChain);
            }
            flushAndWait();

            ASSERT_EQ(recorder.renderAreas.size(), 2u);
            expectRectEq(recorder.renderAreas[0], 0, 0, kSize, kSize);
            expectRectEq(recorder.renderAreas[1], 13, 26, 19, 21);
        }

        ASSERT_TRUE(readDone);
        // Vulkan readPixels returns rows in top-left image order: [26, 47) for client [17, 38).
        for (uint32_t y = 0; y < kSize; ++y) {
            for (uint32_t x = 0; x < kSize; ++x) {
                bool const inside = x >= 13 && x < 32 && y >= 26 && y < 47;
                if (inside) {
                    expectPixel(pixels, x, y, 0, 255, 0);
                } else {
                    expectPixel(pixels, x, y, 255, 0, 0);
                }
            }
        }
    }

    // Explicit 4x MSAA color + 4x depth: cleared+discarded depth narrows while kept depth stays
    // full, and surrounding 4x color samples remain intact after explicit resolve.
    auto msaaColor = createColorTexture(/* samples */ 4);
    auto msaaDepth = createDepthTexture(depthFormat, /* samples */ 4, TextureUsage::BLIT_SRC);
    auto explicitResolveTex = createColorTexture(/* samples */ 1, TextureUsage::BLIT_DST);
    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ msaaColor }}, { msaaDepth }, {}));
    auto resolveRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ explicitResolveTex }}, {}, {}));

    flushAndWait();
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        VulkanRenderAreaRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(msaaRt, clearPass);
            api.endRenderPass();

            // Kept depth clear must stay full extent.
            api.beginRenderPass(msaaRt, makePass(TargetBufferFlags::DEPTH,
                    TargetBufferFlags::DEPTH, TargetBufferFlags::NONE, subVp));
            api.endRenderPass();

            // Discarded depth clear narrows to subVp and preserves outside 4x color samples.
            api.beginRenderPass(msaaRt, makePass(TargetBufferFlags::DEPTH,
                    TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH, subVp));
            drawTriangle(ps, triangle);
            api.endRenderPass();

            api.resolve(explicitResolveTex, 0, 0, msaaColor, 0, 0);
            queueReadback(resolveRt, pixels, readDone);
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_EQ(recorder.renderAreas.size(), 3u);
        expectRectEq(recorder.renderAreas[0], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[1], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[2], 13, 26, 19, 21);
    }

    ASSERT_TRUE(readDone);
    for (uint32_t y = 0; y < kSize; ++y) {
        for (uint32_t x = 0; x < kSize; ++x) {
            bool const inside = x >= 13 && x < 32 && y >= 26 && y < 47;
            if (inside) {
                expectPixel(pixels, x, y, 0, 255, 0);
            } else {
                expectPixel(pixels, x, y, 255, 0, 0);
            }
        }
    }
}

// Verifies sub-viewport renderArea on the default (swapchain) render target for both the first
// pass of a frame (which forces discardStart |= COLOR) and a subsequent overlay pass.
TEST_F(VulkanRenderAreaTest, SwapChainFirstAndSecondPassSubViewport) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan renderArea clamping is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto defaultRt = addCleanup(api.createDefaultRenderTarget());
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    Viewport const fullVp = { 0, 0, kSize, kSize };
    Viewport const firstPassSubVp = { 8, 8, 24, 24 };
    Viewport const overlaySubVp = { 10, 14, 20, 18 };

    flushAndWait();
    {
        VulkanRenderAreaRecorder recorder;
        // Frame 1: first pass on swapchain with clear == NONE and sub-viewport.
        {
            RenderFrame frame(api);
            api.beginRenderPass(defaultRt, makePass(TargetBufferFlags::NONE,
                    TargetBufferFlags::NONE, TargetBufferFlags::NONE, firstPassSubVp));
            drawTriangle(ps, triangle);
            api.endRenderPass();
            api.commit(swapChain);
        }
        // Frame 2: full clear pass followed by a sub-viewport overlay pass clearing+discarding
        // depth (matching how Renderer executes a second View with post-processing off).
        {
            RenderFrame frame(api);
            api.beginRenderPass(defaultRt, makePass(TargetBufferFlags::COLOR |
                    TargetBufferFlags::DEPTH, TargetBufferFlags::COLOR | TargetBufferFlags::DEPTH,
                    TargetBufferFlags::DEPTH, fullVp, { 1.0, 0.0, 0.0, 1.0 }));
            api.endRenderPass();

            api.beginRenderPass(defaultRt, makePass(TargetBufferFlags::DEPTH,
                    TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH, overlaySubVp));
            api.scissor({ 0, 0, uint32_t(std::numeric_limits<int32_t>::max()),
                    uint32_t(std::numeric_limits<int32_t>::max()) });
            drawTriangle(ps, triangle);
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        ASSERT_EQ(recorder.renderAreas.size(), 3u);
        expectRectEq(recorder.renderAreas[0], 8, 32, 24, 24);
        expectRectEq(recorder.renderAreas[1], 0, 0, kSize, kSize);
        expectRectEq(recorder.renderAreas[2], 10, 32, 20, 18);

        // Initial scissors for each of the 3 passes plus the explicit scissor in pass 2.
        ASSERT_EQ(recorder.scissors.size(), 4u);
        expectRectEq(recorder.scissors[0], 8, 32, 24, 24);
        expectRectEq(recorder.scissors[1], 0, 0, kSize, kSize);
        expectRectEq(recorder.scissors[2], 10, 32, 20, 18);
        expectRectEq(recorder.scissors[3], 10, 32, 20, 18);
    }
}

} // namespace test
