/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include "BackendTestUtils.h"
#include "Lifetimes.h"
#include "Shader.h"
#include "SharedShaders.h"
#include "SharedShadersConstants.h"
#include "Skip.h"
#include "TrianglePrimitive.h"
#include "Workarounds.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <utils/debug.h>
#include <utils/Hash.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

using namespace filament;
using namespace filament::backend;

#ifndef FILAMENT_IOS

#include <imageio/ImageEncoder.h>
#include <image/ColorTransform.h>

using namespace image;
#endif

namespace {

////////////////////////////////////////////////////////////////////////////////////////////////////
// Shaders
////////////////////////////////////////////////////////////////////////////////////////////////////

std::string fragmentFloat(R"(#version 450 core

layout(location = 0) out vec4 fragColor;

void main() {
    fragColor = vec4(1.0);
}

)");

std::string fragmentUint(R"(#version 450 core

layout(location = 0) out uvec4 fragColor;

void main() {
    fragColor = uvec4(1);
}

)");

// Samples a 16-pixel-wide render target as four 4-pixel-wide columns, where column i shows layer i
// of a 3D texture.
std::string fragmentFetch3DLayerColumns(R"(#version 450 core

layout(location = 0) out vec4 fragColor;

layout(binding = 0, set = 0) uniform sampler3D test_tex;

void main() {
    fragColor = texelFetch(test_tex, ivec3(0, 0, int(gl_FragCoord.x) / 4), 0);
}

)");

// Draws a deterministic 4x4 tile pattern varying with x, y, frame, and target index.
std::string fragmentReadbackPatternRgba(R"(#version 450 core
precision mediump int;
precision highp float;

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 fragColor;

layout(binding = 0, set = 0) uniform Params {
    highp vec4 seed;
} params;

void main() {
    int tx = int(clamp(floor(uv.x * 4.0), 0.0, 3.0));
    // Symmetric in y so the pattern matches regardless of backend readPixels row orientation.
    int ty = int(clamp(floor(abs(uv.y - 0.5) * 8.0), 0.0, 3.0));
    int f = int(params.seed.x + 0.5);
    int t = int(params.seed.y + 0.5);
    int r = ((f * 3 + tx * 2 + 1) & 15) * 17;
    int g = ((t * 5 + ty * 3 + 2) & 15) * 17;
    int b = ((f + t * 2 + tx + ty) & 15) * 17;
    fragColor = vec4(float(r) / 255.0, float(g) / 255.0, float(b) / 255.0, 1.0);
}

)");

}

namespace test {

class ReadPixelsTest : public BackendTest {
public:
    ReadPixelsTest() {
        // Expect a square screen
        EXPECT_THAT(screenWidth(), ::testing::Eq(screenHeight()));
    }

