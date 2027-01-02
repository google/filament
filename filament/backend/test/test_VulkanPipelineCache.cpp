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

#include "vulkan/VulkanConstants.h"
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanPipelineCache.h"
#endif

#include <private/backend/Driver.h>
#include <private/backend/PlatformFactory.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>

#include <private/utils/FeatureFlagManager.h>

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
struct VulkanPipelineCacheTestPeer {
    static bool hasCompilerThread(Driver& driver) {
        return static_cast<VulkanDriver&>(driver).mPipelineCache.mCompilerThreadPoolInitialized;
    }
};
#endif

namespace {

// What an application backs with a file: one value, whatever the key. Shared with the Platform's
// callbacks so it outlives the driver, which may still write to it from terminate().
struct BlobStore {
    std::mutex lock;
    std::condition_variable inserted;
    std::vector<uint8_t> value;
    int inserts = 0;
    int retrieves = 0;

    // The backend saves from its compiler thread, so a test waits for the write.
    bool waitForInsert() {
        std::unique_lock guard(lock);
        return inserted.wait_for(guard, std::chrono::seconds(10), [this] { return inserts > 0; });
    }

    static void attach(std::shared_ptr<BlobStore> const& store, Platform& platform) {
        platform.setBlobFunc(
                [store](void const*, size_t, void const* value, size_t size) {
                    std::lock_guard const guard(store->lock);
                    auto const* bytes = static_cast<uint8_t const*>(value);
                    store->value.assign(bytes, bytes + size);
                    store->inserts++;
                    store->inserted.notify_all();
                },
                [store](void const*, size_t, void* value, size_t size) -> size_t {
                    std::lock_guard const guard(store->lock);
                    store->retrieves++;
                    if (!store->value.empty() && store->value.size() <= size) {
                        std::memcpy(value, store->value.data(), store->value.size());
                    }
                    return store->value.size();
                });
    }
};

// Flush events without a new pipeline before the backend writes its cache (gc() runs once per
// frame), with some margin.
constexpr int SETTLE_FRAMES = 130;

// VkPipelineCacheHeaderVersionOne, without depending on the Vulkan headers: 32 bytes, with
// pipelineCacheUUID at offset 16.
constexpr size_t CACHE_HEADER_SIZE = 32;
constexpr size_t CACHE_UUID_OFFSET = 16;

// Fullscreen triangle covering the entire [-1, 1] viewport; scissor rects select drawn quadrants.
std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

} // namespace

class VulkanPipelineCacheTest : public BackendTest {
protected:
    static constexpr uint32_t kSize = 64;

    VulkanPipelineCacheTest() = default;
    explicit VulkanPipelineCacheTest(Platform::DriverConfig const& config) : BackendTest(config) {}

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

    PipelineState makeGreenPipeline(Shader const& shader, TrianglePrimitive const& triangle) const {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    void drawScissored(PipelineState const& ps, TrianglePrimitive const& triangle,
            Viewport const& scissor) {
        DriverApi& api = getDriverApi();
        api.scissor(scissor);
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
    // Draws one triangle, which creates a pipeline, then enough empty frames for the backend to
    // consider pipeline creation settled.
    void drawThenSettle() {
        auto& api = getDriverApi();
        auto swapChain = addCleanup(createSwapChain());
        api.makeCurrent(swapChain, swapChain);
        RenderTargetHandle renderTarget = addCleanup(api.createDefaultRenderTarget());

        Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
                .mVertexType = VertexShaderType::Simple,
                .mFragmentType = FragmentShaderType::SolidColored,
                .mUniformType = ShaderUniformType::Simple,
        });
        TrianglePrimitive triangle(api);

        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport = getFullViewport();
        PipelineState ps = getColorWritePipelineState();
        shader.addProgramToPipelineState(ps);

        auto ubuffer = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
                BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
        shader.uploadUniform(api, ubuffer, SimpleMaterialParams{
                .color = float4(1, 0, 0, 1),
                .scaleMinusOne = float4(0, 0, -0.5, 0),
                .offset = float4(0, 0, 0, 0),
        });
        shader.bindUniform<SimpleMaterialParams>(api, ubuffer);

        {
            RenderFrame frame(api);
            api.beginRenderPass(renderTarget, params);
            ps.primitiveType = PrimitiveType::TRIANGLES;
            ps.vertexBufferInfo = triangle.getVertexBufferInfo();
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        for (int i = 0; i < SETTLE_FRAMES; i++) {
            RenderFrame frame(api);
        }
        flushAndWait();
    }

    // A second Vulkan driver, created after its blob functions are set: the cache is read when
    // the driver is created, so it cannot be tested on the fixture's own driver.
    static void createAndTerminateDriver(std::shared_ptr<BlobStore> const& store) {
        filament::backend::Backend backend = filament::backend::Backend::VULKAN;
        Platform* platform = PlatformFactory::create(&backend);
        ASSERT_NE(platform, nullptr);
        BlobStore::attach(store, *platform);
        Driver* driver = platform->createDriver(nullptr, getDriverConfig());
        ASSERT_NE(driver, nullptr);
        driver->terminate();
        delete driver;
        delete platform;
    }
};

TEST_F(VulkanPipelineCacheTest, SavesOncePipelineCreationSettles) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto store = std::make_shared<BlobStore>();
    BlobStore::attach(store, *getPlatform());
    drawThenSettle();
    ASSERT_TRUE(store->waitForInsert());

