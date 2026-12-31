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
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanPipelineCache.h"
#endif

#include <private/backend/Driver.h>
#include <private/backend/PlatformFactory.h>

#include <backend/BufferDescriptor.h>
#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <bluevk/BlueVK.h>
#endif

#include <private/utils/FeatureFlagManager.h>
#include <utils/compiler.h>
#include <utils/Condition.h>
#include <utils/Mutex.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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

std::string const kDirectPositionVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
layout(location = 0) out vec4 vColor;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
    vColor = vec4(0.0, 1.0, mesh_position.z, 1.0);
}
)");

std::string const kVaryingColorFragmentShader(R"(#version 450 core
layout(location = 0) in vec4 vColor;
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vColor;
}
)");

std::string const kAttributelessVertexShader(R"(#version 450 core
void main() {
    const vec2 positions[3] = vec2[3](
        vec2(-1.0, -1.0),
        vec2( 3.0, -1.0),
        vec2(-1.0,  3.0)
    );
    gl_Position = vec4(positions[gl_VertexIndex], 0.0, 1.0);
}
)");

std::string const kBlueFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 0.0, 1.0, 1.0);
}
)");

BufferDescriptor makeTestBufferDescriptor(void const* src, size_t numBytes) {
    void* copy = std::malloc(numBytes);
    std::memcpy(copy, src, numBytes);
    return BufferDescriptor(copy, numBytes, [](void* buffer, size_t, void*) { std::free(buffer); });
}

} // namespace

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
struct VulkanPipelineCacheTestPeer {
    static constexpr size_t pipelineKeySize() noexcept {
        return sizeof(VulkanPipelineCache::PipelineKey);
    }

    static constexpr size_t vertexBufferInfoSize() noexcept {
        return sizeof(VulkanVertexBufferInfo);
    }

    static size_t pipelineCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mPipelines.size();
    }

    static uint32_t pipelinesCreated(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mPipelinesCreated.load(std::memory_order_acquire);
    }

    static size_t vertexInputEntryCount(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mVertexInputEntries.size();
    }

    static size_t dynamicVertexInputEntryCount(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mDynamicVertexInputEntries.size();
    }

    static bool hasVertexInputDynamicState(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mHasVertexInputDynamicState;
    }

    static bool shouldUsePrewarming(VulkanDriver const& driver) noexcept {
        return driver.mContext.shouldUsePipelineCachePrewarming();
    }

    static Handle<HwVertexBufferInfo> lastCachedVbiHandle(VulkanDriver const& driver) noexcept {
        return driver.mLastVertexBufferInfo.handle;
    }

    static uint32_t getVertexInputId(VulkanDriver& driver,
            Handle<HwVertexBufferInfo> vbih) noexcept {
        auto vbi = fvkmemory::resource_ptr<VulkanVertexBufferInfo>::cast(
                &driver.mResourceManager, vbih);
        return vbi->getVertexInputId();
    }

    static uint32_t registerVertexInput(VulkanDriver& driver,
            VkVertexInputAttributeDescription const* attribDesc, uint32_t attribCount,
            VkVertexInputBindingDescription const* bufferDesc, uint32_t bindingCount) {
        return driver.mPipelineCache.registerVertexInput(
                attribDesc, attribCount, bufferDesc, bindingCount);
    }

    static PipelineCacheEvictionPolicy setEvictionPolicy(
            VulkanDriver& driver, PipelineCacheEvictionPolicy policy) noexcept {
        PipelineCacheEvictionPolicy const prev = driver.mContext.mPipelineCacheEvictionPolicy;
        driver.mContext.mPipelineCacheEvictionPolicy = policy;
        return prev;
    }

    static void setPipelineLastUsedByVertexInputId(
            VulkanDriver& driver, uint32_t vertexInputId, uint64_t lastUsed) noexcept {
        for (auto iter = driver.mPipelineCache.mPipelines.begin();
                iter != driver.mPipelineCache.mPipelines.end(); ++iter) {
            if (iter->first.vertexInputId == vertexInputId) {
                iter.value().lastUsed = lastUsed;
            }
        }
    }

    static bool hasPipelineWithVertexInputId(
            VulkanDriver const& driver, uint32_t vertexInputId) noexcept {
        for (auto const& [key, entry] : driver.mPipelineCache.mPipelines) {
            if (key.vertexInputId == vertexInputId) {
                return true;
            }
        }
        return false;
    }

    static void setPipelineCacheCurrentTime(VulkanDriver& driver, uint64_t currentTime) noexcept {
        driver.mPipelineCache.mCurrentTime = currentTime;
    }

    static void runPipelineCacheGc(VulkanDriver& driver) noexcept {
        driver.mPipelineCache.gc();
    }
};
#endif

