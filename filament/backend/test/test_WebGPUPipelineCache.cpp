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
#include "Workarounds.h"

#include "webgpu/WebGPUDriver.h"
#include "webgpu/WebGPUPipelineCache.h"
#include "webgpu/WebGPUVertexBufferInfo.h"

#include <backend/DriverEnums.h>
#include <backend/TargetBufferInfo.h>

#include <utils/CString.h>
#include <utils/Hash.h>

#include <math/vec2.h>
#include <math/vec4.h>

#include <gtest/gtest.h>
#include <webgpu/webgpu_cpp.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct WebGPUPipelineCacheTestPeer {
    using Key = WebGPUPipelineCache::RenderPipelineKey;
    using KeyEqual = WebGPUPipelineCache::RenderPipelineKeyEqual;
    using KeyHash = utils::hash::MurmurHashFn<Key>;

    static Key buildKey(WebGPUPipelineCache::RenderPipelineRequest const& request) {
        Key key{};
        WebGPUPipelineCache::populateKey(request, key);
        return key;
    }

    static bool equal(Key const& a, Key const& b) {
        return KeyEqual{}(a, b);
    }

    static uint32_t hash(Key const& key) {
        return KeyHash{}(key);
    }

    static size_t cachedPipelineCount(WebGPUDriver const& driver) noexcept {
        return driver.mPipelineCache.mRenderPipelines.size();
    }
};

namespace {

using Peer = WebGPUPipelineCacheTestPeer;

struct RequestFixture {
    utils::CString label{ "test" };
    wgpu::ShaderModule vertexShader{};
    wgpu::ShaderModule fragmentShader{};
    wgpu::PipelineLayout pipelineLayout{};
    std::vector<wgpu::VertexAttribute> attributes = {
        { .format = wgpu::VertexFormat::Float32x3, .offset = 0, .shaderLocation = 0 },
        { .format = wgpu::VertexFormat::Float32x2, .offset = 12, .shaderLocation = 1 },
    };
    std::vector<wgpu::VertexBufferLayout> layouts;
    PrimitiveType primitiveType = PrimitiveType::TRIANGLES;
    RasterState rasterState{};
    StencilState stencilState{};
    PolygonOffset polygonOffset{};
    TargetBufferFlags targetRenderFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
    uint8_t multisampleCount = 1;
    wgpu::TextureFormat depthStencilFormat = wgpu::TextureFormat::Depth24Plus;
    std::array<wgpu::TextureFormat, MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT> colorFormats = {
        wgpu::TextureFormat::RGBA8Unorm,
    };
    uint8_t colorFormatCount = 1;

    RequestFixture() {
        layouts.push_back({
            .stepMode = wgpu::VertexStepMode::Vertex,
            .arrayStride = 20,
            .attributeCount = attributes.size(),
            .attributes = attributes.data(),
        });
    }

    WebGPUPipelineCache::RenderPipelineRequest makeRequest() const {
        return {
            .label = label,
            .vertexShaderModule = vertexShader,
            .fragmentShaderModule = fragmentShader,
            .vertexBufferLayoutCount = layouts.size(),
            .vertexBufferLayouts = layouts.data(),
            .pipelineLayout = pipelineLayout,
            .primitiveType = primitiveType,
            .rasterState = rasterState,
            .stencilState = stencilState,
            .polygonOffset = polygonOffset,
            .targetRenderFlags = targetRenderFlags,
            .multisampleCount = multisampleCount,
            .depthStencilFormat = depthStencilFormat,
            .colorFormatCount = colorFormatCount,
            .colorFormats = colorFormats.data(),
        };
    }
};

wgpu::Limits makeDefaultLimits() {
    wgpu::Limits limits{};
    limits.maxVertexBuffers = MAX_VERTEX_BUFFER_COUNT;
    limits.maxVertexAttributes = MAX_VERTEX_ATTRIBUTE_COUNT;
    return limits;
}

} // namespace

TEST(WebGPUPipelineCacheKey, CompactSizeAndIdenticalKeyEquality) {
    EXPECT_EQ(sizeof(Peer::Key), 3 * sizeof(void*) + 96);
    EXPECT_EQ(sizeof(Peer::Key) % 4, 0u);

    RequestFixture fixture;
    Peer::Key const keyA = Peer::buildKey(fixture.makeRequest());
    Peer::Key const keyB = Peer::buildKey(fixture.makeRequest());
    EXPECT_TRUE(Peer::equal(keyA, keyB));
    EXPECT_EQ(Peer::hash(keyA), Peer::hash(keyB));
}

