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
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "DriverBase.h"
#endif
#include "Lifetimes.h"
#include "Shader.h"
#include "SharedShaders.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "noop/NoopDriver.h"

#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanCommands.h"
#endif
#include "vulkan/VulkanConstants.h"
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanFencePool.h"
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanPipelineCache.h"
#include "vulkan/VulkanSemaphoreManager.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#endif

#include <private/backend/Driver.h>
#include <private/backend/PlatformFactory.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <backend/platforms/VulkanPlatform.h>
#endif
#include <backend/Program.h>

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <bluevk/BlueVK.h>
#endif

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

// Repeatedly creates, draws with, and destroys distinct constant-color shaders within the pipeline
// cache's TTL window (FVK_MAX_PIPELINE_AGE). Verifies that a newly created program never aliases
// a destroyed program's cached VkPipeline when the driver recycles VkShaderModule handle values.
TEST_F(VulkanPipelineCacheTest, DestroyedProgramDoesNotAliasNewProgramPipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    auto const clearPass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 0.0, 0.0, 0.0, 1.0 });

    struct ColorCase {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        char const* glsl;
    };
    constexpr ColorCase kColors[] = {
        { 255,   0,   0, "vec4(1.0, 0.0, 0.0, 1.0)" },
        {   0, 255,   0, "vec4(0.0, 1.0, 0.0, 1.0)" },
        {   0,   0, 255, "vec4(0.0, 0.0, 1.0, 1.0)" },
        { 255, 255,   0, "vec4(1.0, 1.0, 0.0, 1.0)" },
        {   0, 255, 255, "vec4(0.0, 1.0, 1.0, 1.0)" },
        { 255,   0, 255, "vec4(1.0, 0.0, 1.0, 1.0)" },
        { 255, 128,   0, "vec4(1.0, 128.0 / 255.0, 0.0, 1.0)" },
        { 128, 255,   0, "vec4(128.0 / 255.0, 1.0, 0.0, 1.0)" },
        {   0, 255, 128, "vec4(0.0, 1.0, 128.0 / 255.0, 1.0)" },
        {   0, 128, 255, "vec4(0.0, 128.0 / 255.0, 1.0, 1.0)" },
        { 128,   0, 255, "vec4(128.0 / 255.0, 0.0, 1.0, 1.0)" },
        { 255,   0, 128, "vec4(1.0, 0.0, 128.0 / 255.0, 1.0)" },
    };

    // Keep iteration count below FVK_MAX_PIPELINE_AGE so earlier pipelines remain cached, and use
    // a unique color per iteration so aliasing against any earlier destroyed program is caught.
    constexpr size_t kIterations = sizeof(kColors) / sizeof(kColors[0]);
    for (size_t i = 0; i < kIterations; ++i) {
        ColorCase const& color = kColors[i];
        std::string const fragmentShader =
                std::string("#version 450 core\n"
                            "layout(location = 0) out vec4 fragColor;\n"
                            "void main() { fragColor = ") +
                color.glsl + "; }\n";

        std::vector<uint8_t> pixels;
        bool readDone = false;
        {
            Cleanup localCleanup(api);
            Shader shader(api, localCleanup, ShaderConfig{
                    .vertexShader = kFullscreenVertexShader,
                    .fragmentShader = fragmentShader,
                    .uniforms = {},
            });
            PipelineState ps = getColorWritePipelineState();
            ps.rasterState.culling = CullingMode::NONE;
            shader.addProgramToPipelineState(ps);
            ps.primitiveType = PrimitiveType::TRIANGLES;
            ps.vertexBufferInfo = triangle.getVertexBufferInfo();

            {
                RenderFrame frame(api);
                api.beginRenderPass(rt, clearPass);
                drawScissored(ps, triangle, { 0, 0, kSize, kSize });
                api.endRenderPass();
                queueReadback(rt, pixels, readDone);
                api.commit(swapChain);
            }
            flushAndWait();
            // localCleanup enqueues destroyProgram on scope exit.
        }
        // Flush destroyProgram so the driver releases the program handle before the next iteration.
        flushAndWait();

        ASSERT_TRUE(readDone) << "iteration " << i;
        expectPixel(pixels, kSize / 2, kSize / 2, color.r, color.g, color.b);
    }
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