class VulkanPipelineCacheTest : public BackendTest {
protected:
    VulkanPipelineCacheTest() = default;
    explicit VulkanPipelineCacheTest(Platform::DriverConfig const& driverConfig)
            : BackendTest(driverConfig) {}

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

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

TEST_F(VulkanPipelineCacheTest, VertexInputRegistryDeduplicationAndFiltering) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    static_assert(VulkanPipelineCacheTestPeer::pipelineKeySize() == 72);
    static_assert(VulkanPipelineCacheTestPeer::vertexBufferInfoSize() <= 160);

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    // Static path must not allocate VkVertexInput*2EXT dynamic entries.
    ASSERT_FALSE(VulkanPipelineCacheTestPeer::hasVertexInputDynamicState(vkDriver));
    EXPECT_EQ(VulkanPipelineCacheTestPeer::dynamicVertexInputEntryCount(vkDriver), 0u);

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kDirectPositionVertexShader,
            .fragmentShader = kVaryingColorFragmentShader,
            .uniforms = {},
    });

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    static constexpr float2 kVertsFloat2[3] = {
        { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f },
    };
    static constexpr float4 kVertsStride16Float2[3] = {
        { -1.0f, -1.0f, 99.0f, 99.0f },
        {  3.0f, -1.0f, 99.0f, 99.0f },
        { -1.0f,  3.0f, 99.0f, 99.0f },
    };
    static constexpr float4 kVertsFloat4[3] = {
        { -1.0f, -1.0f, 1.0f, 1.0f },
        {  3.0f, -1.0f, 1.0f, 1.0f },
        { -1.0f,  3.0f, 1.0f, 1.0f },
    };
    static constexpr uint16_t kIndices[3] = { 0, 1, 2 };

    auto ib = addCleanup(api.createIndexBuffer(ElementType::USHORT, 3, BufferUsage::STATIC));
    api.updateIndexBuffer(ib, makeTestBufferDescriptor(kIndices, sizeof(kIndices)), 0);

    AttributeArray attrsFloat2Stride8 = {};
    attrsFloat2Stride8[0] = {
        .offset = 0, .stride = sizeof(float2), .buffer = 0, .type = ElementType::FLOAT2, .flags = 0,
    };
    AttributeArray attrsFloat2Stride16 = {};
    attrsFloat2Stride16[0] = {
        .offset = 0, .stride = sizeof(float4), .buffer = 0, .type = ElementType::FLOAT2, .flags = 0,
    };
    AttributeArray attrsFloat4Stride16 = {};
    attrsFloat4Stride16[0] = {
        .offset = 0, .stride = sizeof(float4), .buffer = 0, .type = ElementType::FLOAT4, .flags = 0,
    };

    auto vbiA1 = addCleanup(api.createVertexBufferInfo(1, 1, attrsFloat2Stride8));
    auto vbiA2 = addCleanup(api.createVertexBufferInfo(1, 1, attrsFloat2Stride8));
    auto vbiStride16 = addCleanup(api.createVertexBufferInfo(1, 1, attrsFloat2Stride16));
    auto vbiFloat4 = addCleanup(api.createVertexBufferInfo(1, 1, attrsFloat4Stride16));

    auto makePrimitive = [&](Handle<HwVertexBufferInfo> vbi, void const* data, size_t size) {
        auto vbo = addCleanup(api.createBufferObject(
                size, BufferObjectBinding::VERTEX, BufferUsage::STATIC));
        api.updateBufferObject(vbo, makeTestBufferDescriptor(data, size), 0);
        auto vb = addCleanup(api.createVertexBuffer(3, vbi));
        api.setVertexBufferObject(vb, 0, vbo);
        return addCleanup(api.createRenderPrimitive(vb, ib, PrimitiveType::TRIANGLES));
    };

    auto rpA1 = makePrimitive(vbiA1, kVertsFloat2, sizeof(kVertsFloat2));
    auto rpA2 = makePrimitive(vbiA2, kVertsFloat2, sizeof(kVertsFloat2));
    auto rpStride16 = makePrimitive(vbiStride16, kVertsStride16Float2, sizeof(kVertsStride16Float2));
    auto rpFloat4 = makePrimitive(vbiFloat4, kVertsFloat4, sizeof(kVertsFloat4));
    flushAndWait();

    uint32_t const idA1 = VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbiA1);
    uint32_t const idA2 = VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbiA2);
    uint32_t const idStride16 =
            VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbiStride16);
    uint32_t const idFloat4 = VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbiFloat4);

    EXPECT_GT(idA1, 0u);
    EXPECT_EQ(idA1, idA2);
    EXPECT_NE(idA1, idStride16);
    EXPECT_NE(idA1, idFloat4);
    EXPECT_NE(idStride16, idFloat4);

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;

    auto const pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    size_t const pipelinesBefore = VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver);

    // Draw with vbiA1 and vbiA2: both must share a single cached VkPipeline.
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);

        ps.vertexBufferInfo = vbiA1;
        api.scissor({ 0, 0, 16, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpA1);
        api.draw2(0, 3, 1);

        ps.vertexBufferInfo = vbiA2;
        api.scissor({ 16, 0, 16, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpA2);
        api.draw2(0, 3, 1);

        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();
    EXPECT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), pipelinesBefore + 1);

    // Now draw with distinct stride and distinct format: each must create its own VkPipeline.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);

        ps.vertexBufferInfo = vbiA1;
        api.scissor({ 0, 0, 16, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpA1);
        api.draw2(0, 3, 1);

        ps.vertexBufferInfo = vbiStride16;
        api.scissor({ 16, 0, 16, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpStride16);
        api.draw2(0, 3, 1);

        ps.vertexBufferInfo = vbiFloat4;
        api.scissor({ 32, 0, 32, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpFloat4);
        api.draw2(0, 3, 1);

        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), pipelinesBefore + 3);
    ASSERT_TRUE(readDone);
    expectPixel(pixels, 8, kSize / 2, 0, 255, 0);
    expectPixel(pixels, 24, kSize / 2, 0, 255, 0);
    expectPixel(pixels, 48, kSize / 2, 0, 255, 255);

    // Verify direct registerVertexInput() filtering parity (format==0, stride==0, empty) and
    // differentiation on offset and inputRate.
    EXPECT_EQ(VulkanPipelineCacheTestPeer::registerVertexInput(vkDriver, nullptr, 0, nullptr, 0),
            0u);

    VkVertexInputAttributeDescription const zeroAttr = {
        .location = 0, .binding = 0, .format = VK_FORMAT_UNDEFINED, .offset = 0,
    };
    VkVertexInputBindingDescription const zeroBind = {
        .binding = 0, .stride = 0, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    EXPECT_EQ(VulkanPipelineCacheTestPeer::registerVertexInput(
                      vkDriver, &zeroAttr, 1, &zeroBind, 1),
            0u);

    VkVertexInputAttributeDescription const compactAttr = {
        .location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 4,
    };
    VkVertexInputBindingDescription const compactBind = {
        .binding = 0, .stride = 12, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkVertexInputAttributeDescription const sparseAttrs[2] = { zeroAttr, compactAttr };
    VkVertexInputBindingDescription const sparseBinds[2] = { compactBind, zeroBind };

    uint32_t const compactId = VulkanPipelineCacheTestPeer::registerVertexInput(
            vkDriver, &compactAttr, 1, &compactBind, 1);
    uint32_t const sparseId = VulkanPipelineCacheTestPeer::registerVertexInput(
            vkDriver, sparseAttrs, 2, sparseBinds, 2);
    EXPECT_GT(compactId, 0u);
    EXPECT_EQ(compactId, sparseId);

    VkVertexInputAttributeDescription diffOffsetAttr = compactAttr;
    diffOffsetAttr.offset = 8;
    uint32_t const diffOffsetId = VulkanPipelineCacheTestPeer::registerVertexInput(
            vkDriver, &diffOffsetAttr, 1, &compactBind, 1);
    EXPECT_NE(compactId, diffOffsetId);

    VkVertexInputBindingDescription diffRateBind = compactBind;
    diffRateBind.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    uint32_t const diffRateId = VulkanPipelineCacheTestPeer::registerVertexInput(
            vkDriver, &compactAttr, 1, &diffRateBind, 1);
    EXPECT_NE(compactId, diffRateId);
}

TEST_F(VulkanPipelineCacheTest, DestroyAndRecreateVertexBufferInfoDoesNotAliasPipeline) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kDirectPositionVertexShader,
            .fragmentShader = kVaryingColorFragmentShader,
            .uniforms = {},
    });
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));

    static constexpr float2 kVertsStride8[3] = {
        { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f },
    };
    // Stride-16 layout with bogus offscreen coordinates in bytes [8..15]; aliasing the stride-8
    // pipeline would read the bogus coordinates for vertices 1 and 2 and fail to cover the target.
    static constexpr float4 kVertsStride16[3] = {
        { -1.0f, -1.0f, 100.0f, 100.0f },
        {  3.0f, -1.0f, 100.0f, 100.0f },
        { -1.0f,  3.0f, 100.0f, 100.0f },
    };
    static constexpr uint16_t kIndices[3] = { 0, 1, 2 };
    auto ib = addCleanup(api.createIndexBuffer(ElementType::USHORT, 3, BufferUsage::STATIC));
    api.updateIndexBuffer(ib, makeTestBufferDescriptor(kIndices, sizeof(kIndices)), 0);

    AttributeArray attrsStride8 = {};
    attrsStride8[0] = {
        .offset = 0, .stride = sizeof(float2), .buffer = 0, .type = ElementType::FLOAT2, .flags = 0,
    };
    AttributeArray attrsStride16 = {};
    attrsStride16[0] = {
        .offset = 0, .stride = sizeof(float4), .buffer = 0, .type = ElementType::FLOAT2, .flags = 0,
    };

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;

    auto const pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    // Frame 1: create vbi1 (stride 8), draw, then destroy it.
    auto vbo1 = addCleanup(api.createBufferObject(
            sizeof(kVertsStride8), BufferObjectBinding::VERTEX, BufferUsage::STATIC));
    api.updateBufferObject(vbo1, makeTestBufferDescriptor(kVertsStride8, sizeof(kVertsStride8)), 0);
    auto vbi1 = api.createVertexBufferInfo(1, 1, attrsStride8);
    auto vb1 = api.createVertexBuffer(3, vbi1);
    api.setVertexBufferObject(vb1, 0, vbo1);
    auto rp1 = api.createRenderPrimitive(vb1, ib, PrimitiveType::TRIANGLES);
    flushAndWait();

    uint32_t const id1 = VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbi1);
    size_t const pipelinesBefore = VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver);

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);
        ps.vertexBufferInfo = vbi1;
        api.scissor({ 0, 0, kSize, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rp1);
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();
    EXPECT_EQ(VulkanPipelineCacheTestPeer::lastCachedVbiHandle(vkDriver), vbi1);
    EXPECT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), pipelinesBefore + 1);

    // Destroy vbi1: must invalidate VulkanDriver's cached VBI handle.
    api.destroyRenderPrimitive(rp1);
    api.destroyVertexBuffer(vb1);
    api.destroyVertexBufferInfo(vbi1);
    flushAndWait();
    EXPECT_FALSE(bool(VulkanPipelineCacheTestPeer::lastCachedVbiHandle(vkDriver)));

    // Frame 2: create vbi2 (stride 16) and verify it does NOT alias vbi1's pipeline.
    auto vbo2 = addCleanup(api.createBufferObject(
            sizeof(kVertsStride16), BufferObjectBinding::VERTEX, BufferUsage::STATIC));
    api.updateBufferObject(
            vbo2, makeTestBufferDescriptor(kVertsStride16, sizeof(kVertsStride16)), 0);
    auto vbi2 = addCleanup(api.createVertexBufferInfo(1, 1, attrsStride16));
    auto vb2 = addCleanup(api.createVertexBuffer(3, vbi2));
    api.setVertexBufferObject(vb2, 0, vbo2);
    auto rp2 = addCleanup(api.createRenderPrimitive(vb2, ib, PrimitiveType::TRIANGLES));
    flushAndWait();

    uint32_t const id2 = VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbi2);
    EXPECT_NE(id1, id2);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);
        ps.vertexBufferInfo = vbi2;
        api.scissor({ 0, 0, kSize, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rp2);
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), pipelinesBefore + 2);
    ASSERT_TRUE(readDone);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);

    // Frame 3: recreate a handle with vbi1's original layout -> reuses id1 and its cached pipeline.
    auto vbi3 = addCleanup(api.createVertexBufferInfo(1, 1, attrsStride8));
    auto vb3 = addCleanup(api.createVertexBuffer(3, vbi3));
    api.setVertexBufferObject(vb3, 0, vbo1);
    auto rp3 = addCleanup(api.createRenderPrimitive(vb3, ib, PrimitiveType::TRIANGLES));
    flushAndWait();
    EXPECT_EQ(VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbi3), id1);

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);
        ps.vertexBufferInfo = vbi3;
        api.scissor({ 0, 0, kSize, kSize });
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rp3);
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();
    EXPECT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), pipelinesBefore + 2);
}

