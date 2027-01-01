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

#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanFboCache.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

VulkanFboCache::RenderPassKey makeBaseRenderPassKey() {
    VulkanFboCache::RenderPassKey key = {};
    key.base.colorFormat[0] = VK_FORMAT_R8G8B8A8_UNORM;
    key.base.depthStencilFormat = VK_FORMAT_D32_SFLOAT;
    key.base.samples = 4;
    key.base.needsResolveMask = 1;
    key.base.subpassMask = 0;
    key.base.viewCount = 1;
    key.clear = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    key.discardStart = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    key.discardEnd = TargetBufferFlags::DEPTH;
    key.initialDepthStencilLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT;
    key.usesLazilyAllocatedMemory = 1;
    return key;
}

// Covers the center pixel (32, 32) while leaving corner (0, 0) untouched.
std::string const kCenterVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.25, 1.0);
}
)");

// Covers the entire viewport at depth 0.75 (behind kCenterVertexShader at 0.25).
std::string const kFullscreenFarVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.75, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

std::string const kBlueFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 0.0, 1.0, 1.0);
}
)");

std::string const kSampleDepthFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    float d = texelFetch(test_tex, ivec2(0, 0), 0).r;
    fragColor = vec4(d, d, d, 1.0);
}
)");

std::string const kMrtFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor0;
layout(location = 1) out vec4 fragColor1;
void main() {
    fragColor0 = vec4(0.0, 1.0, 0.0, 1.0);
    fragColor1 = vec4(1.0, 1.0, 0.0, 1.0);
}
)");

} // anonymous namespace

// Verifies that load/store/clear flags, initial depth layout, and lazy-memory state produce
// distinct RenderPassKeys while yielding identical CompatibleRenderPassKey hashes and FboKeys,
// ensuring compatible render passes share a cached VkFramebuffer.
TEST(VulkanFboCacheKeyTest, CompatibleHashIgnoresLoadStoreAndLayout) {
    VulkanFboCache::RenderPassKey const k1 = makeBaseRenderPassKey();
    VulkanFboCache::RenderPassKey k2 = k1;
    k2.clear = TargetBufferFlags::NONE;
    k2.discardStart = TargetBufferFlags::NONE;
    k2.discardEnd = TargetBufferFlags::NONE;
    k2.initialDepthStencilLayout = VulkanLayout::DEPTH_SAMPLER;
    k2.usesLazilyAllocatedMemory = 0;

    VulkanFboCache::RenderPassEq rpEq;
    EXPECT_FALSE(rpEq(k1, k2));

    uint64_t const h1 = VulkanFboCache::hashCompatibleRenderPass(k1.base);
    uint64_t const h2 = VulkanFboCache::hashCompatibleRenderPass(k2.base);
    EXPECT_EQ(h1, h2);

    VulkanFboCache::FboKey fb1 = {};
    fb1.compatibleRenderPassHash = h1;
    fb1.attachments.width = 128;
    fb1.attachments.height = 128;
    fb1.attachments.layers = 1;

    VulkanFboCache::FboKey fb2 = fb1;
    fb2.compatibleRenderPassHash = h2;

    VulkanFboCache::FboKeyEqualFn fbEq;
    EXPECT_TRUE(fbEq(fb1, fb2));
}

// Verifies that mutating any Vulkan render-pass compatibility field (color/depth formats, sample
// count, resolve mask, subpass mask, or multiview count) changes the CompatibleRenderPassKey hash,
// preventing incompatible render passes from aliasing the same FboKey.
TEST(VulkanFboCacheKeyTest, CompatibleHashDistinguishesCompatibilityFields) {
    VulkanFboCache::RenderPassKey const ref = makeBaseRenderPassKey();
    uint64_t const refHash = VulkanFboCache::hashCompatibleRenderPass(ref.base);
    VulkanFboCache::RenderPassEq rpEq;

    auto expectDifferent = [&](VulkanFboCache::RenderPassKey const& mutated) {
        EXPECT_FALSE(rpEq(ref, mutated));
        EXPECT_NE(refHash, VulkanFboCache::hashCompatibleRenderPass(mutated.base));
    };

    {
        auto k = ref;
        k.base.colorFormat[0] = VK_FORMAT_R16G16B16A16_SFLOAT;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.colorFormat[1] = VK_FORMAT_R8G8B8A8_UNORM;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.depthStencilFormat = VK_FORMAT_D24_UNORM_S8_UINT;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.samples = 1;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.needsResolveMask = 0;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.subpassMask = 1;
        expectDifferent(k);
    }
    {
        auto k = ref;
        k.base.viewCount = 2;
        expectDifferent(k);
    }
}

