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
#include "Workarounds.h"

// Keep WebGPU headers above Vulkan headers: on Linux with X11, Vulkan's bluevk/vulkan.h pulls in
// <X11/Xlib.h>, whose macros (Status, Success, None, Bool, True, False, Always) collide with
// Dawn's <webgpu/webgpu_cpp.h>.
#if defined(FILAMENT_SUPPORTS_WEBGPU)
#include "webgpu/WebGPUDriver.h"
#include "webgpu/WebGPUStagePool.h"
#endif

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include "vulkan/VulkanBufferCache.h"
#include "vulkan/VulkanCommands.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanFboCache.h"
#include "vulkan/VulkanFencePool.h"
#include "vulkan/VulkanPipelineCache.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/memory/ResourceManager.h"
#endif

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <utils/Mutex.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct SkipFrameTestPeer {
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
    static size_t stageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mStages.size();
    }

    static size_t freeStageImageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mFreeImages.size();
    }

    static bool anyStageInUse(VulkanDriver const& driver) noexcept {
        for (auto const& [remaining, stage] : driver.mStagePool.mStages) {
            if (stage->currentOffset() > 0 || !stage->isSafeToReset()) {
                return true;
            }
        }
        return false;
    }

    static bool allStagesReset(VulkanDriver const& driver) noexcept {
        for (auto const& [remaining, stage] : driver.mStagePool.mStages) {
            if (stage->currentOffset() != 0 || !stage->isSafeToReset()) {
                return false;
            }
        }
        return true;
    }

    static uint64_t stagePoolCurrentFrame(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mCurrentFrame;
    }

    static size_t framebufferCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mFramebufferCache.mFramebufferCache.size();
    }

    static uint32_t fboCacheCurrentTime(VulkanDriver const& driver) noexcept {
        return driver.mFramebufferCache.mCurrentTime;
    }

    static size_t bufferCachePoolCount(VulkanDriver const& driver) noexcept {
        size_t total = 0;
        for (auto const& pool : driver.mBufferCache.mGpuBufferPools) {
            total += pool.size();
        }
        return total;
    }

    static uint64_t bufferCacheCurrentFrame(VulkanDriver const& driver) noexcept {
        return driver.mBufferCache.mCurrentFrame;
    }

    static size_t pendingGcCount(VulkanDriver& driver) noexcept {
        utils::LockGuard const lock(driver.mResourceManager.mThreadSafeGcListMutex);
        return driver.mResourceManager.mThreadSafeGcList.size() +
               driver.mResourceManager.mGcList.size();
    }

    static size_t renderPassCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mFramebufferCache.mRenderPassCache.size();
    }

    static uint32_t renderPassCacheCurrentTime(VulkanDriver const& driver) noexcept {
        return driver.mFramebufferCache.mRenderPassTime;
    }

    static size_t pipelineCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mPipelines.size();
    }

    static uint64_t pipelineCacheCurrentTime(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mCurrentTime;
    }

    static uint64_t fencePoolCurrentFrame(VulkanDriver const& driver) noexcept {
        VulkanFencePool& pool = *driver.mCommands.mPool->mFencePool;
        utils::LockGuard const lock(pool.mMutex);
        return pool.mCurrFrame;
    }
#endif

#if defined(FILAMENT_SUPPORTS_WEBGPU)
    static size_t webgpuFreeStageBufferCount(WebGPUDriver& driver) noexcept {
        utils::LockGuard const lock(driver.mStagePool.mMutex);
        return driver.mStagePool.mBuffers.size();
    }

    static size_t webgpuMappingStageBufferCount(WebGPUDriver& driver) noexcept {
        utils::LockGuard const lock(driver.mStagePool.mMutex);
        return driver.mStagePool.mMappingBuffers.size();
    }

    static size_t webgpuInProgressStageBufferCount(WebGPUDriver const& driver) noexcept {
        return driver.mStagePool.mInProgress.size();
    }

    static void webgpuEvictStagePool(WebGPUDriver& driver) {
        driver.mStagePool.evictAll();
    }
#endif
};