TEST_F(VulkanPipelineCacheTest, AttributedAndAttributelessTransitionsStatic) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    ASSERT_FALSE(VulkanPipelineCacheTestPeer::hasVertexInputDynamicState(vkDriver));

    Shader attributedShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader attributelessShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kAttributelessVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });

    TrianglePrimitive triangle(api);
    auto emptyVbi = addCleanup(api.createVertexBufferInfo(0, 0, {}));
    flushAndWait();
    EXPECT_EQ(VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, emptyVbi), 0u);

    PipelineState const psAttributed = makeGreenPipeline(attributedShader, triangle);
    PipelineState psAttributeless = getColorWritePipelineState();
    psAttributeless.rasterState.culling = CullingMode::NONE;
    attributelessShader.addProgramToPipelineState(psAttributeless);
    psAttributeless.primitiveType = PrimitiveType::TRIANGLES;
    psAttributeless.vertexBufferInfo = emptyVbi;

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));
    auto const pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);

        // Band 0: attributed (GREEN)
        drawScissored(psAttributed, triangle, { 0, 0, 20, kSize });

        // Band 1: attribute-less procedural (BLUE)
        api.scissor({ 22, 0, 20, kSize });
        api.bindPipeline(psAttributeless);
        api.drawArrays(0, 3, 1);

        // Band 2: back to attributed (GREEN)
        drawScissored(psAttributed, triangle, { 44, 0, 20, kSize });

        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 10, kSize / 2, 0, 255, 0);
    expectPixel(pixels, 32, kSize / 2, 0, 0, 255);
    expectPixel(pixels, 54, kSize / 2, 0, 255, 0);
}