    bool readPixelsFinished = false;
};

TEST_F(ReadPixelsTest, ReadPixels) {
    // These test scenarios use a known hash of the result pixel buffer to decide pass / fail,
    // asserting an exact pixel-for-pixel match. So far, rendering on macOS and iPhone have had
    // deterministic results. Take this test with a grain of salt, however, as other platform / GPU
    // combinations may vary ever-so-slightly, which would cause this test to fail.

    const size_t renderTargetBaseSize = screenWidth();

    struct TestCase {
        explicit TestCase(size_t renderTargetBaseSize)
            : renderTargetBaseSize(renderTargetBaseSize) {}

        size_t renderTargetBaseSize;

        const char* testName = "readPixels_normal";

        // The murmur3 hash of the read pixel buffer result, used to determine success.
        uint32_t hash = 0x899fb4a9;

        // The number of mip levels in the texture we're rendering into.
        size_t mipLevels = 1;

        // The mip level to render into. Must be < mipLevels.
        size_t mipLevel = 0;

        // The number of samples for MSAA rendering.
        size_t samples = 1;

        // The size of the actual render target, taking mip level into account;
        size_t getRenderTargetSize() const {
            return std::max(size_t(1), renderTargetBaseSize >> mipLevel);
        }

        // The rect that read pixels will read from.
        struct Rect {
            size_t x, y, width, height;
        } readRect = { 0, 0, renderTargetBaseSize, renderTargetBaseSize };

        // The size of the pixel buffer read pixels will write into.
        size_t bufferDimension = getRenderTargetSize();

        size_t getBufferSizeBytes() const {
            return bufferDimension * bufferDimension * getBytesPerPixels();
        }

        size_t getBytesPerPixels() const {
            int bpp;
            size_t components;
            getPixelInfo(format, type, components, bpp);
            return bpp;
        };

        // The offset and stride set on the pixel buffer.
        size_t left = 0, top = 0, alignment = 1;

        // If true, use the default RT to render into the SwapChain as opposed to a texture.
        bool useDefaultRT = false;

        size_t getPixelBufferStride() const {
            return bufferDimension;
        }

        void exportScreenshot(void* pixelData) const {
#ifndef FILAMENT_IOS
            const size_t width = readRect.width, height = readRect.height;
            LinearImage image(width, height, 4);
            if (format == PixelDataFormat::RGBA && type == PixelDataType::UBYTE) {
                if (top == 0 && left == 0 && renderTargetBaseSize == readRect.width) {
                    image = toLinearWithAlpha<uint8_t>(width, height, width * 4, (uint8_t*)pixelData);
                } else {
                    float* pixelRef = image.getPixelRef();
                    size_t const bpp = getBytesPerPixels();
                    size_t const bpr = bpp * bufferDimension;
                    for (size_t l = left; l < left + width; ++l) {
                        for (size_t t = top; t < top + height; ++t) {
                            for (size_t c = 0; c < 4; ++c) {
                                pixelRef[c + (l - left) * 4 + ((t - top) * 4 * width)] =
                                        ((uint8_t*)pixelData)[c + l * bpp + t * bpr] / 255.0f;
                            }
                        }
                    }
                }
            }
            if (format == PixelDataFormat::RGBA && type == PixelDataType::FLOAT) {
                memcpy(image.getPixelRef(), pixelData, width * height * sizeof(math::float4));
            }
            std::string png = std::string(testName) + ".png";
            std::filesystem::path path = ScreenshotParams::actualDirectoryPath();
            path.append(png);
            std::ofstream outputStream(path.c_str(), std::ios::binary | std::ios::trunc);
            ImageEncoder::encode(outputStream, ImageEncoder::Format::PNG, image, "", png);
#endif
        }

        // The format and type for the readPixels call.
        PixelDataFormat format = PixelDataFormat::RGBA;
        PixelDataType type = PixelDataType::UBYTE;

        // The texture format of the render target.
        TextureFormat textureFormat = TextureFormat::RGBA8;
    };

    // The normative read pixels test case. Render a white triangle over a blue background and read
    // the full viewport into a pixel buffer.
    TestCase const t0(renderTargetBaseSize);
    TestCase::Rect const subregionRect = {
        .x = 90,
        .y = 403,
        .width = 64,
        .height = 64,
    };

    // Check that a subregion of the render target can be read into a pixel buffer.
    TestCase t2(renderTargetBaseSize);
    t2.testName = "readPixels_subregion";
    t2.readRect = subregionRect;
    t2.bufferDimension = 64;
    t2.hash = 0xcba7675a;

    // Check that readPixels works when rendering into and reading from a mip level.
    TestCase t3(renderTargetBaseSize);
    t3.testName = "readPixels_mip";
    t3.mipLevels = 4;
    t3.mipLevel = 2;
    t3.bufferDimension = t3.getRenderTargetSize();
    t3.readRect.width = t3.getRenderTargetSize();
    t3.readRect.height = t3.getRenderTargetSize();
    t3.hash = 0xe6fa6c55;

    // Check that readPixels can return pixels in floating point RGBA format.
    TestCase t4(renderTargetBaseSize);
    t4.testName = "readPixels_float";
    t4.format = PixelDataFormat::RGBA;
    t4.type = PixelDataType::FLOAT;
    t4.hash = 0xd8f5a7df;

    // Check that readPixels can read a region of the render target into a subregion of a large
    // buffer.
    const size_t actualBufferSize = renderTargetBaseSize * 2;
    constexpr size_t readOffset = 64;;

    assert_invariant(renderTargetBaseSize + readOffset < actualBufferSize);
    TestCase t5(renderTargetBaseSize);
    t5.testName = "readPixels_subbuffer";
    t5.readRect = subregionRect;
    t5.bufferDimension = actualBufferSize;
    t5.left = readOffset;
    t5.top = readOffset;
    t5.hash = 0x64585D10;

    // Check that readPixels works with integer formats.
    TestCase t6(renderTargetBaseSize);
    t6.testName = "readPixels_UINT";
    t6.format = PixelDataFormat::R_INTEGER;
    t6.type = PixelDataType::UINT;
    t6.textureFormat = TextureFormat::R32UI;
    t6.hash = 0x9d91227;

    // Check that readPixels works with half formats.
    TestCase t7(renderTargetBaseSize);
    t7.testName = "readPixels_half";
    t7.format = PixelDataFormat::RG;
    t7.type = PixelDataType::HALF;
    t7.textureFormat = TextureFormat::RG16F;
    t7.hash = 3726805703;

    // Check that readPixels works when rendering into the SwapChain.
    // This requires that the test runner's native window size is 512x512.
    TestCase t8(renderTargetBaseSize);
    t8.testName = "readPixels_swapchain";
    t8.useDefaultRT = true;

    TestCase const testCases[] = { t0, t2, t3, t4, t5, t6, t7, t8 };

    DriverApi& api = getDriverApi();

    std::string vertexShader = SharedShaders::getVertexShaderText(VertexShaderType::Noop,
            ShaderUniformType::None);
    Shader floatShader(api, *mCleanup, ShaderConfig{
            .vertexShader = vertexShader,
            .fragmentShader = fragmentFloat,
            .uniforms = {}
    });
    Shader uintShader(api, *mCleanup, ShaderConfig{
            .vertexShader = vertexShader,
            .fragmentShader = fragmentUint,
            .uniforms = {}
    });

    for (const auto& t: testCases) {
        // Create a platform-specific SwapChain and make it current.
        Handle<HwSwapChain> swapChain;
        if (t.useDefaultRT) {
            swapChain = addCleanup(createSwapChain());
        } else {
            swapChain = addCleanup(api.createSwapChainHeadless(t.getRenderTargetSize(),
                    t.getRenderTargetSize(), 0));
        }

        api.makeCurrent(swapChain, swapChain);

        // Create a Texture and RenderTarget to render into.
        auto usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
        Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D,
                t.mipLevels, t.textureFormat, 1, renderTargetBaseSize, renderTargetBaseSize, 1,
                usage));