namespace {

template<typename HandleT>
HandleT makeFakeHandle(uint64_t value) noexcept {
    if constexpr (std::is_pointer_v<HandleT>) {
        return reinterpret_cast<HandleT>(static_cast<uintptr_t>(value));
    } else {
        return static_cast<HandleT>(value);
    }
}

class StubVulkanPlatform final : public VulkanPlatform {
public:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }
    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, { 0, 0 } };
    }
};

// Intercepts the BlueVK function pointers exercised by VulkanProgram and VulkanPipelineCache so
// that destroyed VkShaderModule handle values are deterministically recycled on the next creation.
struct FakeVulkanDispatch {
    static FakeVulkanDispatch* sActive;

    std::vector<VkShaderModule> freeShaderModules;
    uint64_t nextShaderModule = 0x1000;
    uint64_t nextPipeline = 0x2000;
    uint64_t nextFence = 0x3000;
    uint64_t nextSemaphore = 0x4000;
    uint32_t pipelinesCreated = 0;
    uint32_t pipelinesDestroyed = 0;
    uint32_t bindCalls = 0;
    VkPipeline lastBoundPipeline = VK_NULL_HANDLE;
    VkShaderModule lastCreatedVs = VK_NULL_HANDLE;
    VkShaderModule lastCreatedFs = VK_NULL_HANDLE;

    PFN_vkCreateShaderModule origCreateShaderModule = nullptr;
    PFN_vkDestroyShaderModule origDestroyShaderModule = nullptr;
    PFN_vkCreatePipelineCache origCreatePipelineCache = nullptr;
    PFN_vkDestroyPipelineCache origDestroyPipelineCache = nullptr;
    PFN_vkCreateGraphicsPipelines origCreateGraphicsPipelines = nullptr;
    PFN_vkDestroyPipeline origDestroyPipeline = nullptr;
    PFN_vkCmdBindPipeline origCmdBindPipeline = nullptr;
    PFN_vkDestroyRenderPass origDestroyRenderPass = nullptr;
    PFN_vkAllocateCommandBuffers origAllocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer origBeginCommandBuffer = nullptr;
    PFN_vkCreateFence origCreateFence = nullptr;
    PFN_vkDestroyFence origDestroyFence = nullptr;
    PFN_vkResetFences origResetFences = nullptr;
    PFN_vkCreateSemaphore origCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore origDestroySemaphore = nullptr;

    FakeVulkanDispatch() {
        sActive = this;
        origCreateShaderModule = bluevk::vkCreateShaderModule;
        origDestroyShaderModule = bluevk::vkDestroyShaderModule;
        origCreatePipelineCache = bluevk::vkCreatePipelineCache;
        origDestroyPipelineCache = bluevk::vkDestroyPipelineCache;
        origCreateGraphicsPipelines = bluevk::vkCreateGraphicsPipelines;
        origDestroyPipeline = bluevk::vkDestroyPipeline;
        origCmdBindPipeline = bluevk::vkCmdBindPipeline;
        origDestroyRenderPass = bluevk::vkDestroyRenderPass;
        origAllocateCommandBuffers = bluevk::vkAllocateCommandBuffers;
        origBeginCommandBuffer = bluevk::vkBeginCommandBuffer;
        origCreateFence = bluevk::vkCreateFence;
        origDestroyFence = bluevk::vkDestroyFence;
        origResetFences = bluevk::vkResetFences;
        origCreateSemaphore = bluevk::vkCreateSemaphore;
        origDestroySemaphore = bluevk::vkDestroySemaphore;

        bluevk::vkCreateShaderModule = &createShaderModule;
        bluevk::vkDestroyShaderModule = &destroyShaderModule;
        bluevk::vkCreatePipelineCache = &createPipelineCache;
        bluevk::vkDestroyPipelineCache = &destroyPipelineCache;
        bluevk::vkCreateGraphicsPipelines = &createGraphicsPipelines;
        bluevk::vkDestroyPipeline = &destroyPipeline;
        bluevk::vkCmdBindPipeline = &cmdBindPipeline;
        bluevk::vkDestroyRenderPass = &destroyRenderPass;
        bluevk::vkAllocateCommandBuffers = &allocateCommandBuffers;
        bluevk::vkBeginCommandBuffer = &beginCommandBuffer;
        bluevk::vkCreateFence = &createFence;
        bluevk::vkDestroyFence = &destroyFence;
        bluevk::vkResetFences = &resetFences;
        bluevk::vkCreateSemaphore = &createSemaphore;
        bluevk::vkDestroySemaphore = &destroySemaphore;
    }