namespace {

struct RecordedSetVertexInput {
    uint32_t bindingCount;
    bool bindingsNull;
    uint32_t attributeCount;
    bool attributesNull;
};

struct ScopedSetVertexInputHook {
    static inline PFN_vkCmdSetVertexInputEXT sOriginal = nullptr;
    static inline utils::Mutex sMutex;
    static inline std::vector<RecordedSetVertexInput> sCalls UTILS_GUARDED_BY(sMutex);

    static VKAPI_ATTR void VKAPI_CALL hook(VkCommandBuffer commandBuffer,
            uint32_t vertexBindingDescriptionCount,
            VkVertexInputBindingDescription2EXT const* pVertexBindingDescriptions,
            uint32_t vertexAttributeDescriptionCount,
            VkVertexInputAttributeDescription2EXT const* pVertexAttributeDescriptions) {
        {
            utils::LockGuard const guard(sMutex);
            sCalls.push_back({
                .bindingCount = vertexBindingDescriptionCount,
                .bindingsNull = (pVertexBindingDescriptions == nullptr),
                .attributeCount = vertexAttributeDescriptionCount,
                .attributesNull = (pVertexAttributeDescriptions == nullptr),
            });
        }
        sOriginal(commandBuffer, vertexBindingDescriptionCount, pVertexBindingDescriptions,
                vertexAttributeDescriptionCount, pVertexAttributeDescriptions);
    }