TEST(WebGPUPipelineCacheKey, DifferentBufferOffsetsInSharedBufferProduceSameKey) {
    wgpu::Limits const limits = makeDefaultLimits();

    AttributeArray attrsA{};
    attrsA[0] = { .offset = 0, .stride = 12, .buffer = 0, .type = ElementType::FLOAT3 };
    attrsA[1] = { .offset = 1024, .stride = 8, .buffer = 0, .type = ElementType::FLOAT2 };

    // Same layout, packed at different offsets in the same shared buffer (as in glTF).
    AttributeArray attrsB{};
    attrsB[0] = { .offset = 4096, .stride = 12, .buffer = 0, .type = ElementType::FLOAT3 };
    attrsB[1] = { .offset = 8192, .stride = 8, .buffer = 0, .type = ElementType::FLOAT2 };

    WebGPUVertexBufferInfo const infoA(1, 2, attrsA, limits);
    WebGPUVertexBufferInfo const infoB(1, 2, attrsB, limits);

    ASSERT_EQ(infoA.getWebGPUSlotBindingInfos().size(), 2u);
    ASSERT_EQ(infoB.getWebGPUSlotBindingInfos().size(), 2u);
    EXPECT_NE(infoA.getWebGPUSlotBindingInfos()[0].bufferOffset,
            infoB.getWebGPUSlotBindingInfos()[0].bufferOffset);
    EXPECT_NE(infoA.getWebGPUSlotBindingInfos()[1].bufferOffset,
            infoB.getWebGPUSlotBindingInfos()[1].bufferOffset);

    RequestFixture fixtureA;
    fixtureA.layouts.assign(infoA.getVertexBufferLayouts(),
            infoA.getVertexBufferLayouts() + infoA.getVertexBufferLayoutCount());

    RequestFixture fixtureB;
    fixtureB.layouts.assign(infoB.getVertexBufferLayouts(),
            infoB.getVertexBufferLayouts() + infoB.getVertexBufferLayoutCount());

    Peer::Key const keyA = Peer::buildKey(fixtureA.makeRequest());
    Peer::Key const keyB = Peer::buildKey(fixtureB.makeRequest());
    EXPECT_TRUE(Peer::equal(keyA, keyB));
    EXPECT_EQ(Peer::hash(keyA), Peer::hash(keyB));
}

TEST(WebGPUPipelineCacheKey, VertexLayoutDifferencesProduceDistinctKeys) {
    RequestFixture const base;
    Peer::Key const baseKey = Peer::buildKey(base.makeRequest());

    // Different arrayStride (including max repacked stride of 256).
    {
        RequestFixture mod = base;
        mod.layouts[0].arrayStride = 256;
        EXPECT_FALSE(Peer::equal(baseKey, Peer::buildKey(mod.makeRequest())));
    }

    // Different attribute interleaved offset (including non-multiple-of-4 offset).
    {
        RequestFixture mod = base;
        mod.attributes[1].offset = 14;
        mod.layouts[0].attributes = mod.attributes.data();
        EXPECT_FALSE(Peer::equal(baseKey, Peer::buildKey(mod.makeRequest())));
    }

    // Different attribute format.
    {
        RequestFixture mod = base;
        mod.attributes[1].format = wgpu::VertexFormat::Float16x2;
        mod.layouts[0].attributes = mod.attributes.data();
        EXPECT_FALSE(Peer::equal(baseKey, Peer::buildKey(mod.makeRequest())));
    }

    // Different shaderLocation.
    {
        RequestFixture mod = base;
        mod.attributes[1].shaderLocation = 2;
        mod.layouts[0].attributes = mod.attributes.data();
        EXPECT_FALSE(Peer::equal(baseKey, Peer::buildKey(mod.makeRequest())));
    }

    // Different bufferIndex (split across 2 slots vs 1 slot).
    {
        RequestFixture mod = base;
        mod.layouts.clear();
        mod.layouts.push_back({
            .stepMode = wgpu::VertexStepMode::Vertex,
            .arrayStride = 12,
            .attributeCount = 1,
            .attributes = &mod.attributes[0],
        });
        mod.layouts.push_back({
            .stepMode = wgpu::VertexStepMode::Vertex,
            .arrayStride = 20,
            .attributeCount = 1,
            .attributes = &mod.attributes[1],
        });
        EXPECT_FALSE(Peer::equal(baseKey, Peer::buildKey(mod.makeRequest())));
    }

    // 0 buffers vs 1 buffer with arrayStride == 0.
    {
        RequestFixture empty;
        empty.layouts.clear();
        RequestFixture zeroStride;
        zeroStride.layouts.clear();
        zeroStride.layouts.push_back({
            .stepMode = wgpu::VertexStepMode::Vertex,
            .arrayStride = 0,
            .attributeCount = 0,
            .attributes = nullptr,
        });
        EXPECT_FALSE(Peer::equal(Peer::buildKey(empty.makeRequest()),
                Peer::buildKey(zeroStride.makeRequest())));
    }
}