        Handle<HwRenderTarget> renderTarget;
        if (t.useDefaultRT) {
            // The width and height must match the width and height of the respective mip
            // level (at least for OpenGL).
            renderTarget = addCleanup(api.createDefaultRenderTarget());
        } else {
            // The width and height must match the width and height of the respective mip
            // level (at least for OpenGL).
            renderTarget = addCleanup(api.createRenderTarget(
                    TargetBufferFlags::COLOR, t.getRenderTargetSize(),
                    t.getRenderTargetSize(), t.samples, 0, {{ texture, uint8_t(t.mipLevel) }}, {},
                    {}));
        }

        TrianglePrimitive const triangle(api);

        RenderPassParams params = getClearColorDepthRenderPass(math::float4(0, 0, 1, 1));
        params.viewport.width = t.getRenderTargetSize();
        params.viewport.height = t.getRenderTargetSize();

        api.makeCurrent(swapChain, swapChain);
        api.beginFrame(0, 0, 0);

        // Render a white triangle over blue.
        api.beginRenderPass(renderTarget, params);

        PipelineState state = getColorWritePipelineState();
        if (isUnsignedIntFormat(t.textureFormat)) {
            uintShader.addProgramToPipelineState(state);
        } else {
            floatShader.addProgramToPipelineState(state);
        }
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = triangle.getVertexBufferInfo();
        api.bindPipeline(state);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);

        api.endRenderPass();

        if (t.mipLevel > 0) {
            // Render red to the first mip level to check that the backend is actually reading the
            // correct mip.
            RenderPassParams p = params;
            Handle<HwRenderTarget> mipLevelOneRT = addCleanup(api.createRenderTarget(
                    TargetBufferFlags::COLOR, renderTargetBaseSize, renderTargetBaseSize, 1, 0,
                    {{ texture }}, {}, {}));
            p.clearColor = math::double4{ 1.0, 0.0, 0.0, 1.0 };
            api.beginRenderPass(mipLevelOneRT, p);
            api.endRenderPass();
        }

        // Read pixels.
        void* buffer = calloc(1, t.getBufferSizeBytes());

        PixelBufferDescriptor descriptor(buffer, t.getBufferSizeBytes(), t.format, t.type,
                t.alignment, t.left, t.top, t.getPixelBufferStride(), [](void* buffer, size_t size,
                        void* user) {
                    const auto* test = (const TestCase*)user;
                    assert_invariant(test);

                    test->exportScreenshot(buffer);

                    // Hash the contents of the buffer and check that they match.
                    uint32_t hash = utils::hash::murmur3((const uint32_t*)buffer, size / 4, 0);

                    ASSERT_EQ(test->hash, hash) << test->testName <<
                                                " failed: hashes do not match." << std::endl;

                    free(buffer);
                }, (void*)&t);

        api.readPixels(renderTarget, t.readRect.x, t.readRect.y, t.readRect.width,
                t.readRect.height, std::move(descriptor));

        // Now render red over what was just rendered. This ensures that readPixels captures the
        // state of rendering between render passes.
        params.clearColor = math::double4{ 1.0, 0.0, 0.0, 1.0 };
        api.beginRenderPass(renderTarget, params);
        api.endRenderPass();

        api.commit(swapChain);
        api.endFrame(0);
    }
    flushAndWait();
}

TEST_F(ReadPixelsTest, ReadPixelsUintClear) {
    // Exercises the integer-format clear path end-to-end: verifies that a uint32 value placed into
    // the `double4` clearColor round-trips bit-exact onto a `R32UI` attachment (i.e., the GL /
    // Vulkan backend selects the matching `glClearBufferuiv` / `VkClearColorValue::uint32` arm
    // based on the attachment's TextureFormat).
    constexpr size_t renderTargetSize = 16;
    uint32_t const expectedValue = 0xCAFEBABEu;

    DriverApi& api = getDriverApi();

    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(
            renderTargetSize, renderTargetSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::R32UI, 1, renderTargetSize, renderTargetSize, 1, usage));

    Handle<HwRenderTarget> const renderTarget = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR, renderTargetSize, renderTargetSize, 1, 0,
            {{ texture }}, {}, {}));

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport.width = renderTargetSize;
    params.viewport.height = renderTargetSize;
    // R32UI is single-channel; only the first component reaches the texture.
    params.clearColor = math::uint4{ expectedValue, 0u, 0u, 0u };

    api.beginFrame(0, 0, 0);
    api.beginRenderPass(renderTarget, params);
    api.endRenderPass();

    constexpr size_t pixelCount = renderTargetSize * renderTargetSize;
    constexpr size_t bufferSizeBytes = pixelCount * sizeof(uint32_t);
    void* buffer = calloc(1, bufferSizeBytes);

    PixelBufferDescriptor descriptor(buffer, bufferSizeBytes, PixelDataFormat::R_INTEGER,
            PixelDataType::UINT, 1, 0, 0, renderTargetSize,
            [](void* b, size_t size, void* user) {
                uint32_t const expected = *(uint32_t const*)user;
                uint32_t const* px = (uint32_t const*)b;
                size_t const count = size / sizeof(uint32_t);
                for (size_t i = 0; i < count; ++i) {
                    EXPECT_EQ(px[i], expected) << "pixel " << i;
                }
                free(b);
            }, (void*)&expectedValue);

    api.readPixels(renderTarget, 0, 0, renderTargetSize, renderTargetSize, std::move(descriptor));
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();
}