class VulkanFboCacheTest : public BackendTest {
protected:
    static constexpr uint32_t kSize = 64;

    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    Handle<HwTexture> createColorTexture() {
        TextureUsage const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                TextureUsage::BLIT_SRC;
        return addCleanup(getDriverApi().createTexture(
                SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, kSize, kSize, 1, usage));
    }

    Handle<HwTexture> createDepthTexture() {
        return addCleanup(getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::DEPTH32F, 1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE));
    }

    static RenderPassParams makePass(TargetBufferFlags clear, TargetBufferFlags discardStart,
            TargetBufferFlags discardEnd, math::double4 clearColor = { 0.0, 0.0, 0.0, 1.0 }) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = discardStart;
        params.flags.discardEnd = discardEnd;
        params.clearColor = clearColor;
        params.clearDepth = 1.0;
        params.viewport = { 0, 0, kSize, kSize };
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
        EXPECT_EQ(pixels[offset + 0], r);
        EXPECT_EQ(pixels[offset + 1], g);
        EXPECT_EQ(pixels[offset + 2], b);
        EXPECT_EQ(pixels[offset + 3], a);
    }
};

// Executes a CLEAR pass followed by a LOAD + draw pass on the same color render target and
// verifies both the preserved clear color and drawn geometry. Exercises framebuffer reuse across
// distinct but Vulkan-compatible render passes with differing load/store ops.
TEST_F(VulkanFboCacheTest, CompatibleRenderPassesReuseFramebuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();

        api.beginRenderPass(rt, loadPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 255, 0, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Creates a cached framebuffer under a CLEAR pass, runs enough LOAD-only frames to evict the
// CLEAR VkRenderPass from the cache, then renders again with LOAD and a recreated CLEAR pass.
// Verifies cached VkFramebuffers remain valid after their creation VkRenderPass is destroyed.
TEST_F(VulkanFboCacheTest, RenderPassEvictionDoesNotBreakCachedFramebuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 0.0, 0.0, 1.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    // Frame 0: creates the CLEAR pass and caches the framebuffer with it.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();
        api.commit(swapChain);
    }

    // Age out the CLEAR pass while keeping the framebuffer hot via LOAD passes.
    for (uint32_t i = 0; i < FVK_MAX_COMMAND_BUFFERS + 4; ++i) {
        RenderFrame frame(api);
        api.beginRenderPass(rt, loadPass);
        api.endRenderPass();
        api.commit(swapChain);
    }

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, loadPass);
        api.endRenderPass();

        clearPass.clearColor = { 0.0, 1.0, 0.0, 1.0 };
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 0, 255, 0);
}

// Renders near geometry (z=0.25) to a color+depth target, samples the depth attachment in a
// second target (forcing a depth-sampler layout round-trip), then reloads color+depth and draws
// far geometry (z=0.75). Verifies depth preservation and FBO reuse on a color+depth target.
TEST_F(VulkanFboCacheTest, DepthLayoutTransitionReusesFramebuffer) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader greenNearShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader blueFarShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenFarVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kSampleDepthFragmentShader,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture();
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ colorTex }}, { depthTex }, {}));

    auto scratchColor = createColorTexture();
    auto scratchRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ scratchColor }}, {}, {}));

    PipelineState nearPs = makePipeline(greenNearShader, triangle);
    nearPs.rasterState.depthWrite = true;
    nearPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState farPs = makePipeline(blueFarShader, triangle);
    farPs.rasterState.depthWrite = false;
    farPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthTex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const clearColorDepth = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            { 1.0, 0.0, 0.0, 1.0 });
    auto const scratchClear = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);
    auto const loadColorDepth = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::DEPTH);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        // Pass 1: write green triangle at z=0.25 into color+depth RT.
        api.beginRenderPass(rt, clearColorDepth);
        drawTriangle(nearPs, triangle);
        api.endRenderPass();

        // Pass 2: sample depthTex in another RT to transition depth to DEPTH_SAMPLER layout.
        api.beginRenderPass(scratchRt, scratchClear);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        // Pass 3: load color+depth after the depth-sampler round-trip and draw a fullscreen blue
        // triangle at z=0.75. Center must stay green; corner becomes blue.
        api.beginRenderPass(rt, loadColorDepth);
        drawTriangle(farPs, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 0, 0, 255);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Runs a CLEAR pass followed by a non-clearing, non-discarding fullscreen draw pass on a 4x MSAA