TEST(WebGPUPipelineCacheKey, AttributeOrderIsCanonicalizedByShaderLocation) {
    RequestFixture a;
    RequestFixture b;
    b.attributes = {
        { .format = wgpu::VertexFormat::Float32x2, .offset = 12, .shaderLocation = 1 },
        { .format = wgpu::VertexFormat::Float32x3, .offset = 0, .shaderLocation = 0 },
    };
    b.layouts[0].attributes = b.attributes.data();

    EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
}

TEST(WebGPUPipelineCacheKey, PipelineStateDifferencesProduceDistinctKeys) {
    RequestFixture base;
    base.targetRenderFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH_AND_STENCIL;
    base.depthStencilFormat = wgpu::TextureFormat::Depth24PlusStencil8;
    base.stencilState.stencilWrite = true;
    base.multisampleCount = 4;
    Peer::Key const baseKey = Peer::buildKey(base.makeRequest());

    auto expectDiff = [&](auto mutate) {
        RequestFixture mod = base;
        mutate(mod);
        EXPECT_FALSE(Peer::equal(baseKey, Peer::buildKey(mod.makeRequest())));
    };

    expectDiff([](auto& f) { f.primitiveType = PrimitiveType::LINES; });
    expectDiff([](auto& f) { f.rasterState.culling = CullingMode::FRONT; });
    expectDiff([](auto& f) { f.rasterState.inverseFrontFaces = true; });
    expectDiff([](auto& f) { f.rasterState.depthWrite = true; });
    expectDiff([](auto& f) { f.rasterState.depthFunc = SamplerCompareFunc::G; });
    expectDiff([](auto& f) { f.rasterState.depthClamp = true; });
    expectDiff([](auto& f) { f.rasterState.alphaToCoverage = true; });
    expectDiff([](auto& f) { f.multisampleCount = 1; });
    expectDiff([](auto& f) { f.depthStencilFormat = wgpu::TextureFormat::Depth32FloatStencil8; });
    expectDiff([](auto& f) { f.targetRenderFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH; });
    expectDiff([](auto& f) { f.targetRenderFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::STENCIL; });
    expectDiff([](auto& f) { f.polygonOffset.constant = 1.0f; });
    expectDiff([](auto& f) { f.polygonOffset.slope = 2.0f; });
    expectDiff([](auto& f) { f.stencilState.front.stencilFunc = SamplerCompareFunc::E; });
    expectDiff([](auto& f) { f.stencilState.front.stencilOpStencilFail = StencilOperation::REPLACE; });
    expectDiff([](auto& f) { f.stencilState.front.stencilOpDepthFail = StencilOperation::INCR; });
    expectDiff([](auto& f) { f.stencilState.front.stencilOpDepthStencilPass = StencilOperation::DECR; });
    expectDiff([](auto& f) { f.stencilState.back.stencilFunc = SamplerCompareFunc::NE; });
    expectDiff([](auto& f) { f.stencilState.back.stencilOpStencilFail = StencilOperation::ZERO; });
    expectDiff([](auto& f) { f.stencilState.back.stencilOpDepthFail = StencilOperation::INVERT; });
    expectDiff([](auto& f) { f.stencilState.back.stencilOpDepthStencilPass = StencilOperation::INCR_WRAP; });
    expectDiff([](auto& f) { f.stencilState.front.readMask = 0x0F; });
    expectDiff([](auto& f) { f.stencilState.front.writeMask = 0x0F; });
    expectDiff([](auto& f) { f.stencilState.stencilWrite = false; });
}