TEST_F(ReadPixelsTest, ReadPixelsIntClear) {
    // Sibling of ReadPixelsUintClear: INT clear into a R32I attachment, using INT_MIN so the value
    // cannot accidentally round-trip through a UINT or FLOAT path.
    constexpr size_t renderTargetSize = 16;
    int32_t const expectedValue = std::numeric_limits<int32_t>::min();

    DriverApi& api = getDriverApi();

    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(
            renderTargetSize, renderTargetSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
    Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::R32I, 1, renderTargetSize, renderTargetSize, 1, usage));

    Handle<HwRenderTarget> const renderTarget = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR, renderTargetSize, renderTargetSize, 1, 0,
            {{ texture }}, {}, {}));

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.viewport.width = renderTargetSize;
    params.viewport.height = renderTargetSize;
    params.clearColor = math::int4{ expectedValue, 0, 0, 0 };

    api.beginFrame(0, 0, 0);
    api.beginRenderPass(renderTarget, params);
    api.endRenderPass();

    constexpr size_t pixelCount = renderTargetSize * renderTargetSize;
    constexpr size_t bufferSizeBytes = pixelCount * sizeof(int32_t);
    void* buffer = calloc(1, bufferSizeBytes);

    PixelBufferDescriptor descriptor(buffer, bufferSizeBytes, PixelDataFormat::R_INTEGER,
            PixelDataType::INT, 1, 0, 0, renderTargetSize,
            [](void* b, size_t size, void* user) {
                int32_t const expected = *(int32_t const*)user;
                int32_t const* px = (int32_t const*)b;
                size_t const count = size / sizeof(int32_t);
                for (size_t i = 0; i < count; ++i) {
                    EXPECT_EQ(px[i], expected) << "pixel " << i;
                }
                free(b);
            }, (void*)&expectedValue);

    api.readPixels(renderTarget, 0, 0, renderTargetSize, renderTargetSize, std::move(descriptor));
    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();
}