    ~FakeVulkanDispatch() {
        bluevk::vkCreateShaderModule = origCreateShaderModule;
        bluevk::vkDestroyShaderModule = origDestroyShaderModule;
        bluevk::vkCreatePipelineCache = origCreatePipelineCache;
        bluevk::vkDestroyPipelineCache = origDestroyPipelineCache;
        bluevk::vkCreateGraphicsPipelines = origCreateGraphicsPipelines;
        bluevk::vkDestroyPipeline = origDestroyPipeline;
        bluevk::vkCmdBindPipeline = origCmdBindPipeline;
        bluevk::vkDestroyRenderPass = origDestroyRenderPass;
        bluevk::vkAllocateCommandBuffers = origAllocateCommandBuffers;
        bluevk::vkBeginCommandBuffer = origBeginCommandBuffer;
        bluevk::vkCreateFence = origCreateFence;
        bluevk::vkDestroyFence = origDestroyFence;
        bluevk::vkResetFences = origResetFences;
        bluevk::vkCreateSemaphore = origCreateSemaphore;
        bluevk::vkDestroySemaphore = origDestroySemaphore;
        sActive = nullptr;
    }

    static VkResult VKAPI_CALL createShaderModule(VkDevice, VkShaderModuleCreateInfo const*,
            VkAllocationCallbacks const*, VkShaderModule* outModule) {
        if (!sActive->freeShaderModules.empty()) {
            *outModule = sActive->freeShaderModules.back();
            sActive->freeShaderModules.pop_back();
        } else {
            *outModule = makeFakeHandle<VkShaderModule>(++sActive->nextShaderModule);
        }
        return VK_SUCCESS;
    }

    static void VKAPI_CALL destroyShaderModule(VkDevice, VkShaderModule module,
            VkAllocationCallbacks const*) {
        if (module != VK_NULL_HANDLE) {
            sActive->freeShaderModules.push_back(module);
        }
    }

    static VkResult VKAPI_CALL createPipelineCache(VkDevice, VkPipelineCacheCreateInfo const*,
            VkAllocationCallbacks const*, VkPipelineCache* outCache) {
        *outCache = makeFakeHandle<VkPipelineCache>(0x5001);
        return VK_SUCCESS;
    }

    static void VKAPI_CALL destroyPipelineCache(VkDevice, VkPipelineCache,
            VkAllocationCallbacks const*) {}

    static VkResult VKAPI_CALL createGraphicsPipelines(VkDevice, VkPipelineCache, uint32_t count,
            VkGraphicsPipelineCreateInfo const* createInfos, VkAllocationCallbacks const*,
            VkPipeline* outPipelines) {
        for (uint32_t i = 0; i < count; ++i) {
            sActive->lastCreatedVs = createInfos[i].stageCount > 0 ?
                    createInfos[i].pStages[0].module : VK_NULL_HANDLE;
            sActive->lastCreatedFs = createInfos[i].stageCount > 1 ?
                    createInfos[i].pStages[1].module : VK_NULL_HANDLE;
            outPipelines[i] = makeFakeHandle<VkPipeline>(++sActive->nextPipeline);
            ++sActive->pipelinesCreated;
        }
        return VK_SUCCESS;
    }

    static void VKAPI_CALL destroyPipeline(VkDevice, VkPipeline pipeline,
            VkAllocationCallbacks const*) {
        if (pipeline != VK_NULL_HANDLE) {
            ++sActive->pipelinesDestroyed;
        }
    }

    static void VKAPI_CALL cmdBindPipeline(VkCommandBuffer, VkPipelineBindPoint,
            VkPipeline pipeline) {
        ++sActive->bindCalls;
        sActive->lastBoundPipeline = pipeline;
    }

    static void VKAPI_CALL destroyRenderPass(VkDevice, VkRenderPass,
            VkAllocationCallbacks const*) {}

    static VkResult VKAPI_CALL allocateCommandBuffers(VkDevice,
            VkCommandBufferAllocateInfo const* info, VkCommandBuffer* outBuffers) {
        for (uint32_t i = 0; i < info->commandBufferCount; ++i) {
            outBuffers[i] = makeFakeHandle<VkCommandBuffer>(0x6001 + i);
        }
        return VK_SUCCESS;
    }