TEST(WebGPUPipelineCacheKey, UnusedStateIsCanonicalized) {
    // Color-only pass ignores depth, stencil, depthStencilFormat, and polygonOffset.
    {
        RequestFixture a;
        a.targetRenderFlags = TargetBufferFlags::COLOR0;
        RequestFixture b = a;
        b.depthStencilFormat = wgpu::TextureFormat::Depth32FloatStencil8;
        b.rasterState.depthWrite = true;
        b.rasterState.depthFunc = SamplerCompareFunc::G;
        b.polygonOffset.constant = 3.0f;
        b.polygonOffset.slope = 2.0f;
        b.stencilState.stencilWrite = true;
        b.stencilState.front.stencilFunc = SamplerCompareFunc::E;
        b.stencilState.front.readMask = 0x55;
        b.stencilState.front.writeMask = 0xAA;
        EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
    }

    // alphaToCoverage is ignored when multisampleCount <= 1.
    {
        RequestFixture a;
        a.multisampleCount = 1;
        a.rasterState.alphaToCoverage = false;
        RequestFixture b = a;
        b.rasterState.alphaToCoverage = true;
        EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
    }

    // stencilWrite == false ignores front.writeMask.
    {
        RequestFixture a;
        a.targetRenderFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::STENCIL;
        a.depthStencilFormat = wgpu::TextureFormat::Stencil8;
        a.stencilState.stencilWrite = false;
        a.stencilState.front.writeMask = 0xFF;
        RequestFixture b = a;
        b.stencilState.front.writeMask = 0x0F;
        EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
    }

    // -0.0f and +0.0f polygonOffset.slope hash identically.
    {
        RequestFixture a;
        a.polygonOffset.slope = 0.0f;
        RequestFixture b = a;
        b.polygonOffset.slope = -0.0f;
        EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
    }

    // TargetBufferFlags color bits do not affect pipeline creation when colorFormats match.
    {
        RequestFixture a;
        a.targetRenderFlags = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        RequestFixture b = a;
        b.targetRenderFlags = TargetBufferFlags::COLOR1 | TargetBufferFlags::DEPTH;
        EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
    }

    // Without a fragment shader, color target formats, colorWrite, and blend state are ignored.
    {
        RequestFixture a;
        a.colorFormatCount = 1;
        a.colorFormats[0] = wgpu::TextureFormat::RGBA8Unorm;
        a.rasterState.colorWrite = false;
        RequestFixture b = a;
        b.colorFormatCount = 2;
        b.colorFormats[0] = wgpu::TextureFormat::BGRA8Unorm;
        b.colorFormats[1] = wgpu::TextureFormat::RGBA16Float;
        b.rasterState.colorWrite = true;
        b.rasterState.blendFunctionSrcRGB = BlendFunction::SRC_ALPHA;
        b.rasterState.blendFunctionDstRGB = BlendFunction::ONE_MINUS_SRC_ALPHA;
        EXPECT_TRUE(Peer::equal(Peer::buildKey(a.makeRequest()), Peer::buildKey(b.makeRequest())));
    }
}