    std::lock_guard const guard(store->lock);
    EXPECT_EQ(store->inserts, 1);
    EXPECT_FALSE(store->value.empty());
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
// Prewarming also needs the thread.
class VulkanPipelineCacheWithoutPrewarmingTest : public VulkanPipelineCacheTest {
protected:
    VulkanPipelineCacheWithoutPrewarmingTest() : VulkanPipelineCacheTest(makeConfig()) {}

private:
    static Platform::DriverConfig makeConfig() {
        static utils::FeatureFlagManager flags;
        flags.features.backend.vulkan.enable_pipeline_cache_prewarming = false;
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &flags;
        return config;
    }
};

// Most applications don't have blob functions, so they must not pay for a thread. The functions can
// still be set at any time.
TEST_F(VulkanPipelineCacheWithoutPrewarmingTest, OnlyCreatesThreadToSave) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    using Peer = VulkanPipelineCacheTestPeer;
    EXPECT_FALSE(Peer::hasCompilerThread(getDriver()));
    drawThenSettle();
    EXPECT_FALSE(Peer::hasCompilerThread(getDriver()));

    // The pipelines that were created before are saved by the next frame.
    auto store = std::make_shared<BlobStore>();
    BlobStore::attach(store, *getPlatform());
    {
        RenderFrame frame(getDriverApi());
    }
    flushAndWait();
    EXPECT_TRUE(Peer::hasCompilerThread(getDriver()));
    ASSERT_TRUE(store->waitForInsert());

    // Nothing changed since then, so there is nothing more to save.
    for (int i = 0; i < SETTLE_FRAMES; i++) {
        RenderFrame frame(getDriverApi());
    }
    flushAndWait();
    std::lock_guard const guard(store->lock);
    EXPECT_EQ(store->inserts, 1);
    EXPECT_FALSE(store->value.empty());
}
#endif

TEST_F(VulkanPipelineCacheTest, LoadsWhatItSaved) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto saved = std::make_shared<BlobStore>();
    BlobStore::attach(saved, *getPlatform());
    drawThenSettle();
    ASSERT_TRUE(saved->waitForInsert());
    std::vector<uint8_t> bytes;
    {
        std::lock_guard const guard(saved->lock);
        ASSERT_FALSE(saved->value.empty());
        bytes = saved->value;
    }

    auto loaded = std::make_shared<BlobStore>();
    loaded->value = bytes;
    createAndTerminateDriver(loaded);

    // The new driver read the cache and created no pipeline, so its terminate() wrote nothing.
    std::lock_guard const guard(loaded->lock);
    EXPECT_GE(loaded->retrieves, 1);
    EXPECT_EQ(loaded->inserts, 0);
    EXPECT_EQ(loaded->value, bytes);
}

TEST_F(VulkanPipelineCacheTest, IgnoresDataFromSomewhereElse) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    // Not a pipeline cache at all: the engine must still come up.
    auto store = std::make_shared<BlobStore>();
    store->value.assign(256, uint8_t(0xAB));
    createAndTerminateDriver(store);

    std::lock_guard const guard(store->lock);
    EXPECT_GE(store->retrieves, 1);
}

TEST_F(VulkanPipelineCacheTest, IgnoresCacheFromAnotherDevice) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    // A real cache whose pipelineCacheUUID no longer matches, as after a driver update: rejected
    // before it reaches the driver, which may not ignore it as the spec requires.
    auto saved = std::make_shared<BlobStore>();
    BlobStore::attach(saved, *getPlatform());
    drawThenSettle();
    ASSERT_TRUE(saved->waitForInsert());
    std::vector<uint8_t> stale;
    {
        std::lock_guard const guard(saved->lock);
        ASSERT_GE(saved->value.size(), CACHE_HEADER_SIZE);
        stale = saved->value;
    }
    stale[CACHE_UUID_OFFSET] ^= 0xFF;

    auto store = std::make_shared<BlobStore>();
    store->value = stale;
    createAndTerminateDriver(store);

    std::lock_guard const guard(store->lock);
    EXPECT_GE(store->retrieves, 1);
}