TEST_F(ReadPixelsTest, RenderInto3DTextureLayers) {
    // Draws a different color into each layer (depth slice) of a 3D texture, through a render
    // target that targets that layer. Then samples all layers into a 2D render target, one column
    // per layer, and reads it back. This verifies that rendering into a 3D texture layer writes
    // to that layer and not to another.
    SKIP_IF(Backend::WEBGPU,
            "The WebGPU backend does not support rendering into 3D texture layers yet");

    // The sampling shader (fragmentFetch3DLayerColumns) assumes these values.
    constexpr size_t renderTargetSize = 16;
    constexpr uint16_t layers = 4;
    constexpr size_t columnWidth = renderTargetSize / layers;
    static math::float4 const layerColors[layers] = {
            { 1, 0, 0, 1 },
            { 0, 1, 0, 1 },
            { 0, 0, 1, 1 },
            { 1, 1, 1, 1 },
    };

    DriverApi& api = getDriverApi();

    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(
            renderTargetSize, renderTargetSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
    Handle<HwTexture> const texture3D = addCleanup(api.createTexture(SamplerType::SAMPLER_3D, 1,
            TextureFormat::RGBA8, 1, renderTargetSize, renderTargetSize, layers, usage));

    Handle<HwTexture> const texture2D = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, renderTargetSize, renderTargetSize, 1, usage));
    Handle<HwRenderTarget> const renderTarget2D = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR, renderTargetSize, renderTargetSize, 1, 0,
            {{ texture2D }}, {}, {}));

    TrianglePrimitive triangle(api);
    math::float2 const fullScreenVertices[3] = {
            { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
    triangle.updateVertices(fullScreenVertices);

    Shader colorShader = SharedShaders::makeShader(api, *mCleanup, {
            .mVertexType = VertexShaderType::Simple,
            .mFragmentType = FragmentShaderType::SolidColored,
            .mUniformType = ShaderUniformType::Simple,
    });
    auto const ubuffer = addCleanup(api.createBufferObject(sizeof(SimpleMaterialParams),
            BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC));

    filament::SamplerInterfaceBlock::SamplerInfo const samplerInfo{ "test", "tex", 0,
        SamplerType::SAMPLER_3D, SamplerFormat::FLOAT, Precision::HIGH, false };
    Shader fetchShader(api, *mCleanup, ShaderConfig{
            .vertexShader = SharedShaders::getVertexShaderText(VertexShaderType::Noop,
                    ShaderUniformType::None),
            .fragmentShader = fragmentFetch3DLayerColumns,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_3D_FLOAT, samplerInfo }},
    });

    api.beginFrame(0, 0, 0);

    // Draw each layer's color into that layer. The clear color is black, so only the draw can
    // produce the expected color.
    colorShader.bindUniform<SimpleMaterialParams>(api, ubuffer);

    PipelineState colorState = getColorWritePipelineState();
    colorShader.addProgramToPipelineState(colorState);
    colorState.primitiveType = PrimitiveType::TRIANGLES;
    colorState.vertexBufferInfo = triangle.getVertexBufferInfo();

    for (uint16_t layer = 0; layer < layers; ++layer) {
        Handle<HwRenderTarget> const renderTarget = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR, renderTargetSize, renderTargetSize, 1, 0,
                {{ texture3D, 0, layer }}, {}, {}));

        colorShader.uploadUniform(api, ubuffer, SimpleMaterialParams{
                .color = layerColors[layer],
        });

        RenderPassParams params = getClearColorDepthRenderPass(math::float4(0, 0, 0, 1));
        params.viewport.width = renderTargetSize;
        params.viewport.height = renderTargetSize;

        api.beginRenderPass(renderTarget, params);
        api.bindPipeline(colorState);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
    }

    // Sample all layers into the 2D render target, one column per layer.
    DescriptorSetHandle const descriptorSet = fetchShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(descriptorSet, 0, texture3D, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST });
    api.bindDescriptorSet(descriptorSet, 0, {});

    PipelineState fetchState = getColorWritePipelineState();
    fetchShader.addProgramToPipelineState(fetchState);
    fetchState.primitiveType = PrimitiveType::TRIANGLES;
    fetchState.vertexBufferInfo = triangle.getVertexBufferInfo();

    RenderPassParams params = getClearColorDepthRenderPass();
    params.viewport.width = renderTargetSize;
    params.viewport.height = renderTargetSize;

    api.beginRenderPass(renderTarget2D, params);
    api.bindPipeline(fetchState);
    api.bindRenderPrimitive(triangle.getRenderPrimitive());
    api.draw2(0, 3, 1);
    api.endRenderPass();

    constexpr size_t bufferSizeBytes = renderTargetSize * renderTargetSize * 4;
    void* buffer = calloc(1, bufferSizeBytes);

    PixelBufferDescriptor descriptor(buffer, bufferSizeBytes, PixelDataFormat::RGBA,
            PixelDataType::UBYTE, 1, 0, 0, renderTargetSize,
            [](void* b, size_t size, void* user) {
                uint8_t const* px = (uint8_t const*)b;
                for (size_t i = 0; i < size / 4; ++i) {
                    size_t const x = i % renderTargetSize;
                    math::float4 const expected = layerColors[x / columnWidth];
                    uint8_t const* p = px + i * 4;
                    EXPECT_EQ(p[0], uint8_t(expected.r * 255)) << "pixel " << i;
                    EXPECT_EQ(p[1], uint8_t(expected.g * 255)) << "pixel " << i;
                    EXPECT_EQ(p[2], uint8_t(expected.b * 255)) << "pixel " << i;
                    EXPECT_EQ(p[3], uint8_t(expected.a * 255)) << "pixel " << i;
                }
                free(b);
            }, nullptr);

    api.readPixels(renderTarget2D, 0, 0, renderTargetSize, renderTargetSize,
            std::move(descriptor));

    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();
}