namespace {

constexpr uint32_t kOffscreenSize = 64;

template<typename FlushFn>
std::array<uint8_t, 4> renderTriangleAndReadInteriorPixel(DriverApi& api,
        Handle<HwSwapChain> swapChain, Shader& shader, TrianglePrimitive const& triangle,
        Handle<HwBufferObject> ubuffer, Handle<HwRenderTarget> renderTarget, float4 color,
        FlushFn&& flushFn) {
    // Vulkan and WebGPU clear bound descriptor sets at endFrame()/gc(), so bind before each draw.
    shader.bindUniform<SimpleMaterialParams>(api, ubuffer);
    shader.uploadUniform(api, ubuffer, SimpleMaterialParams{
            .color = color,
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
    });

    PipelineState ps;
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    RenderPassParams params = {};
    params.flags.clear = TargetBufferFlags::COLOR | TargetBufferFlags::DEPTH;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = double4(0, 0, 1, 1);
    params.clearDepth = 1.0;
    params.viewport = { 0, 0, kOffscreenSize, kOffscreenSize };

    std::array<uint8_t, 4> interiorPixel{};
    uint8_t* pixels = static_cast<uint8_t*>(std::calloc(kOffscreenSize * kOffscreenSize, 4));
    assert(pixels != nullptr);

    {
        RenderFrame frame(api);
        api.beginRenderPass(renderTarget, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        PixelBufferDescriptor pbd(pixels, kOffscreenSize * kOffscreenSize * 4,
                PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0, kOffscreenSize,
                [](void* buffer, size_t, void* user) {
                    auto* dst = static_cast<std::array<uint8_t, 4>*>(user);
                    auto const* bytes = static_cast<uint8_t const*>(buffer);
                    // Sample (x = -0.5, y = 0) in NDC, which lies strictly inside the scaled
                    // triangle regardless of whether the backend flips Y.
                    size_t const sx = kOffscreenSize / 4;
                    size_t const sy = kOffscreenSize / 2;
                    size_t const idx = (sy * kOffscreenSize + sx) * 4;
                    *dst = { bytes[idx], bytes[idx + 1], bytes[idx + 2], bytes[idx + 3] };
                    std::free(buffer);
                },
                &interiorPixel);
        api.readPixels(renderTarget, 0, 0, kOffscreenSize, kOffscreenSize, std::move(pbd));
        api.commit(swapChain);
    }

    flushFn();
    return interiorPixel;
}

} // namespace

TEST_F(BackendTest, SkipFrameKeepAndEvictAfterRendering) {
    auto& api = getDriverApi();
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    TrianglePrimitive const triangle(api);

    // Phase 1: allocate temporary offscreen RT, texture, and uniform buffer, then render a frame.
    auto tempTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS);
    auto tempRt = api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize, kOffscreenSize,
            1, 1, {{ tempTex }}, {}, {});
    auto tempUbo = api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC);

    auto const pixel1 = renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, tempUbo,
            tempRt, float4(1, 0, 0, 1), [&]() { flushAndWait(); });
    EXPECT_EQ(pixel1[0], 255);
    EXPECT_EQ(pixel1[1], 0);
    EXPECT_EQ(pixel1[2], 0);
    EXPECT_EQ(pixel1[3], 255);

    // Invoke skipFrame with KEEP_CACHES, then destroy temporary resources and invoke EVICT_CACHES.
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    api.destroyRenderTarget(tempRt);
    api.destroyTexture(tempTex);
    api.destroyBufferObject(tempUbo);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();

    // Phase 2: create fresh resources and render again to verify the backend remains healthy.
    auto tex2 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS));
    auto rt2 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
            kOffscreenSize, 1, 1, {{ tex2 }}, {}, {}));
    auto ubo2 = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    auto const pixel2 = renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, ubo2,
            rt2, float4(0, 1, 0, 1), [&]() { flushAndWait(); });
    EXPECT_EQ(pixel2[0], 0);
    EXPECT_EQ(pixel2[1], 255);
    EXPECT_EQ(pixel2[2], 0);
    EXPECT_EQ(pixel2[3], 255);
}

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
TEST_F(BackendTest, VulkanSkipFrameReclaimsAndEvictsCaches) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific cache and ResourceManager verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    TrianglePrimitive const triangle(api);

    // Offscreen RT + texture (populates VulkanFboCache with Framebuffer -> RenderTarget -> Texture).
    auto offscreenTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS);
    auto offscreenRt = api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
            kOffscreenSize, 1, 1, {{ offscreenTex }}, {}, {});

    // RGBA16F texture updated from RGBA/UBYTE triggers updateImageWithBlit() -> VulkanStageImage.
    auto blitStageTex = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA16F, 1,
            8, 8, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);

    // Persistent and temporary uniform buffers (populate VulkanStagePool segments & VulkanBufferCache).
    auto persistentUbo = api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC);
    auto tempUbo = api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC);

    auto* pixelData = static_cast<uint8_t*>(std::malloc(8 * 8 * 4));
    ASSERT_NE(pixelData, nullptr);
    std::memset(pixelData, 0x80, 8 * 8 * 4);
    PixelBufferDescriptor texDesc(pixelData, 8 * 8 * 4, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, [](void* buf, size_t, void*) { std::free(buf); }, nullptr);

    auto* tempUboData = static_cast<SimpleMaterialParams*>(
            std::malloc(sizeof(SimpleMaterialParams)));
    ASSERT_NE(tempUboData, nullptr);
    *tempUboData = SimpleMaterialParams{ .color = float4(1, 0, 0, 1) };
    BufferDescriptor tempUboDesc(tempUboData, sizeof(SimpleMaterialParams),
            [](void* buf, size_t, void*) { std::free(buf); }, nullptr);

    shader.bindUniform<SimpleMaterialParams>(api, persistentUbo);
    shader.uploadUniform(api, persistentUbo, SimpleMaterialParams{
            .color = float4(1, 0, 0, 1),
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
    });
    api.updateBufferObject(tempUbo, std::move(tempUboDesc), 0);
    api.update3DImage(blitStageTex, 0, 0, 0, 0, 8, 8, 1, std::move(texDesc));

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    RenderPassParams params = getClearColorDepthRenderPass(double4(0, 0, 1, 1));
    params.viewport = { 0, 0, kOffscreenSize, kOffscreenSize };

    {
        RenderFrame frame(api);
        api.beginRenderPass(offscreenRt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }

    // Wait for GPU completion without invoking gc()/reclaimCompleted().
    api.finish();
    executeCommands();
    getDriver().purge();

    EXPECT_GE(SkipFrameTestPeer::stageCount(vkDriver), 1u);
    EXPECT_TRUE(SkipFrameTestPeer::anyStageInUse(vkDriver));
    EXPECT_GE(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 1u);

    // Destroy tempUbo before KEEP_CACHES so its VulkanGpuBuffer returns to VulkanBufferCache.
    api.destroyBufferObject(tempUbo);
    executeCommands();

    uint64_t const stageFrameBeforeKeep = SkipFrameTestPeer::stagePoolCurrentFrame(vkDriver);
    uint64_t const bufferFrameBeforeKeep = SkipFrameTestPeer::bufferCacheCurrentFrame(vkDriver);
    uint32_t const fboTimeBeforeKeep = SkipFrameTestPeer::fboCacheCurrentTime(vkDriver);

    // Run KEEP_CACHES twice: first pass frees VulkanBufferObject -> queues VulkanBuffer and
    // calls VulkanStagePool::reclaimCompleted(); second pass frees VulkanBuffer -> returns
    // VulkanGpuBuffer to VulkanBufferCache.
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    EXPECT_GE(SkipFrameTestPeer::stageCount(vkDriver), 1u);
    EXPECT_TRUE(SkipFrameTestPeer::allStagesReset(vkDriver));
    EXPECT_GE(SkipFrameTestPeer::freeStageImageCount(vkDriver), 1u);
    EXPECT_GE(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 1u);
    EXPECT_GE(SkipFrameTestPeer::bufferCachePoolCount(vkDriver), 1u);
    EXPECT_EQ(SkipFrameTestPeer::stagePoolCurrentFrame(vkDriver), stageFrameBeforeKeep);
    EXPECT_EQ(SkipFrameTestPeer::bufferCacheCurrentFrame(vkDriver), bufferFrameBeforeKeep);
    EXPECT_EQ(SkipFrameTestPeer::fboCacheCurrentTime(vkDriver), fboTimeBeforeKeep);

    // Destroy remaining resources; offscreenRt and offscreenTex stay alive via VulkanFboCache ->
    // VulkanFramebuffer -> VulkanRenderTarget -> VulkanTexture -> VulkanTextureState.
    api.destroyRenderTarget(offscreenRt);
    api.destroyTexture(offscreenTex);
    api.destroyTexture(blitStageTex);
    api.destroyBufferObject(persistentUbo);

    // A single skipFrame(EVICT_CACHES) must evict FBOs, drain the entire transitive ResourceManager
    // chain, and evict all idle staging buffers, staging images, and pooled GPU buffers.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::stageCount(vkDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::freeStageImageCount(vkDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::bufferCachePoolCount(vkDriver), 0u);

    // Verify rendering still succeeds after full cache eviction.
    auto tex2 = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS));
    auto rt2 = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
            kOffscreenSize, 1, 1, {{ tex2 }}, {}, {}));
    auto ubo2 = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    auto const pixel = renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, ubo2,
            rt2, float4(0, 1, 0, 1), [&]() { flushAndWait(); });
    EXPECT_EQ(pixel[0], 0);
    EXPECT_EQ(pixel[1], 255);
    EXPECT_EQ(pixel[2], 0);
    EXPECT_EQ(pixel[3], 255);
}