    ScopedSetVertexInputHook() {
        clear();
        sOriginal = bluevk::vkCmdSetVertexInputEXT;
        bluevk::vkCmdSetVertexInputEXT = &hook;
    }

    ~ScopedSetVertexInputHook() {
        bluevk::vkCmdSetVertexInputEXT = sOriginal;
        sOriginal = nullptr;
    }

    static void clear() {
        utils::LockGuard const guard(sMutex);
        sCalls.clear();
    }

    static std::vector<RecordedSetVertexInput> snapshot() {
        utils::LockGuard const guard(sMutex);
        return sCalls;
    }
};

} // namespace

class VulkanPipelineCacheDynamicStateTest : public VulkanPipelineCacheTest {
protected:
    VulkanPipelineCacheDynamicStateTest() : VulkanPipelineCacheTest(makeDriverConfig()) {}

    static Platform::DriverConfig makeDriverConfig() {
        static utils::FeatureFlagManager featureFlags = [] {
            utils::FeatureFlagManager flags;
            flags.features.backend.vulkan.enable_pipeline_dynamic_state = true;
            return flags;
        }();
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &featureFlags;
        return config;
    }
};

TEST_F(VulkanPipelineCacheDynamicStateTest, AttributedAndAttributelessTransitionsDynamic) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    if (!VulkanPipelineCacheTestPeer::hasVertexInputDynamicState(vkDriver)) {
        GTEST_SKIP() << "VK_EXT_vertex_input_dynamic_state not supported on this device";
    }

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();

    Shader attributedShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kGreenFragmentShader,
            .uniforms = {},
    });
    Shader attributelessShader(api, *mCleanup, ShaderConfig{
            .vertexShader = kAttributelessVertexShader,
            .fragmentShader = kBlueFragmentShader,
            .uniforms = {},
    });

    TrianglePrimitive triangle(api);
    auto emptyVbi = addCleanup(api.createVertexBufferInfo(0, 0, {}));
    flushAndWait();

    EXPECT_EQ(VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, emptyVbi), 0u);
    EXPECT_EQ(VulkanPipelineCacheTestPeer::dynamicVertexInputEntryCount(vkDriver),
            VulkanPipelineCacheTestPeer::vertexInputEntryCount(vkDriver));

    PipelineState const psAttributed = makeGreenPipeline(attributedShader, triangle);
    PipelineState psAttributeless = getColorWritePipelineState();
    psAttributeless.rasterState.culling = CullingMode::NONE;
    attributelessShader.addProgramToPipelineState(psAttributeless);
    psAttributeless.primitiveType = PrimitiveType::TRIANGLES;
    psAttributeless.vertexBufferInfo = emptyVbi;

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));
    auto const pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    ScopedSetVertexInputHook hook;

    // Frame 1: attributed -> repeat attributed (must skip redundant vkCmdSetVertexInputEXT) ->
    // attribute-less (must emit (0, nullptr, 0, nullptr)) -> attributed again.
    std::vector<uint8_t> pixels1;
    bool readDone1 = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);

        drawScissored(psAttributed, triangle, { 0, 0, 16, kSize });
        drawScissored(psAttributed, triangle, { 16, 0, 16, kSize });

        api.scissor({ 32, 0, 16, kSize });
        api.bindPipeline(psAttributeless);
        api.drawArrays(0, 3, 1);

        drawScissored(psAttributed, triangle, { 48, 0, 16, kSize });

        api.endRenderPass();
        queueReadback(rt, pixels1, readDone1);
        api.commit(swapChain);
    }
    flushAndWait();

    auto const frame1Calls = hook.snapshot();
    ASSERT_EQ(frame1Calls.size(), 3u);
    EXPECT_GT(frame1Calls[0].bindingCount, 0u);
    EXPECT_FALSE(frame1Calls[0].bindingsNull);
    EXPECT_GT(frame1Calls[0].attributeCount, 0u);
    EXPECT_FALSE(frame1Calls[0].attributesNull);

    EXPECT_EQ(frame1Calls[1].bindingCount, 0u);
    EXPECT_TRUE(frame1Calls[1].bindingsNull);
    EXPECT_EQ(frame1Calls[1].attributeCount, 0u);
    EXPECT_TRUE(frame1Calls[1].attributesNull);

    EXPECT_GT(frame1Calls[2].bindingCount, 0u);
    EXPECT_FALSE(frame1Calls[2].bindingsNull);
    EXPECT_GT(frame1Calls[2].attributeCount, 0u);
    EXPECT_FALSE(frame1Calls[2].attributesNull);

    ASSERT_TRUE(readDone1);
    expectPixel(pixels1, 8, kSize / 2, 0, 255, 0);
    expectPixel(pixels1, 24, kSize / 2, 0, 255, 0);
    expectPixel(pixels1, 40, kSize / 2, 0, 0, 255);
    expectPixel(pixels1, 56, kSize / 2, 0, 255, 0);

    // Frame 2: new command buffer starting directly with an attribute-less draw (id == 0) must
    // still emit vkCmdSetVertexInputEXT(0, nullptr, 0, nullptr) after resetBoundPipeline().
    hook.clear();
    std::vector<uint8_t> pixels2;
    bool readDone2 = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);
        api.scissor({ 0, 0, kSize, kSize });
        api.bindPipeline(psAttributeless);
        api.drawArrays(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels2, readDone2);
        api.commit(swapChain);
    }
    flushAndWait();

    auto const frame2Calls = hook.snapshot();
    ASSERT_EQ(frame2Calls.size(), 1u);
    EXPECT_EQ(frame2Calls[0].bindingCount, 0u);
    EXPECT_TRUE(frame2Calls[0].bindingsNull);
    EXPECT_EQ(frame2Calls[0].attributeCount, 0u);
    EXPECT_TRUE(frame2Calls[0].attributesNull);

    ASSERT_TRUE(readDone2);
    expectPixel(pixels2, kSize / 2, kSize / 2, 0, 0, 255);
}

