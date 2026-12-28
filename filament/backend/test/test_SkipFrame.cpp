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
#include "vulkan/VulkanAsyncHandles.h"
#include "vulkan/VulkanBufferCache.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanFboCache.h"
#include "vulkan/VulkanPipelineCache.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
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
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct SkipFrameTestPeer {
#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
    static size_t stageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mStages.size();
    }

    static size_t freeLargeStageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mFreeLargeStages.size();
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
        return pendingGcCount(driver.mResourceManager);
    }

    static size_t pendingGcCount(fvkmemory::ResourceManager& manager) noexcept {
        utils::LockGuard const lock(manager.mThreadSafeGcListMutex);
        return manager.mThreadSafeGcList.size() + manager.mGcList.size();
    }

    // Whether another thread could release a thread-safe resource right now.
    static bool canReleaseFromOtherThread(fvkmemory::ResourceManager& manager) {
        bool acquired = false;
        std::thread([&manager, &acquired]() {
            if (manager.mThreadSafeGcListMutex.try_lock()) {
                acquired = true;
                manager.mThreadSafeGcListMutex.unlock();
            }
        }).join();
        return acquired;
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

    // A single KEEP_CACHES must free VulkanBufferObject -> VulkanBuffer, which returns its
    // VulkanGpuBuffer to VulkanBufferCache, and call VulkanStagePool::reclaimCompleted().
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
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

namespace {

// The resources of a small scene that own each other, so that they can only be destroyed one after
// the other: render primitive -> vertex buffer -> buffer object -> buffer, and render target ->
// texture -> its state -> multisampled texture -> its state.
struct OwnershipChains {
    explicit OwnershipChains(DriverApi& api)
        : vertexBufferInfo(api.createVertexBufferInfo(1, 1,
                  { Attribute{ .stride = 16, .buffer = 0, .type = ElementType::FLOAT4 } })),
          vertexBuffer(api.createVertexBuffer(3, vertexBufferInfo)),
          bufferObject(api.createBufferObject(48, BufferObjectBinding::VERTEX,
                  BufferUsage::STATIC)),
          indexBuffer(api.createIndexBuffer(ElementType::USHORT, 3, BufferUsage::STATIC)),
          color(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                  kOffscreenSize, kOffscreenSize, 1,
                  TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE)) {
        api.setVertexBufferObject(vertexBuffer, 0, bufferObject);
        primitive = api.createRenderPrimitive(vertexBuffer, indexBuffer, PrimitiveType::TRIANGLES);
        renderTarget = api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
                kOffscreenSize, 4, 1, {{ color }}, {}, {});
    }

    void destroy(DriverApi& api) const {
        // The owners go last, so that destroying them releases everything else.
        api.destroyBufferObject(bufferObject);
        api.destroyVertexBuffer(vertexBuffer);
        api.destroyVertexBufferInfo(vertexBufferInfo);
        api.destroyIndexBuffer(indexBuffer);
        api.destroyRenderPrimitive(primitive);
        api.destroyTexture(color);
        api.destroyRenderTarget(renderTarget);
    }

    Handle<HwVertexBufferInfo> vertexBufferInfo;
    Handle<HwVertexBuffer> vertexBuffer;
    Handle<HwBufferObject> bufferObject;
    Handle<HwIndexBuffer> indexBuffer;
    Handle<HwTexture> color;
    Handle<HwRenderPrimitive> primitive;
    Handle<HwRenderTarget> renderTarget;
};

PixelBufferDescriptor makeRgbaPixels(uint32_t size) {
    size_t const byteCount = size_t(size) * size * 4;
    return { std::calloc(byteCount, 1), byteCount, PixelDataFormat::RGBA, PixelDataType::UBYTE,
        [](void* buffer, size_t, void*) { std::free(buffer); } };
}

} // namespace

TEST_F(BackendTest, VulkanEndFrameMakesCompletedStagesReusable) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific stage pool verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    // Each upload fills a whole 1 MiB stage.
    constexpr uint32_t kSize = 512;
    constexpr size_t kUploadsPerFrame = 3;
    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::DEFAULT));

    // This covers the first frames, in which the stage pool does not evict anything yet, as well as
    // the ones after.
    for (int frame = 0; frame < 8; ++frame) {
        {
            RenderFrame const renderFrame(api);
            for (size_t i = 0; i < kUploadsPerFrame; ++i) {
                api.update3DImage(texture, 0, 0, 0, 0, kSize, kSize, 1, makeRgbaPixels(kSize));
            }
            // Complete the copies, so that endFrame() can reclaim them.
            api.finish();
        }
        executeCommands();

        // If the stages were not reset until the next frame, that frame would need new ones. If
        // they were trimmed right away, all but one would be missing here.
        EXPECT_TRUE(SkipFrameTestPeer::allStagesReset(vkDriver)) << "frame " << frame;
        EXPECT_EQ(SkipFrameTestPeer::stageCount(vkDriver), kUploadsPerFrame) << "frame " << frame;
    }

    // The surplus is destroyed once a frame did not need it.
    {
        RenderFrame const renderFrame(api);
    }
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::stageCount(vkDriver), 1u);
}

TEST_F(BackendTest, VulkanSkipFrameMakesCompletedStagesReusable) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific stage pool verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    // Each upload fills a whole 1 MiB stage.
    constexpr uint32_t kSize = 512;
    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::DEFAULT));

    // As above, this covers the first frames as well as the ones after.
    for (int frame = 0; frame < 8; ++frame) {
        api.update3DImage(texture, 0, 0, 0, 0, kSize, kSize, 1, makeRgbaPixels(kSize));
        api.finish();
        api.skipFrame(SkipFrameFlags::NONE);
        executeCommands();
        EXPECT_TRUE(SkipFrameTestPeer::allStagesReset(vkDriver)) << "frame " << frame;
        EXPECT_EQ(SkipFrameTestPeer::stageCount(vkDriver), 1u) << "frame " << frame;
    }
}