// Draws with identical shader and pipeline state across a CLEAR pass and a subsequent LOAD pass on
// the same render target and command buffer. Verifies pipeline reuse across distinct, compatible
// render passes and that skipping redundant vkCmdBindPipeline produces valid output.
TEST_F(VulkanPipelineCacheTest, CompatibleRenderPassesReusePipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makeGreenPipeline(shader, triangle);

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
        drawScissored(ps, triangle, { 0, 0, 20, kSize });
        api.endRenderPass();

        api.beginRenderPass(rt, loadPass);
        drawScissored(ps, triangle, { 44, 0, 20, kSize });
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 10, kSize / 2, 0, 255, 0);
    expectPixel(pixels, kSize / 2, kSize / 2, 255, 0, 0);
    expectPixel(pixels, 54, kSize / 2, 0, 255, 0);
}

// Compiles and caches a pipeline under a CLEAR pass, runs enough LOAD-only frames to evict the
// CLEAR VkRenderPass while keeping the VkPipeline hot, then draws again under LOAD and a recreated
// CLEAR pass. Verifies cached VkPipelines remain valid after their creation VkRenderPass is freed.
TEST_F(VulkanPipelineCacheTest, RenderPassEvictionDoesNotBreakCachedPipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makeGreenPipeline(shader, triangle);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const loadPass = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::NONE);

    // Frame 0: creates the CLEAR VkRenderPass and compiles the VkPipeline against it.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, clearPass);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();
        api.commit(swapChain);
    }

    // Age out the CLEAR VkRenderPass while keeping the VkPipeline hot via LOAD draws.
    for (uint32_t i = 0; i < FVK_MAX_COMMAND_BUFFERS + 4; ++i) {
        RenderFrame frame(api);
        api.beginRenderPass(rt, loadPass);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();
        api.commit(swapChain);
    }

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(rt, loadPass);
        drawScissored(ps, triangle, { int32_t(kSize / 2), 0, kSize / 2, kSize });
        api.endRenderPass();

        clearPass.clearColor = { 0.0, 0.0, 1.0, 1.0 };
        api.beginRenderPass(rt, clearPass);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, kSize / 4, kSize / 2, 0, 255, 0);
    expectPixel(pixels, 3 * kSize / 4, kSize / 2, 0, 0, 255);
}

// Draws with identical shader and pipeline state into a color-only RT and then an incompatible
// color+depth RT on the same command buffer (where compatibleRenderPassHash is the only differing
// PipelineKey field). Verifies incompatible render passes do not alias cached or bound pipelines.
TEST_F(VulkanPipelineCacheTest, IncompatibleRenderPassesDoNotAliasPipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);
    PipelineState const ps = makeGreenPipeline(shader, triangle);

    auto colorOnlyTex = createColorTexture();
    auto colorOnlyRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorOnlyTex }}, {}, {}));

    auto colorDepthTex = createColorTexture();
    auto depthTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::DEPTH32F, 1, kSize, kSize, 1, TextureUsage::DEPTH_ATTACHMENT));
    auto colorDepthRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
            {{ colorDepthTex }}, { depthTex }, {}));

    auto const clearColorOnly = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });
    auto const clearColorDepth = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH,
            { 0.0, 0.0, 1.0, 1.0 });

    std::vector<uint8_t> pixelsColorOnly;
    std::vector<uint8_t> pixelsColorDepth;
    bool readDone0 = false;
    bool readDone1 = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(colorOnlyRt, clearColorOnly);
        drawScissored(ps, triangle, { 0, 0, kSize / 2, kSize });
        api.endRenderPass();

        api.beginRenderPass(colorDepthRt, clearColorDepth);
        drawScissored(ps, triangle, { int32_t(kSize / 2), 0, kSize / 2, kSize });
        api.endRenderPass();

        queueReadback(colorOnlyRt, pixelsColorOnly, readDone0);
        queueReadback(colorDepthRt, pixelsColorDepth, readDone1);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone0);
    ASSERT_TRUE(readDone1);
    expectPixel(pixelsColorOnly, kSize / 4, kSize / 2, 0, 255, 0);
    expectPixel(pixelsColorOnly, 3 * kSize / 4, kSize / 2, 255, 0, 0);
    expectPixel(pixelsColorDepth, kSize / 4, kSize / 2, 0, 0, 255);
    expectPixel(pixelsColorDepth, 3 * kSize / 4, kSize / 2, 0, 255, 0);
}

} // namespace test