TEST_F(ReadPixelsTest, ReadPixelsPerformance) {
    const size_t renderTargetSize = 2000;
    const int iterationCount = 100;

    DriverApi& api = getDriverApi();

    // Create a platform-specific SwapChain and make it current.
    auto swapChain = addCleanup(createSwapChain());
    api.makeCurrent(swapChain, swapChain);

    Shader shader = SharedShaders::makeShader(api, *mCleanup, ShaderRequest{
            .mVertexType = VertexShaderType::Noop,
            .mFragmentType = FragmentShaderType::White,
            .mUniformType = ShaderUniformType::None
    });

    // Create a Texture and RenderTarget to render into.
    auto usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE;
    Handle<HwTexture> texture = addCleanup(api.createTexture(
            SamplerType::SAMPLER_2D,            // target
            1,                                  // levels
            TextureFormat::RGBA8,               // format
            1,                                  // samples
            renderTargetSize,                   // width
            renderTargetSize,                   // height
            1,                                  // depth
            usage));                             // usage

    Handle<HwRenderTarget> renderTarget = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR,
            renderTargetSize,                          // width
            renderTargetSize,                          // height
            1,                                         // samples
            0,                                         // layerCount
            {{ texture }},                             // color
            {},                                        // depth
            {}));                                       // stencil

    TrianglePrimitive triangle(api);

    PipelineState state = getColorWritePipelineState();
    shader.addProgramToPipelineState(state);

    RenderPassParams params = getClearColorDepthRenderPass(math::float4(0, 0, 1, 1));
    params.viewport.width = renderTargetSize;
    params.viewport.height = renderTargetSize;

    void* buffer = calloc(1, renderTargetSize * renderTargetSize * 4);

    for (int iteration = 0; iteration < iterationCount; ++iteration) {
        readPixelsFinished = false;

        if (0 == iteration % 10) {
            printf("Executing test %d / %d\n", iteration, iterationCount);
        }

        api.makeCurrent(swapChain, swapChain);
        api.beginFrame(0, 0, 0);

        // Render some content, just so we don't read back uninitialized data.
        api.beginRenderPass(renderTarget, params);
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = triangle.getVertexBufferInfo();
        api.bindPipeline(state);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        PixelBufferDescriptor descriptor(buffer, renderTargetSize * renderTargetSize * 4,
                PixelDataFormat::RGBA, PixelDataType::UBYTE, 1, 0, 0, renderTargetSize,
                [](void* buffer, size_t size, void* user) {
                    ReadPixelsTest* test = (ReadPixelsTest*)user;
                    test->readPixelsFinished = true;
                }, this);

        api.readPixels(renderTarget, 0, 0, renderTargetSize, renderTargetSize,
                std::move(descriptor));
        api.commit(swapChain);
        api.endFrame(0);

        flushAndWait();
        getDriver().purge();

        ASSERT_TRUE(readPixelsFinished);
    }

    free(buffer);

    api.finish();
    executeCommands();
}

struct ReadbackBatchState {
    std::atomic<size_t> completedCount{ 0 };
};

struct ReadbackVerifyContext {
    std::shared_ptr<ReadbackBatchState> state;
    size_t frame = 0;
    size_t targetIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool usePattern = false;
    std::array<uint8_t, 4> expectedPixel{};
};

std::array<uint8_t, 4> expectedPatternPixel(size_t frame, size_t targetIndex,
        uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    uint32_t const tx = (x * 4u) / width;
    uint32_t const halfH = height / 2u;
    uint32_t const dy = (y < halfH) ? (halfH - 1u - y) : (y - halfH);
    uint32_t const ty = (dy * 4u) / halfH;
    uint32_t const f = uint32_t(frame);
    uint32_t const t = uint32_t(targetIndex);
    return {
        uint8_t(((f * 3u + tx * 2u + 1u) & 15u) * 17u),
        uint8_t(((t * 5u + ty * 3u + 2u) & 15u) * 17u),
        uint8_t(((f + t * 2u + tx + ty) & 15u) * 17u),
        255u,
    };
}

void verifyReadbackPixels(void* b, size_t size, void* user) {
    std::unique_ptr<ReadbackVerifyContext> const ctx(static_cast<ReadbackVerifyContext*>(user));
    auto const* px = static_cast<uint8_t const*>(b);
    size_t const expectedBytes = size_t(ctx->width) * ctx->height * 4;
    EXPECT_EQ(size, expectedBytes)
            << "frame=" << ctx->frame << " target=" << ctx->targetIndex;
    size_t const pixelCount = std::min(size, expectedBytes) / 4;
    size_t mismatches = 0;
    for (size_t p = 0; p < pixelCount; ++p) {
        uint8_t const* got = px + p * 4;
        std::array<uint8_t, 4> const expected = ctx->usePattern
                ? expectedPatternPixel(ctx->frame, ctx->targetIndex,
                        uint32_t(p % ctx->width), uint32_t(p / ctx->width),
                        ctx->width, ctx->height)
                : ctx->expectedPixel;
        bool match = false;
        if (ctx->usePattern) {
            // Allow +-1 per channel for cross-backend UNORM rounding; pattern steps are >= 17.
            match = std::abs(int(got[0]) - int(expected[0])) <= 1 &&
                    std::abs(int(got[1]) - int(expected[1])) <= 1 &&
                    std::abs(int(got[2]) - int(expected[2])) <= 1 &&
                    std::abs(int(got[3]) - int(expected[3])) <= 1;
        } else {
            match = std::memcmp(got, expected.data(), 4) == 0;
        }
        if (!match) {
            if (mismatches == 0) {
                ADD_FAILURE() << "frame=" << ctx->frame
                              << " target=" << ctx->targetIndex
                              << " pixel=" << p
                              << " (" << (p % ctx->width) << "," << (p / ctx->width) << ")"
                              << " got=(" << int(got[0]) << "," << int(got[1]) << ","
                              << int(got[2]) << "," << int(got[3]) << ")"
                              << " expected=(" << int(expected[0]) << "," << int(expected[1])
                              << "," << int(expected[2]) << "," << int(expected[3]) << ")";
            }
            ++mismatches;
        }
    }
    EXPECT_EQ(mismatches, 0u) << "frame=" << ctx->frame << " target=" << ctx->targetIndex;
    ctx->state->completedCount.fetch_add(1, std::memory_order_relaxed);
    free(b);
}

