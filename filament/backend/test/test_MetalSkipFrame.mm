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

#include "metal/MetalBufferPool.h"
#include "metal/MetalContext.h"
#include "metal/MetalDriver.h"

#include <backend/DriverEnums.h>

#include <utils/Mutex.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct MetalSkipFrameTestPeer {
    static size_t freeStageCount(MetalBufferPool& pool) noexcept {
        utils::LockGuard const lock(pool.mMutex);
        return pool.mFreeStages.size();
    }

    static size_t usedStageCount(MetalBufferPool& pool) noexcept {
        utils::LockGuard const lock(pool.mMutex);
        return pool.mUsedStages.size();
    }

    static uint64_t currentFrame(MetalBufferPool const& pool) noexcept {
        return pool.mCurrentFrame.load();
    }
};

TEST_F(BackendTest, MetalSkipFrameKeepAndEvictBufferPool) {
    SKIP_IF_NOT(Backend::METAL, "Metal-specific buffer pool verification");

    auto& api = getDriverApi();
    auto& metalDriver = static_cast<MetalDriver&>(getDriver());
    MetalBufferPool* bufferPool = metalDriver.getContext()->bufferPool;
    ASSERT_NE(bufferPool, nullptr);

    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    TrianglePrimitive const triangle(api);

    constexpr uint32_t kOffscreenSize = 64;
    auto tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
            kOffscreenSize, kOffscreenSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kOffscreenSize,
            kOffscreenSize, 1, 1, {{ tex }}, {}, {}));

    // UNIFORM + STATIC forces MetalBuffer to use MetalBufferPool rather than MetalBumpAllocator.
    auto ubo = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    shader.bindUniform<SimpleMaterialParams>(api, ubo);
    shader.uploadUniform(api, ubo, SimpleMaterialParams{
            .color = float4(1, 0, 0, 1),
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
    });

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    RenderPassParams params = getClearColorDepthRenderPass(double4(0, 0, 1, 1));
    params.viewport = { 0, 0, kOffscreenSize, kOffscreenSize };

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    // Metal releases staging buffers back to mFreeStages in the MTLCommandBuffer completion handler.
    for (int i = 0; i < 1000 && MetalSkipFrameTestPeer::usedStageCount(*bufferPool) > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(MetalSkipFrameTestPeer::usedStageCount(*bufferPool), 0u);
    ASSERT_GE(MetalSkipFrameTestPeer::freeStageCount(*bufferPool), 1u);

    uint64_t const frameBeforeKeep = MetalSkipFrameTestPeer::currentFrame(*bufferPool);
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    executeCommands();

    EXPECT_GE(MetalSkipFrameTestPeer::freeStageCount(*bufferPool), 1u);
    EXPECT_EQ(MetalSkipFrameTestPeer::currentFrame(*bufferPool), frameBeforeKeep);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    executeCommands();

    EXPECT_EQ(MetalSkipFrameTestPeer::freeStageCount(*bufferPool), 0u);

    // Verify rendering continues to work after pool eviction.
    shader.uploadUniform(api, ubo, SimpleMaterialParams{
            .color = float4(0, 1, 0, 1),
            .scaleMinusOne = float4(1, 1, -0.5, 0),
            .offset = float4(0, 0, 0, 0),
    });
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();
}

} // namespace test