TEST_F(BackendTest, VulkanFrameDestroysWholeOwnershipChains) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific ResourceManager verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    // Start without command buffers or resources left over from the creation of the driver.
    flushAndWait();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    ASSERT_EQ(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
    ASSERT_EQ(SkipFrameTestPeer::bufferCachePoolCount(vkDriver), 0u);

    auto const destroyDuring = [&](auto const& endFrame) {
        OwnershipChains const chains(api);
        flushAndWait();
        chains.destroy(api);
        executeCommands();
        EXPECT_GT(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
        endFrame();
        executeCommands();
        EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
        // The vertex and the index buffer.
        EXPECT_EQ(SkipFrameTestPeer::bufferCachePoolCount(vkDriver), 2u);
    };

    destroyDuring([&]() { RenderFrame const renderFrame(api); });
    destroyDuring([&]() { api.skipFrame(SkipFrameFlags::KEEP_CACHES); });
    destroyDuring([&]() { api.skipFrame(SkipFrameFlags::NONE); });
}

TEST_F(BackendTest, VulkanFrameDestroysStreamHeldByTexture) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific ResourceManager verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    auto texture = api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, 8, 8, 1,
            TextureUsage::DEFAULT);
    auto stream = api.createStreamAcquired();
    api.setExternalStream(texture, stream);
    flushAndWait();

    // The stream is a thread-safe resource, which is queued separately. It is released last, when
    // nothing else is left to destroy.
    api.destroyStream(stream);
    api.destroyTexture(texture);
    {
        RenderFrame const renderFrame(api);
    }
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
}

TEST_F(BackendTest, VulkanFrameDestroysWhatExpiredFramebuffersHold) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific ResourceManager verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    auto const expireDuring = [&](auto const& endFrame) {
        OwnershipChains const chains(api);
        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport = { 0, 0, kOffscreenSize, kOffscreenSize };
        {
            RenderFrame const renderFrame(api);
            api.beginRenderPass(chains.renderTarget, params);
            api.endRenderPass();
        }
        flushAndWait();
        chains.destroy(api);
        executeCommands();
        ASSERT_EQ(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 1u);

        // The cached framebuffer keeps the render target and its textures alive. They must be
        // destroyed in the same frame as the framebuffer.
        for (int i = 0; i < 10 && SkipFrameTestPeer::framebufferCacheSize(vkDriver) > 0; ++i) {
            endFrame();
            executeCommands();
            EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(vkDriver), 0u);
        }
        EXPECT_EQ(SkipFrameTestPeer::framebufferCacheSize(vkDriver), 0u);
    };

    expireDuring([&]() { RenderFrame const renderFrame(api); });
    expireDuring([&]() { api.skipFrame(SkipFrameFlags::NONE); });
}

TEST_F(BackendTest, VulkanSkipFrameEvictsLargeStages) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific stage pool verification");

    auto& api = getDriverApi();
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());

    // 4 MiB, which does not fit in a regular stage.
    constexpr uint32_t kSize = 1024;
    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kSize, kSize, 1, TextureUsage::DEFAULT));
    api.update3DImage(texture, 0, 0, 0, 0, kSize, kSize, 1, makeRgbaPixels(kSize));
    flushAndWait();

    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::freeLargeStageCount(vkDriver), 1u);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::freeLargeStageCount(vkDriver), 0u);

    // The pool must still be able to serve large uploads.
    api.update3DImage(texture, 0, 0, 0, 0, kSize, kSize, 1, makeRgbaPixels(kSize));
    flushAndWait();
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();
    EXPECT_EQ(SkipFrameTestPeer::freeLargeStageCount(vkDriver), 1u);
}

TEST(VulkanResourceManager, DrainIsBoundedAndDestroysWithoutLock) {
    using namespace filament::backend::fvkmemory;

    ResourceManager manager(1024 * 1024, false, false);

    // Every fence releases another one when it is destroyed. This stands for a thread that keeps
    // releasing resources while drain() is running.
    constexpr int kMaxReleases = 100;
    int destroyed = 0;
    bool locked = false;
    std::function<void()> const releaseFence = [&]() {
        auto fence = resource_ptr<VulkanFence>::construct(&manager);
        fence->setFence(std::make_shared<VulkanCmdFence>(VkFence(VK_NULL_HANDLE), [&](VkFence) {
            ++destroyed;
            // Releasing a fence would deadlock if the lock is held.
            locked = locked || !SkipFrameTestPeer::canReleaseFromOtherThread(manager);
            if (!locked && destroyed < kMaxReleases) {
                releaseFence();
            }
        }));
    };
    releaseFence();
    ASSERT_EQ(SkipFrameTestPeer::pendingGcCount(manager), 1u);

    manager.drain();
    EXPECT_FALSE(locked);
    EXPECT_EQ(destroyed, 1);
    EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(manager), 1u);

    // What was released in the meantime is destroyed by the next call.
    manager.drain();
    EXPECT_EQ(destroyed, 2);

    // Stop releasing, so that nothing is left when the manager goes away.
    destroyed = kMaxReleases;
    manager.terminate();
    EXPECT_EQ(SkipFrameTestPeer::pendingGcCount(manager), 0u);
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
