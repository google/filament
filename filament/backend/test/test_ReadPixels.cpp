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

#include <private/filament/SamplerInterfaceBlock.h>

#include <utils/debug.h>
#include <utils/Hash.h>

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
#include <bluevk/BlueVK.h>
// On Linux with X11, BlueVK pulls in <X11/Xlib.h> whose `None` macro collides with
// ShaderUniformType::None below.
#ifdef None
#undef None
#endif

#include <memory>
#include <mutex>
#endif

#include <cstdint>
#include <fstream>
#include <algorithm>
#include <limits>
#include <string>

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

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
namespace {

struct ScopedReadPixelsVulkanProbe {
    inline static std::mutex sMutex;
    inline static PFN_vkQueueSubmit sOrigSubmit = nullptr;
    inline static PFN_vkCmdPipelineBarrier sOrigBarrier = nullptr;
    inline static uint32_t sSubmitCount = 0;
    inline static uint32_t sAllCommandsBarriers = 0;
    inline static uint32_t sCombinedPostCopyBarriers = 0;
    inline static uint32_t sUndefinedNewLayoutBarriers = 0;

    ScopedReadPixelsVulkanProbe() {
        std::lock_guard const lock(sMutex);
        sSubmitCount = 0;
        sAllCommandsBarriers = 0;
        sCombinedPostCopyBarriers = 0;
        sUndefinedNewLayoutBarriers = 0;
        sOrigSubmit = bluevk::vkQueueSubmit;
        sOrigBarrier = bluevk::vkCmdPipelineBarrier;
        bluevk::vkQueueSubmit = &submitHook;
        bluevk::vkCmdPipelineBarrier = &barrierHook;
    }

    ~ScopedReadPixelsVulkanProbe() {
        std::lock_guard const lock(sMutex);
        bluevk::vkQueueSubmit = sOrigSubmit;
        bluevk::vkCmdPipelineBarrier = sOrigBarrier;
        sOrigSubmit = nullptr;
        sOrigBarrier = nullptr;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL submitHook(VkQueue queue, uint32_t submitCount,
            VkSubmitInfo const* pSubmits, VkFence fence) {
        PFN_vkQueueSubmit orig = nullptr;
        {
            std::lock_guard const lock(sMutex);
            orig = sOrigSubmit;
            sSubmitCount += submitCount;
        }
        return orig(queue, submitCount, pSubmits, fence);
    }

    static VKAPI_ATTR void VKAPI_CALL barrierHook(VkCommandBuffer commandBuffer,
            VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
            VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
            VkMemoryBarrier const* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
            VkBufferMemoryBarrier const* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
            VkImageMemoryBarrier const* pImageMemoryBarriers) {
        PFN_vkCmdPipelineBarrier orig = nullptr;
        {
            std::lock_guard const lock(sMutex);
            orig = sOrigBarrier;
            if ((srcStageMask & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) != 0) {
                ++sAllCommandsBarriers;
            }
            if (bufferMemoryBarrierCount == 1 && imageMemoryBarrierCount == 1 &&
                    (dstStageMask & VK_PIPELINE_STAGE_HOST_BIT) != 0) {
                ++sCombinedPostCopyBarriers;
            }
            for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
                if (pImageMemoryBarriers[i].newLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
                    ++sUndefinedNewLayoutBarriers;
                }
            }
        }
        orig(commandBuffer, srcStageMask, dstStageMask, dependencyFlags, memoryBarrierCount,
                pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
                imageMemoryBarrierCount, pImageMemoryBarriers);
    }
};

} // namespace
#endif // FILAMENT_DRIVER_SUPPORTS_VULKAN