TEST_F(BackendTest, WebGPUSharedVertexBufferOffsetReusesPipeline) {
    SKIP_IF_NOT(Backend::WEBGPU, "WebGPU-specific pipeline cache deduplication test");

    auto& api = getDriverApi();
    auto& wgpuDriver = static_cast<WebGPUDriver&>(getDriver());
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    constexpr uint32_t kSize = 64;
    auto colorTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE TEXTURE_USAGE_READ_PIXELS));
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    auto ubo = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    shader.uploadUniform(api, ubo, SimpleMaterialParams{
            .color = float4(0, 1, 0, 1),
            .scaleMinusOne = float4(0, 0, 0, 0),
            .offset = float4(0, 0, 0, 0),
    });

    // Pack two disjoint triangles at different byte offsets in one shared BufferObject (as glTF
    // assets do). Left half: offset 0; right half: offset 256.
    constexpr uint32_t kSecondOffset = 256;
    constexpr uint32_t kBufferSize = kSecondOffset + sizeof(float2) * 3;
    std::vector<uint8_t> vertexBytes(kBufferSize, 0);
    float2 const leftTri[3] = { { -1.0f, -1.0f }, { -0.1f, -1.0f }, { -0.5f, 1.0f } };
    float2 const rightTri[3] = { { 0.1f, -1.0f }, { 1.0f, -1.0f }, { 0.5f, 1.0f } };
    memcpy(vertexBytes.data(), leftTri, sizeof(leftTri));
    memcpy(vertexBytes.data() + kSecondOffset, rightTri, sizeof(rightTri));

    auto sharedVbo = addCleanup(api.createBufferObject(kBufferSize, BufferObjectBinding::VERTEX,
            BufferUsage::STATIC));
    {
        void* copy = malloc(kBufferSize);
        memcpy(copy, vertexBytes.data(), kBufferSize);
        api.updateBufferObject(sharedVbo,
                BufferDescriptor(copy, kBufferSize, [](void* p, size_t, void*) { free(p); }), 0);
    }

    static constexpr uint32_t kIndices[3] = { 0, 1, 2 };
    auto ibo = addCleanup(api.createIndexBuffer(ElementType::UINT, 3, BufferUsage::STATIC));
    api.updateIndexBuffer(ibo, BufferDescriptor(kIndices, sizeof(kIndices)), 0);

    AttributeArray attrsLeft{};
    attrsLeft[0] = {
        .offset = 0,
        .stride = sizeof(float2),
        .buffer = 0,
        .type = ElementType::FLOAT2,
    };
    AttributeArray attrsRight = attrsLeft;
    attrsRight[0].offset = kSecondOffset;

    auto vbiLeft = addCleanup(api.createVertexBufferInfo(1, 1, attrsLeft));
    auto vbLeft = addCleanup(api.createVertexBuffer(3, vbiLeft));
    api.setVertexBufferObject(vbLeft, 0, sharedVbo);
    auto rpLeft = addCleanup(api.createRenderPrimitive(vbLeft, ibo, PrimitiveType::TRIANGLES));

    auto vbiRight = addCleanup(api.createVertexBufferInfo(1, 1, attrsRight));
    auto vbRight = addCleanup(api.createVertexBuffer(3, vbiRight));
    api.setVertexBufferObject(vbRight, 0, sharedVbo);
    auto rpRight = addCleanup(api.createRenderPrimitive(vbRight, ibo, PrimitiveType::TRIANGLES));

    RenderPassParams params = getClearColorDepthRenderPass(double4(0, 0, 0, 1));
    params.flags.clear = TargetBufferFlags::COLOR;
    params.viewport = { 0, 0, kSize, kSize };
    PipelineState ps = getColorWritePipelineState();
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;

    flushAndWait();
    size_t const pipelinesBefore = Peer::cachedPipelineCount(wgpuDriver);

    std::vector<uint8_t> pixels(kSize * kSize * 4, 0);
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, params);

        shader.bindUniform<SimpleMaterialParams>(api, ubo);
        ps.vertexBufferInfo = vbiLeft;
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpLeft);
        api.draw2(0, 3, 1);

        shader.bindUniform<SimpleMaterialParams>(api, ubo);
        ps.vertexBufferInfo = vbiRight;
        api.bindPipeline(ps);
        api.bindRenderPrimitive(rpRight);
        api.draw2(0, 3, 1);

        api.endRenderPass();

        PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE, [](void*, size_t, void*) {});
        api.readPixels(rt, 0, 0, kSize, kSize, std::move(pbd));
        api.commit(swapChain);
    }
    flushAndWait();

    size_t const pipelinesAfter = Peer::cachedPipelineCount(wgpuDriver);
    EXPECT_EQ(pipelinesAfter - pipelinesBefore, 1u)
            << "Meshes at different bufferOffsets in a shared buffer should reuse one pipeline";

    // Verify both triangles actually rendered at their distinct screen positions.
    auto pixelAt = [&](uint32_t x, uint32_t y) {
        size_t const idx = (y * kSize + x) * 4;
        return std::array<uint8_t, 4>{ pixels[idx], pixels[idx + 1], pixels[idx + 2],
            pixels[idx + 3] };
    };
    auto const leftPixel = pixelAt(kSize / 4, kSize / 4);
    auto const centerPixel = pixelAt(kSize / 2, kSize / 2);
    auto const rightPixel = pixelAt(3 * kSize / 4, kSize / 4);

    EXPECT_EQ(leftPixel[1], 255);
    EXPECT_EQ(centerPixel[1], 0);
    EXPECT_EQ(rightPixel[1], 255);
}

} // namespace test