    static VkResult VKAPI_CALL beginCommandBuffer(VkCommandBuffer,
            VkCommandBufferBeginInfo const*) {
        return VK_SUCCESS;
    }

    static VkResult VKAPI_CALL createFence(VkDevice, VkFenceCreateInfo const*,
            VkAllocationCallbacks const*, VkFence* outFence) {
        *outFence = makeFakeHandle<VkFence>(++sActive->nextFence);
        return VK_SUCCESS;
    }

    static void VKAPI_CALL destroyFence(VkDevice, VkFence, VkAllocationCallbacks const*) {}

    static VkResult VKAPI_CALL resetFences(VkDevice, uint32_t, VkFence const*) {
        return VK_SUCCESS;
    }

    static VkResult VKAPI_CALL createSemaphore(VkDevice, VkSemaphoreCreateInfo const*,
            VkAllocationCallbacks const*, VkSemaphore* outSemaphore) {
        *outSemaphore = makeFakeHandle<VkSemaphore>(++sActive->nextSemaphore);
        return VK_SUCCESS;
    }

    static void VKAPI_CALL destroySemaphore(VkDevice, VkSemaphore,
            VkAllocationCallbacks const*) {}
};

FakeVulkanDispatch* FakeVulkanDispatch::sActive = nullptr;

Program makeDummyProgram() {
    static constexpr uint32_t kDummySpirv[4] = { 0x07230203u, 0x00010000u, 0u, 1u };
    Program program;
    program.shader(ShaderStage::VERTEX, kDummySpirv, sizeof(kDummySpirv))
            .shader(ShaderStage::FRAGMENT, kDummySpirv, sizeof(kDummySpirv));
    return program;
}

// Owns the VulkanPipelineCache test fixtures and terminates them in VulkanDriver::terminate()
// order even if an ASSERT_* returns early.
struct PipelineCacheUnitEnv {
    FakeVulkanDispatch dispatch;
    std::unique_ptr<DriverBase> driver{ static_cast<DriverBase*>(NoopDriver::create()) };
    StubVulkanPlatform platform;
    VulkanContext context{};
    fvkmemory::ResourceManager resManager{ 1024 * 1024, false, false };
    VulkanFencePool fencePool{ context, VK_NULL_HANDLE, 1 };
    VulkanSemaphoreManager semaphoreManager{ VK_NULL_HANDLE, &resManager };
    std::unique_ptr<VulkanCommandBuffer> cmdBuffer;
    std::unique_ptr<VulkanPipelineCache> cache;

    PipelineCacheUnitEnv() {
        cmdBuffer = std::make_unique<VulkanCommandBuffer>(context, fencePool, VK_NULL_HANDLE,
                VK_NULL_HANDLE, VK_NULL_HANDLE, &semaphoreManager, /*isProtected=*/false);
        cmdBuffer->begin(/*age=*/1);
        cache = std::make_unique<VulkanPipelineCache>(*driver, platform, context);
    }

    ~PipelineCacheUnitEnv() {
        if (cache) {
            cache->terminate();
            cache.reset();
        }
        // Release cmdBuffer (which holds a resource_ptr<VulkanSemaphore> and VulkanCmdFence)
        // before terminating ResourceManager, SemaphoreManager, and FencePool.
        cmdBuffer.reset();
        resManager.gc();
        resManager.terminate();
        semaphoreManager.terminate();
        fencePool.terminate();
    }
};

} // anonymous namespace