class VulkanPipelineCachePrewarmTest : public VulkanPipelineCacheTest {
protected:
    VulkanPipelineCachePrewarmTest() : VulkanPipelineCacheTest(makeDriverConfig()) {}

    static Platform::DriverConfig makeDriverConfig() {
        static utils::FeatureFlagManager featureFlags = [] {
            utils::FeatureFlagManager flags;
            flags.features.backend.vulkan.enable_pipeline_cache_prewarming = true;
            return flags;
        }();
        Platform::DriverConfig config = getDriverConfig();
        config.featureFlagManager = &featureFlags;
        return config;
    }
};

TEST_F(VulkanPipelineCachePrewarmTest, ConcurrentPrewarmAndVertexInputRegistration) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    if (!VulkanPipelineCacheTestPeer::shouldUsePrewarming(vkDriver)) {
        GTEST_SKIP() << "Pipeline cache prewarming not supported on this device";
    }

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));
    auto const pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 1.0, 0.0, 0.0, 1.0 });

    TrianglePrimitive triangle(api);

    // Trigger multiple asyncPrewarmCache() jobs on mCompilerThreadPool while the backend thread
    // concurrently registers dozens of distinct vertex input layouts (forcing repeated
    // mVertexInputEntries vector reallocations) and executes live draws.
    std::vector<std::unique_ptr<Shader>> shaders;
    constexpr int kProgramCount = 8;
    for (int i = 0; i < kProgramCount; ++i) {
        std::string const fs =
                "#version 450 core\n"
                "layout(location = 0) out vec4 fragColor;\n"
                "void main() { fragColor = vec4(0.0, 1.0, " +
                std::to_string(i) + ".0 / 255.0, 1.0); }\n";
        shaders.push_back(std::make_unique<Shader>(api, *mCleanup, ShaderConfig{
                .vertexShader = kFullscreenVertexShader,
                .fragmentShader = fs,
                .uniforms = {},
        }));
        // Execute program creation immediately so mCompilerThreadPool begins prewarming in
        // parallel with subsequent vertex input registrations on the backend thread.
        executeCommands();

        // Register distinct strides on the backend thread while prewarm jobs compile in parallel.
        for (uint8_t s = 0; s < 6; ++s) {
            AttributeArray attrs = {};
            attrs[0] = {
                .offset = 0,
                .stride = uint8_t(8 + (i * 6 + s) * 4),
                .buffer = 0,
                .type = ElementType::FLOAT2,
                .flags = 0,
            };
            addCleanup(api.createVertexBufferInfo(1, 1, attrs));
        }
        executeCommands();
    }

    // Use a static stateless CallbackHandler and heap-owned shared completion state so that even
    // if wait() ever times out before BackendTest teardown, CallbackManager::put()/terminate()
    // cannot dereference a destroyed stack-local handler or state.
    struct PrewarmState {
        utils::Mutex lock;
        utils::Condition cv;
        bool done UTILS_GUARDED_BY(lock) = false;

        bool wait() {
            utils::UniqueLock<utils::Mutex> guard(lock);
            return cv.wait_for(guard, std::chrono::seconds(10),
                    [this]() UTILS_NO_THREAD_SAFETY_ANALYSIS { return done; });
        }
    };

    struct StaticCallbackHandler final : public CallbackHandler {
        void post(void* user, Callback callback) override {
            callback(user);
        }
    };
    static StaticCallbackHandler sCallbackHandler;

    auto prewarmState = std::make_shared<PrewarmState>();
    auto* userState = new std::shared_ptr<PrewarmState>(prewarmState);
    api.compilePrograms(
            CompilerPriorityQueue::HIGH, &sCallbackHandler,
            [](void* user) {
                std::unique_ptr<std::shared_ptr<PrewarmState>> holder(
                        static_cast<std::shared_ptr<PrewarmState>*>(user));
                PrewarmState& state = **holder;
                {
                    utils::LockGuard const guard(state.lock);
                    state.done = true;
                }
                state.cv.notify_all();
            },
            userState);

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);
        PipelineState const ps = makeGreenPipeline(*shaders.front(), triangle);
        drawScissored(ps, triangle, { 0, 0, kSize, kSize });
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(prewarmState->wait());
    ASSERT_TRUE(readDone);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
    EXPECT_GE(VulkanPipelineCacheTestPeer::vertexInputEntryCount(vkDriver), 48u);
    EXPECT_GE(VulkanPipelineCacheTestPeer::pipelinesCreated(vkDriver),
            uint32_t(kProgramCount + 1));
}