// auto-resolve render target and reads back the resolved texture after each pass. Verifies
// compatible-pass FBO reuse with MSAA and resolve attachments (samples > 1, needsResolveMask != 0)
// without relying on preserved sidecar contents across passes.
TEST_F(VulkanFboCacheTest, MsaaAutoresolveAcrossCompatiblePasses) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenFarVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto resolveTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, /* samples */ 4, 1, {{ resolveTex }}, {}, {}));

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pass1Pixels;
    std::vector<uint8_t> pass2Pixels;
    bool pass1Done = false;
    bool pass2Done = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        api.endRenderPass();

        queueReadback(rt, pass1Pixels, pass1Done);

        api.beginRenderPass(rt, loadPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        queueReadback(rt, pass2Pixels, pass2Done);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(pass1Done);
    expectPixel(pass1Pixels, 0, 0, 255, 0, 0);
    expectPixel(pass1Pixels, kSize / 2, kSize / 2, 255, 0, 0);

    ASSERT_TRUE(pass2Done);
    expectPixel(pass2Pixels, 0, 0, 0, 255, 0);
    expectPixel(pass2Pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Clears an explicit 4x MSAA color texture (needsResolveMask == 0) to red, then loads it in a
// second pass and draws a green center triangle. Resolves to a 1x texture for readback and
// verifies that non-auto-resolved MSAA attachments still preserve STORE_OP_STORE / LOAD_OP_LOAD.
TEST_F(VulkanFboCacheTest, MsaaExplicitTargetClearThenLoad) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto msaaTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            /* samples */ 4, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
    auto resolveTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_DST |
                    TextureUsage::BLIT_SRC));

    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, /* samples */ 4, 1, {{ msaaTex }}, {}, {}));
    auto resolveRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ resolveTex }}, {}, {}));

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt, clearPass);
        api.endRenderPass();

        api.beginRenderPass(msaaRt, loadPass);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        api.resolve(resolveTex, 0, 0, msaaTex, 0, 0);
        queueReadback(resolveRt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 255, 0, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Clears COLOR0 and COLOR1 to red, then runs a second pass that LOADs COLOR0 while CLEARing
// COLOR1 to blue and drawing distinct colors to both. Verifies per-attachment load/store ops
// remain accurate when an MRT render target reuses its framebuffer across compatible passes.
TEST_F(VulkanFboCacheTest, MrtMixedLoadStoreFlags) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanFboCache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterVertexShader,
            .fragmentShader = kMrtFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makePipeline(shader, triangle);

    auto tex0 = createColorTexture();
    auto tex1 = createColorTexture();
    auto mrt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1,
            kSize, kSize, 1, 1, {{ tex0 }, { tex1 }}, {}, {}));
    auto rt0 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ tex0 }}, {}, {}));
    auto rt1 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ tex1 }}, {}, {}));

    auto const clearBoth = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1, TargetBufferFlags::NONE,
            { 1.0, 0.0, 0.0, 1.0 });
    auto const load0Clear1 = makePass(TargetBufferFlags::COLOR1, TargetBufferFlags::COLOR1,
            TargetBufferFlags::NONE, { 0.0, 0.0, 1.0, 1.0 });

    std::vector<uint8_t> pixels0;
    std::vector<uint8_t> pixels1;
    bool readDone0 = false;
    bool readDone1 = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(mrt, clearBoth);
        api.endRenderPass();

        api.beginRenderPass(mrt, load0Clear1);
        drawTriangle(ps, triangle);
        api.endRenderPass();

        queueReadback(rt0, pixels0, readDone0);
        queueReadback(rt1, pixels1, readDone1);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone0);
    ASSERT_TRUE(readDone1);
    expectPixel(pixels0, 0, 0, 255, 0, 0);
    expectPixel(pixels0, kSize / 2, kSize / 2, 0, 255, 0);
    expectPixel(pixels1, 0, 0, 0, 0, 255);
    expectPixel(pixels1, kSize / 2, kSize / 2, 255, 255, 0);
}

} // namespace test