// Deterministically simulates a Vulkan driver recycling destroyed VkShaderModule handle values
// within FVK_MAX_PIPELINE_AGE frames. Verifies that neither the pipeline cache map nor the
// currently-bound-pipeline fast path aliases a destroyed program's VkPipeline.
TEST(VulkanPipelineCacheUnitTest, ReusedShaderModuleHandlesDoNotAliasPipeline) {
    PipelineCacheUnitEnv env;
    FakeVulkanDispatch& dispatch = env.dispatch;
    VulkanPipelineCache& cache = *env.cache;
    VulkanCommandBuffer& cmdBuffer = *env.cmdBuffer;

    auto renderPass = fvkmemory::resource_ptr<VulkanRenderPass>::construct(
            &env.resManager, VK_NULL_HANDLE, makeFakeHandle<VkRenderPass>(0x7001), uint64_t(42));
    auto const layout = makeFakeHandle<VkPipelineLayout>(0x8001);

    VulkanPipelineCache::RasterState rasterState = {};
    rasterState.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    rasterState.colorTargetCount = 1;

    auto bindCommonState = [&](fvkmemory::resource_ptr<VulkanProgram> const& program) {
        cache.bindProgram(program);
        cache.bindRenderPass(renderPass, 0);
        cache.bindLayout(layout);
        cache.bindRasterState(rasterState);
        cache.bindStencilState({});
        cache.bindPrimitiveTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        cache.bindVertexArray(nullptr, nullptr, 0);
    };

    VkShaderModule origVs = VK_NULL_HANDLE;
    VkShaderModule origFs = VK_NULL_HANDLE;
    VkPipeline pipelineA = VK_NULL_HANDLE;

    {
        auto progA = fvkmemory::resource_ptr<VulkanProgram>::construct(
                &env.resManager, env.context, VK_NULL_HANDLE, makeDummyProgram());
        origVs = progA->getVertexShader();
        origFs = progA->getFragmentShader();

        bindCommonState(progA);
        cache.bindPipeline(&cmdBuffer);
        ASSERT_EQ(dispatch.pipelinesCreated, 1u);
        ASSERT_EQ(dispatch.bindCalls, 1u);
        pipelineA = dispatch.lastBoundPipeline;
        ASSERT_NE(pipelineA, VK_NULL_HANDLE);
    }

    // Reclaim progA so vkDestroyShaderModule returns its handles to the free list.
    env.resManager.gc();
    ASSERT_EQ(dispatch.freeShaderModules.size(), 2u);

    // Swap the free-list order so progB receives the exact same (vertex, fragment) pair.
    std::swap(dispatch.freeShaderModules[0], dispatch.freeShaderModules[1]);
    auto progB = fvkmemory::resource_ptr<VulkanProgram>::construct(
            &env.resManager, env.context, VK_NULL_HANDLE, makeDummyProgram());
    ASSERT_EQ(progB->getVertexShader(), origVs);
    ASSERT_EQ(progB->getFragmentShader(), origFs);

    // Case 1: Same command buffer (tests mBoundPipeline fast-path comparison).
    bindCommonState(progB);
    cache.bindPipeline(&cmdBuffer);
    EXPECT_EQ(dispatch.pipelinesCreated, 2u);
    EXPECT_EQ(dispatch.bindCalls, 2u);
    EXPECT_EQ(dispatch.lastCreatedVs, origVs);
    EXPECT_EQ(dispatch.lastCreatedFs, origFs);
    VkPipeline const pipelineB = dispatch.lastBoundPipeline;
    EXPECT_NE(pipelineB, pipelineA);

    // Case 2: Redundant bind of live progB on the same command buffer skips vkCmdBindPipeline.
    bindCommonState(progB);
    cache.bindPipeline(&cmdBuffer);
    EXPECT_EQ(dispatch.pipelinesCreated, 2u);
    EXPECT_EQ(dispatch.bindCalls, 2u);

    // Case 3: After resetBoundPipeline(), mPipelines hits progB's cached pipeline and rebinds it.
    cache.resetBoundPipeline();
    bindCommonState(progB);
    cache.bindPipeline(&cmdBuffer);
    EXPECT_EQ(dispatch.pipelinesCreated, 2u);
    EXPECT_EQ(dispatch.bindCalls, 3u);
    EXPECT_EQ(dispatch.lastBoundPipeline, pipelineB);

    // Case 4: Aging out past FVK_MAX_PIPELINE_AGE destroys the orphaned pipelineA while keeping
    // actively-used pipelineB alive.
    for (uint32_t i = 0; i <= FVK_MAX_PIPELINE_AGE + 1; ++i) {
        cache.gc();
        bindCommonState(progB);
        cache.bindPipeline(&cmdBuffer);
    }
    EXPECT_EQ(dispatch.pipelinesDestroyed, 1u);
    EXPECT_EQ(dispatch.pipelinesCreated, 2u);
    EXPECT_EQ(dispatch.lastBoundPipeline, pipelineB);
}

#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

} // namespace test