TEST_F(ReadPixelsTest, MidFrameInterleavedReadPixelsMipAndLayer) {
    // Use a 3-mip, 3-layer 2D array texture and render into (mip=1, layer=2) while leaving the
    // swapped coordinate (mip=2, layer=1) untouched (UNDEFINED on Vulkan). Interleave multiple
    // mid-frame readPixels() calls with render passes in a single frame.
    constexpr uint32_t kBaseSize = 16;
    constexpr uint8_t kMipLevels = 3;
    constexpr uint16_t kLayers = 3;
    constexpr uint32_t kMip1Size = kBaseSize >> 1;

    DriverApi& api = getDriverApi();
    Handle<HwSwapChain> const swapChain =
            addCleanup(api.createSwapChainHeadless(kBaseSize, kBaseSize, 0));
    api.makeCurrent(swapChain, swapChain);

    TextureUsage const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC;
    Handle<HwTexture> const tex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D_ARRAY,
            kMipLevels, TextureFormat::RGBA8, 1, kBaseSize, kBaseSize, kLayers, usage));

    Handle<HwRenderTarget> const rtMip1Layer2 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR, kMip1Size, kMip1Size, 1, 0, { { tex, 1, 2 } }, {}, {}));
    Handle<HwRenderTarget> const rtMip0Layer1 = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR, kBaseSize, kBaseSize, 1, 0, { { tex, 0, 1 } }, {}, {}));

    struct Capture {
        uint8_t* data = nullptr;
        size_t size = 0;
        bool done = false;
    };
    auto makeCapture = [](uint32_t dim) {
        Capture c{};
        c.size = size_t(dim) * dim * 4;
        c.data = static_cast<uint8_t*>(std::calloc(1, c.size));
        return c;
    };
    auto makePbd = [](Capture& c, uint32_t dim) {
        return PixelBufferDescriptor(c.data, c.size, PixelDataFormat::RGBA, PixelDataType::UBYTE,
                1, 0, 0, dim,
                [](void*, size_t, void* user) { static_cast<Capture*>(user)->done = true; }, &c);
    };
    auto expectSolid = [](Capture const& c, uint8_t r, uint8_t g, uint8_t b, char const* label) {
        ASSERT_TRUE(c.done) << label;
        for (size_t i = 0; i < c.size; i += 4) {
            EXPECT_EQ(c.data[i + 0], r) << label << " px " << (i / 4);
            EXPECT_EQ(c.data[i + 1], g) << label << " px " << (i / 4);
            EXPECT_EQ(c.data[i + 2], b) << label << " px " << (i / 4);
            EXPECT_EQ(c.data[i + 3], 255) << label << " px " << (i / 4);
        }
    };

    Capture cGreen = makeCapture(kMip1Size);
    Capture cBlue = makeCapture(kBaseSize);
    Capture cRed = makeCapture(kMip1Size);
    flushAndWait();

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
    std::unique_ptr<ScopedReadPixelsVulkanProbe> probe;
    if (matchesEnvironment(Backend::VULKAN)) {
        probe = std::make_unique<ScopedReadPixelsVulkanProbe>();
    }
#endif

    api.beginFrame(0, 0, 0);

    RenderPassParams pMip1 = getClearColorDepthRenderPass(math::float4(0, 1, 0, 1));
    pMip1.viewport = { 0, 0, kMip1Size, kMip1Size };
    api.beginRenderPass(rtMip1Layer2, pMip1);
    api.endRenderPass();

    // Readback 1: GREEN at (mip=1, layer=2) before overwriting it in the same frame.
    api.readPixels(rtMip1Layer2, 0, 0, kMip1Size, kMip1Size, makePbd(cGreen, kMip1Size));

    // Overwrite (mip=1, layer=2) with RED.
    pMip1.clearColor = math::double4(1, 0, 0, 1);
    api.beginRenderPass(rtMip1Layer2, pMip1);
    api.endRenderPass();

    // Render BLUE into (mip=0, layer=1) and read it back.
    RenderPassParams pMip0 = getClearColorDepthRenderPass(math::float4(0, 0, 1, 1));
    pMip0.viewport = { 0, 0, kBaseSize, kBaseSize };
    api.beginRenderPass(rtMip0Layer1, pMip0);
    api.endRenderPass();
    api.readPixels(rtMip0Layer1, 0, 0, kBaseSize, kBaseSize, makePbd(cBlue, kBaseSize));

    // Readback 3: RED at (mip=1, layer=2) (via readTexture on Vulkan to cover both entry points).
    if (matchesEnvironment(Backend::VULKAN)) {
        api.readTexture(tex, 1, 2, 0, 0, kMip1Size, kMip1Size, makePbd(cRed, kMip1Size));
    } else {
        api.readPixels(rtMip1Layer2, 0, 0, kMip1Size, kMip1Size, makePbd(cRed, kMip1Size));
    }

    api.commit(swapChain);
    api.endFrame(0);
    flushAndWait();

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
    if (probe) {
        std::lock_guard const lock(ScopedReadPixelsVulkanProbe::sMutex);
        EXPECT_EQ(ScopedReadPixelsVulkanProbe::sSubmitCount, 1u);
        EXPECT_EQ(ScopedReadPixelsVulkanProbe::sAllCommandsBarriers, 0u);
        EXPECT_EQ(ScopedReadPixelsVulkanProbe::sCombinedPostCopyBarriers, 3u);
        EXPECT_EQ(ScopedReadPixelsVulkanProbe::sUndefinedNewLayoutBarriers, 0u);
    }
    probe.reset();
#endif

    expectSolid(cGreen, 0, 255, 0, "first readPixels (mip=1, layer=2, GREEN)");
    expectSolid(cBlue, 0, 0, 255, "second readPixels (mip=0, layer=1, BLUE)");
    expectSolid(cRed, 255, 0, 0, "third readback after overwrite (mip=1, layer=2, RED)");

    std::free(cGreen.data);
    std::free(cBlue.data);
    std::free(cRed.data);
}

} // namespace test