TEST_F(VulkanPipelineCacheTest, CountPolicyEvictionEvictsMultipleOldestDistinctKeys) {
    SKIP_IF_NOT(Backend::VULKAN, "The pipeline cache is a Vulkan backend feature");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    ASSERT_FALSE(VulkanPipelineCacheTestPeer::hasVertexInputDynamicState(vkDriver));

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kDirectPositionVertexShader,
            .fragmentShader = kVaryingColorFragmentShader,
            .uniforms = {},
    });
    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ colorTex }}, {}, {}));
    auto const pass = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE, { 0.0, 0.0, 0.0, 1.0 });

    constexpr uint32_t kEvictCount = 4;
    constexpr uint32_t kExpiredCount = 8;
    constexpr uint32_t kTotalPipelines = FVK_MAX_PIPELINE_COUNT + kEvictCount;

    static constexpr uint16_t kIndices[3] = { 0, 1, 2 };
    auto ib = addCleanup(api.createIndexBuffer(ElementType::USHORT, 3, BufferUsage::STATIC));
    api.updateIndexBuffer(ib, makeTestBufferDescriptor(kIndices, sizeof(kIndices)), 0);

    // One large vertex buffer shared across all distinct strides.
    std::vector<uint8_t> vertexData(4096, 0);
    auto vbo = addCleanup(api.createBufferObject(
            vertexData.size(), BufferObjectBinding::VERTEX, BufferUsage::STATIC));
    api.updateBufferObject(
            vbo, makeTestBufferDescriptor(vertexData.data(), vertexData.size()), 0);

    std::vector<Handle<HwVertexBufferInfo>> vbis;
    std::vector<Handle<HwRenderPrimitive>> rps;
    vbis.reserve(kTotalPipelines);
    rps.reserve(kTotalPipelines);

    for (uint32_t i = 0; i < kTotalPipelines; ++i) {
        AttributeArray attrs = {};
        attrs[0] = {
            .offset = 0,
            .stride = uint8_t(8 + i * 2),
            .buffer = 0,
            .type = ElementType::FLOAT2,
            .flags = 0,
        };
        auto vbi = addCleanup(api.createVertexBufferInfo(1, 1, attrs));
        auto vb = addCleanup(api.createVertexBuffer(3, vbi));
        api.setVertexBufferObject(vb, 0, vbo);
        auto rp = addCleanup(api.createRenderPrimitive(vb, ib, PrimitiveType::TRIANGLES));
        vbis.push_back(vbi);
        rps.push_back(rp);
    }

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;

    // Populate FVK_MAX_PIPELINE_COUNT + 4 distinct cached pipelines in a single render pass.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, pass);
        for (uint32_t i = 0; i < kTotalPipelines; ++i) {
            ps.vertexBufferInfo = vbis[i];
            api.bindPipeline(ps);
            api.bindRenderPrimitive(rps[i]);
            api.draw2(0, 3, 1);
        }
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), kTotalPipelines);

    std::vector<uint32_t> ids;
    ids.reserve(kTotalPipelines);
    for (uint32_t i = 0; i < kTotalPipelines; ++i) {
        ids.push_back(VulkanPipelineCacheTestPeer::getVertexInputId(vkDriver, vbis[i]));
    }

    // Mark the first kExpiredCount pipelines as expired with distinct lastUsed timestamps (1..8)
    // and the remaining pipelines as fresh, then run COUNT-policy gc().
    constexpr uint64_t kCurrentTime = FVK_MAX_PIPELINE_AGE + 20;
    VulkanPipelineCacheTestPeer::setPipelineCacheCurrentTime(vkDriver, kCurrentTime);
    for (uint32_t i = 0; i < kTotalPipelines; ++i) {
        uint64_t const lastUsed = (i < kExpiredCount) ? uint64_t(i + 1) : kCurrentTime;
        VulkanPipelineCacheTestPeer::setPipelineLastUsedByVertexInputId(vkDriver, ids[i], lastUsed);
    }

    PipelineCacheEvictionPolicy const prevPolicy = VulkanPipelineCacheTestPeer::setEvictionPolicy(
            vkDriver, PipelineCacheEvictionPolicy::COUNT);
    VulkanPipelineCacheTestPeer::runPipelineCacheGc(vkDriver);
    VulkanPipelineCacheTestPeer::setEvictionPolicy(vkDriver, prevPolicy);

    // Exactly kEvictCount oldest distinct keys (indices 0..3) must be evicted; newer expired
    // keys (indices 4..7) and fresh keys must remain.
    EXPECT_EQ(VulkanPipelineCacheTestPeer::pipelineCacheSize(vkDriver), FVK_MAX_PIPELINE_COUNT);
    for (uint32_t i = 0; i < kEvictCount; ++i) {
        EXPECT_FALSE(VulkanPipelineCacheTestPeer::hasPipelineWithVertexInputId(vkDriver, ids[i]))
                << "Expected oldest expired pipeline index " << i << " to be evicted";
    }
    for (uint32_t i = kEvictCount; i < kTotalPipelines; ++i) {
        EXPECT_TRUE(VulkanPipelineCacheTestPeer::hasPipelineWithVertexInputId(vkDriver, ids[i]))
                << "Expected non-evicted pipeline index " << i << " to remain cached";
    }
}

#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN

} // namespace test