TEST_F(BackendTest, VulkanFencePoolAgesOncePerFrame) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific fence pool aging verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);
    executeCommands();

    uint64_t frame = SkipFrameTestPeer::fencePoolCurrentFrame(vkDriver);

    // Mimic what Renderer does.
    constexpr int kFrames = 5;
    for (int i = 0; i < kFrames; ++i) {
        api.tick();
        {
            RenderFrame const renderFrame(api);
        }
        api.tick();
        executeCommands();
        EXPECT_EQ(SkipFrameTestPeer::fencePoolCurrentFrame(vkDriver), ++frame);
    }

    // A frame that is skipped counts as a frame, except if the caches must be preserved.
    api.skipFrame(SkipFrameFlags::NONE);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::fencePoolCurrentFrame(vkDriver), ++frame);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::fencePoolCurrentFrame(vkDriver), ++frame);

    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::fencePoolCurrentFrame(vkDriver), frame);

    // finish() can be called any number of times in a frame.
    flushAndWait();
    flushAndWait();
    EXPECT_EQ(SkipFrameTestPeer::fencePoolCurrentFrame(vkDriver), frame);
}

TEST_F(BackendTest, VulkanSkipFrameDoesNotAdvancePipelineCache) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific pipeline cache aging verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    TrianglePrimitive const triangle(api);

    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
            kOffscreenSize, 1, 1, {{ tex }}, {}, {}));
    auto ubo = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    // Render one frame to populate the pipeline, render pass, and framebuffer caches.
    auto const pixel1 = renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, ubo,
            rt, float4(1, 0, 0, 1), [&]() { flushAndWait(); });
    EXPECT_EQ(pixel1[0], 255);
    EXPECT_EQ(pixel1[1], 0);
    EXPECT_EQ(pixel1[2], 0);
    EXPECT_EQ(pixel1[3], 255);

    uint64_t const pipelineTimeBefore = SkipFrameTestPeer::pipelineCacheCurrentTime(vkDriver);
    size_t const pipelineCountBefore = SkipFrameTestPeer::pipelineCacheSize(vkDriver);
    uint32_t const renderPassTimeBefore = SkipFrameTestPeer::renderPassCacheCurrentTime(vkDriver);
    size_t const renderPassCountBefore = SkipFrameTestPeer::renderPassCacheSize(vkDriver);
    uint32_t const fboTimeBefore = SkipFrameTestPeer::fboCacheCurrentTime(vkDriver);

    ASSERT_GE(pipelineCountBefore, 1u);
    ASSERT_GE(renderPassCountBefore, 1u);
    ASSERT_GE(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 1u);

    // Unthrottled IDLE skips exceeding FVK_MAX_PIPELINE_AGE must age out framebuffers without
    // advancing the pipeline or render pass caches.
    constexpr int kIdleSkips = FVK_MAX_PIPELINE_AGE + 5;
    for (int i = 0; i < kIdleSkips; ++i) {
        api.skipFrame(SkipFrameFlags::NONE);
    }
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::pipelineCacheCurrentTime(vkDriver), pipelineTimeBefore);
    EXPECT_EQ(SkipFrameTestPeer::pipelineCacheSize(vkDriver), pipelineCountBefore);
    EXPECT_EQ(SkipFrameTestPeer::renderPassCacheCurrentTime(vkDriver), renderPassTimeBefore);
    EXPECT_EQ(SkipFrameTestPeer::renderPassCacheSize(vkDriver), renderPassCountBefore);
    EXPECT_GT(SkipFrameTestPeer::fboCacheCurrentTime(vkDriver), fboTimeBefore);
    EXPECT_EQ(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 0u);

    // EVICT_CACHES and KEEP_CACHES must also leave the pipeline and render pass caches untouched.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::pipelineCacheCurrentTime(vkDriver), pipelineTimeBefore);
    EXPECT_EQ(SkipFrameTestPeer::pipelineCacheSize(vkDriver), pipelineCountBefore);
    EXPECT_EQ(SkipFrameTestPeer::renderPassCacheCurrentTime(vkDriver), renderPassTimeBefore);
    EXPECT_EQ(SkipFrameTestPeer::renderPassCacheSize(vkDriver), renderPassCountBefore);

    // Verify rendering still succeeds after unthrottled skips.
    auto const pixel2 = renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, ubo,
            rt, float4(0, 1, 0, 1), [&]() { flushAndWait(); });
    EXPECT_EQ(pixel2[0], 0);
    EXPECT_EQ(pixel2[1], 255);
    EXPECT_EQ(pixel2[2], 0);
    EXPECT_EQ(pixel2[3], 255);
}
#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN

#if defined(FILAMENT_SUPPORTS_WEBGPU)
TEST_F(BackendTest, WebGPUSkipFrameKeepAndEvictStagePool) {
    SKIP_IF_NOT(Backend::WEBGPU, "WebGPU-specific stage pool verification");

    auto& api = getDriverApi();
    auto& wgpuDriver = static_cast<WebGPUDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    TrianglePrimitive const triangle(api);

    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
            kOffscreenSize, 1, 1, {{ tex }}, {}, {}));
    auto ubo = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));

    // Phase 1: Render a frame (uploads uniform via WebGPUStagePool) and wait for completion.
    (void) renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, ubo, rt,
            float4(1, 0, 0, 1), [&]() { flushAndWait(); });

    // KEEP_CACHES runs gc() + tick(), recycling completed staging buffers via MapAsync into mBuffers.
    for (int i = 0; i < 100 && SkipFrameTestPeer::webgpuFreeStageBufferCount(wgpuDriver) == 0; ++i) {
        api.skipFrame(SkipFrameFlags::KEEP_CACHES);
        executeCommands();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_EQ(SkipFrameTestPeer::webgpuInProgressStageBufferCount(wgpuDriver), 0u);
    EXPECT_GE(SkipFrameTestPeer::webgpuFreeStageBufferCount(wgpuDriver), 1u);

    // Phase 2: EVICT_CACHES calls evictAll(), destroying all recycled buffers in mBuffers.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::webgpuInProgressStageBufferCount(wgpuDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::webgpuFreeStageBufferCount(wgpuDriver), 0u);

    // Phase 3: EVICT_CACHES also destroys completed in-progress buffers without recycling them.
    shader.uploadUniform(api, ubo, SimpleMaterialParams{
            .color = float4(0, 1, 0, 1),
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
    });
    flushAndWait();

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::webgpuInProgressStageBufferCount(wgpuDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::webgpuMappingStageBufferCount(wgpuDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::webgpuFreeStageBufferCount(wgpuDriver), 0u);

    // Phase 4: evictAll() also destroys buffers with a pending MapAsync before ProcessEvents()
    // delivers their recycle callback, and pumping ProcessEvents() afterward must not re-insert
    // them into mBuffers.
    shader.uploadUniform(api, ubo, SimpleMaterialParams{
            .color = float4(0, 0, 1, 1),
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
    });
    flushAndWait();

    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::webgpuInProgressStageBufferCount(wgpuDriver), 0u);
    EXPECT_GE(SkipFrameTestPeer::webgpuMappingStageBufferCount(wgpuDriver), 1u);

    SkipFrameTestPeer::webgpuEvictStagePool(wgpuDriver);
    EXPECT_EQ(SkipFrameTestPeer::webgpuMappingStageBufferCount(wgpuDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::webgpuFreeStageBufferCount(wgpuDriver), 0u);

    // Pump ProcessEvents() via skipFrame and verify the aborted callback did not re-pool anything.
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::webgpuMappingStageBufferCount(wgpuDriver), 0u);
    EXPECT_EQ(SkipFrameTestPeer::webgpuFreeStageBufferCount(wgpuDriver), 0u);

    // Verify rendering still succeeds after stage pool eviction.
    auto const pixel = renderTriangleAndReadInteriorPixel(api, swapChain, shader, triangle, ubo, rt,
            float4(0, 1, 0, 1), [&]() { flushAndWait(); });
    EXPECT_EQ(pixel[0], 0);
    EXPECT_EQ(pixel[1], 255);
    EXPECT_EQ(pixel[2], 0);
    EXPECT_EQ(pixel[3], 255);
}
#endif // FILAMENT_SUPPORTS_WEBGPU

} // namespace test