struct ReadbackPatternRenderer {
    TrianglePrimitive triangle;
    Shader shader;
    Handle<HwBufferObject> ubuffer;
    DescriptorSetHandle descriptorSet;
    PipelineState pipelineState;

    ReadbackPatternRenderer(DriverApi& api, Cleanup& cleanup, PipelineState baseState)
            : triangle(api),
              shader(api, cleanup, ShaderConfig{
                      .vertexShader = SharedShaders::getVertexShaderText(
                              VertexShaderType::Textured, ShaderUniformType::None),
                      .fragmentShader = fragmentReadbackPatternRgba,
                      .uniforms = {{ "Params" }},
              }),
              ubuffer(cleanup.add(api.createBufferObject(sizeof(math::float4),
                      BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC))),
              descriptorSet(shader.createDescriptorSet(api)),
              pipelineState(baseState) {
        static constexpr math::float2 fullScreenVertices[3] = {
                { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
        triangle.updateVertices(fullScreenVertices);
        shader.addProgramToPipelineState(pipelineState);
        pipelineState.primitiveType = PrimitiveType::TRIANGLES;
        pipelineState.vertexBufferInfo = triangle.getVertexBufferInfo();
        api.updateDescriptorSetBuffer(descriptorSet, 0, ubuffer, 0, sizeof(math::float4));
    }

    void draw(DriverApi& api, Handle<HwRenderTarget> rt, uint32_t width, uint32_t height,
            size_t frame, size_t targetIndex) const {
        shader.uploadUniform(api, ubuffer,
                math::float4{ float(frame), float(targetIndex), 0.0f, 0.0f });
        api.bindDescriptorSet(descriptorSet, 0, {});
        RenderPassParams params{};
        params.flags.clear = TargetBufferFlags::COLOR;
        params.flags.discardStart = TargetBufferFlags::ALL;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        params.viewport.width = width;
        params.viewport.height = height;
        params.clearColor = math::double4{ 0.0, 0.0, 0.0, 1.0 };
        api.beginRenderPass(rt, params);
        api.bindPipeline(pipelineState);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
    }
};

TEST_F(ReadPixelsTest, ReadPixelsMultipleTargetsReuse) {
    // Regression test for pooled readback staging buffers: renders distinct x/y-varying patterns
    // and integer clears into multiple targets of different sizes (both below and above
    // VulkanStagePool's STAGE_SIZE of 1 MiB) and formats, reads all of them back in the same
    // frame, and repeats across frames so staging buffers are reused.
    struct TargetSpec {
        uint32_t width;
        uint32_t height;
        TextureFormat textureFormat;
        PixelDataFormat readFormat;
        PixelDataType readType;
    };

    constexpr std::array<TargetSpec, 5> specs = {{
            { 64, 32, TextureFormat::RGBA8, PixelDataFormat::RGBA, PixelDataType::UBYTE },
            { 32, 48, TextureFormat::R32UI, PixelDataFormat::R_INTEGER, PixelDataType::UINT },
            { 48, 24, TextureFormat::R32I, PixelDataFormat::R_INTEGER, PixelDataType::INT },
            { 640, 480, TextureFormat::RGBA8, PixelDataFormat::RGBA, PixelDataType::UBYTE },
            { 640, 480, TextureFormat::R32UI, PixelDataFormat::R_INTEGER, PixelDataType::UINT },
    }};

    constexpr size_t frameCount = 8;

    DriverApi& api = getDriverApi();

    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;

    struct Target {
        TargetSpec spec;
        Handle<HwTexture> texture;
        Handle<HwRenderTarget> renderTarget;
    };

    std::vector<Target> targets;
    targets.reserve(specs.size());
    for (TargetSpec const& spec : specs) {
        Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                spec.textureFormat, 1, spec.width, spec.height, 1, usage));
        Handle<HwRenderTarget> const renderTarget = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR, spec.width, spec.height, 1, 0, {{ texture }}, {}, {}));
        targets.push_back({ spec, texture, renderTarget });
    }

    ReadbackPatternRenderer const renderer(api, *mCleanup, getColorWritePipelineState());
    auto const state = std::make_shared<ReadbackBatchState>();

    for (size_t frame = 0; frame < frameCount; ++frame) {
        api.makeCurrent(swapChain, swapChain);
        api.beginFrame(0, 0, 0);

        std::vector<std::array<uint8_t, 4>> expectedIntegers(targets.size());
        for (size_t i = 0; i < targets.size(); ++i) {
            Target const& target = targets[i];
            TargetSpec const& spec = target.spec;
            if (spec.textureFormat == TextureFormat::RGBA8) {
                renderer.draw(api, target.renderTarget, spec.width, spec.height, frame, i);
            } else {
                RenderPassParams params{};
                params.flags.clear = TargetBufferFlags::COLOR;
                params.flags.discardStart = TargetBufferFlags::ALL;
                params.flags.discardEnd = TargetBufferFlags::NONE;
                params.viewport.width = spec.width;
                params.viewport.height = spec.height;
                if (spec.textureFormat == TextureFormat::R32UI) {
                    uint32_t const v = 0xA5000001u ^ (uint32_t(frame + 1) << 16) ^
                            (uint32_t(i + 1) * 0x01010101u);
                    params.clearColor = math::uint4{ v, 0u, 0u, 0u };
                    std::memcpy(expectedIntegers[i].data(), &v, sizeof(v));
                } else {
                    int32_t const v = -int32_t(0x12340000 + int32_t(frame + 1) * 0x101 +
                            int32_t(i + 1) * 0x10000);
                    params.clearColor = math::int4{ v, 0, 0, 0 };
                    std::memcpy(expectedIntegers[i].data(), &v, sizeof(v));
                }
                api.beginRenderPass(target.renderTarget, params);
                api.endRenderPass();
            }
        }

        for (size_t i = 0; i < targets.size(); ++i) {
            Target const& target = targets[i];
            TargetSpec const& spec = target.spec;
            size_t const bufferSizeBytes = size_t(spec.width) * spec.height * 4;
            void* const buffer = calloc(1, bufferSizeBytes);
            auto* const ctx = new ReadbackVerifyContext{
                .state = state,
                .frame = frame,
                .targetIndex = i,
                .width = spec.width,
                .height = spec.height,
                .usePattern = spec.textureFormat == TextureFormat::RGBA8,
                .expectedPixel = expectedIntegers[i],
            };
            PixelBufferDescriptor descriptor(buffer, bufferSizeBytes, spec.readFormat,
                    spec.readType, 1, 0, 0, spec.width, verifyReadbackPixels, ctx);
            api.readPixels(target.renderTarget, 0, 0, spec.width, spec.height,
                    std::move(descriptor));
        }

        api.commit(swapChain);
        api.endFrame(0);
        flushAndWait();

        EXPECT_EQ(state->completedCount.load(std::memory_order_relaxed),
                (frame + 1) * targets.size())
                << "frame=" << frame;
    }

    EXPECT_EQ(state->completedCount.load(std::memory_order_relaxed), frameCount * targets.size());
}

TEST_F(ReadPixelsTest, ReadPixelsAcrossFramesNoWait) {
    // Issues readbacks across multiple frames without finish() between frames, mixing targets
    // larger than VulkanStagePool's STAGE_SIZE (1 MiB) with small targets that share a stage at
    // non-zero offsets. This keeps segments in flight across endFrame() garbage collection so
    // premature segment release, sub-allocation aliasing, or wrong bufferOffset corrupts pixels.
    constexpr size_t targetCount = 12;
    constexpr size_t frameCount = 8;

    DriverApi& api = getDriverApi();

    Handle<HwSwapChain> const swapChain = addCleanup(api.createSwapChainHeadless(64, 64, 0));
    api.makeCurrent(swapChain, swapChain);

    auto const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE
            TEXTURE_USAGE_READ_PIXELS;

    struct Target {
        uint32_t width;
        uint32_t height;
        Handle<HwTexture> texture;
        Handle<HwRenderTarget> renderTarget;
    };

    std::vector<Target> targets;
    targets.reserve(targetCount);
    for (size_t i = 0; i < targetCount; ++i) {
        // Alternate large targets (> 1 MiB) and small targets (64x64 = 16 KiB) that share a stage.
        uint32_t const w = (i % 2 == 0) ? 640u : 64u;
        uint32_t const h = (i % 2 == 0) ? 480u : 64u;
        Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, w, h, 1, usage));
        Handle<HwRenderTarget> const renderTarget = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR, w, h, 1, 0, {{ texture }}, {}, {}));
        targets.push_back({ w, h, texture, renderTarget });
    }

    ReadbackPatternRenderer const renderer(api, *mCleanup, getColorWritePipelineState());
    auto const state = std::make_shared<ReadbackBatchState>();

    for (size_t frame = 0; frame < frameCount; ++frame) {
        api.makeCurrent(swapChain, swapChain);
        api.beginFrame(0, 0, 0);

        for (size_t i = 0; i < targets.size(); ++i) {
            renderer.draw(api, targets[i].renderTarget, targets[i].width, targets[i].height,
                    frame, i);
        }
        for (size_t i = 0; i < targets.size(); ++i) {
            uint32_t const w = targets[i].width;
            uint32_t const h = targets[i].height;
            size_t const bufferSizeBytes = size_t(w) * h * 4;
            void* const buffer = calloc(1, bufferSizeBytes);
            auto* const ctx = new ReadbackVerifyContext{
                .state = state,
                .frame = frame,
                .targetIndex = i,
                .width = w,
                .height = h,
                .usePattern = true,
            };
            PixelBufferDescriptor descriptor(buffer, bufferSizeBytes, PixelDataFormat::RGBA,
                    PixelDataType::UBYTE, 1, 0, 0, w, verifyReadbackPixels, ctx);
            api.readPixels(targets[i].renderTarget, 0, 0, w, h, std::move(descriptor));
        }

        api.commit(swapChain);
        api.endFrame(0);
        // Submit the frame's commands without waiting for readbacks to finish.
        api.flush();
        executeCommands();
    }

    flushAndWait();
    EXPECT_EQ(state->completedCount.load(std::memory_order_relaxed), frameCount * targets.size());
}

} // namespace test
