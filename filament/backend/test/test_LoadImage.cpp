/*
 * Copyright (C) 2021 The Android Open Source Project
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
#include "PlatformRunner.h"
#include "Shader.h"
#include "SharedShaders.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/Handle.h>

#include <array>
#include <vector>

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

using namespace filament;
using namespace filament::backend;

namespace {

////////////////////////////////////////////////////////////////////////////////////////////////////
// Shaders
////////////////////////////////////////////////////////////////////////////////////////////////////

std::string fragmentTemplate (R"(#version 450 core

layout(location = 0) out vec4 fragColor;

// Filament's Vulkan backend requires a descriptor set index of 1 for all samplers.
// This parameter is ignored for other backends.
layout(binding = 0, set = 0) uniform {samplerType} test_tex;

void main() {
    vec2 fbsize = vec2({texSize});
    vec2 uv = gl_FragCoord.xy / fbsize;
#if defined(TARGET_METAL_ENVIRONMENT) || defined(TARGET_VULKAN_ENVIRONMENT) || defined(TARGET_WEBGPU_ENVIRONMENT)
    uv.y = 1.0 - uv.y;
#endif
    fragColor = vec4(texture(test_tex, uv).rgb, 1.0f);
}

)");

std::string fragmentUpdateImage3DTemplate (R"(#version 450 core

layout(location = 0) out vec4 fragColor;

// Filament's Vulkan backend requires a descriptor set index of 1 for all samplers.
layout(binding = 0, set = 0) uniform {samplerType} test_tex;

float getLayer(in sampler3D s) { return 2.5f / 4.0f; }
float getLayer(in sampler2DArray s) { return 2.0f; }

void main() {
    vec2 fbsize = vec2({texSize});
    vec2 uv = gl_FragCoord.xy / fbsize;
#if defined(TARGET_METAL_ENVIRONMENT) || defined(TARGET_VULKAN_ENVIRONMENT) || defined(TARGET_WEBGPU_ENVIRONMENT)
    uv.y = 1.0 - uv.y;
#endif
    fragColor = vec4(texture(test_tex, vec3(uv, getLayer(test_tex))).rgb, 1.0f);
}

)");

std::string fragmentUpdateImageMip (R"(#version 450 core

layout(location = 0) out vec4 fragColor;

// Filament's Vulkan backend requires a descriptor set index of 1 for all samplers.
layout(binding = 0, set = 0) uniform sampler2D test_tex;

void main() {
    vec2 fbsize = vec2({texSize});
    vec2 uv = gl_FragCoord.xy / fbsize;
#if defined(TARGET_METAL_ENVIRONMENT) || defined(TARGET_VULKAN_ENVIRONMENT) || defined(TARGET_WEBGPU_ENVIRONMENT)
    uv.y = 1.0 - uv.y;
#endif
    fragColor = vec4(textureLod(test_tex, uv, 1.0f).rgb, 1.0f);
}

)");

}

namespace test {

template<typename componentType> inline componentType getMaxValue();

inline std::string stringReplace(const std::string& find, const std::string& replace,
        std::string source) {
    std::string::size_type pos = source.find(find);
    if (pos != std::string::npos) {
        source.replace(pos, find.length(), replace);
    }
    return source;
}

static const char* getSamplerTypeName(SamplerType samplerType) {
    switch (samplerType) {
        case SamplerType::SAMPLER_EXTERNAL:
        case SamplerType::SAMPLER_2D:
            return "sampler2D";
        case SamplerType::SAMPLER_2D_ARRAY:
            return "sampler2DArray";
        case SamplerType::SAMPLER_CUBEMAP:
            return "samplerCube";
        case SamplerType::SAMPLER_3D:
            return "sampler3D";
        case SamplerType::SAMPLER_CUBEMAP_ARRAY:
            return "samplerCubeArray";
    }
}

static const char* getSamplerTypeName(TextureFormat textureFormat) {
    switch (textureFormat) {
        case TextureFormat::R8UI:
        case TextureFormat::R16UI:
        case TextureFormat::RG8UI:
        case TextureFormat::RGB8UI:
        case TextureFormat::R32UI:
        case TextureFormat::RG16UI:
        case TextureFormat::RGBA8UI:
        case TextureFormat::RGB16UI:
        case TextureFormat::RG32UI:
        case TextureFormat::RGBA16UI:
        case TextureFormat::RGB32UI:
        case TextureFormat::RGBA32UI:
            return  "usampler2D";

        case TextureFormat::R8I:
        case TextureFormat::R16I:
        case TextureFormat::RG8I:
        case TextureFormat::RGB8I:
        case TextureFormat::R32I:
        case TextureFormat::RG16I:
        case TextureFormat::RGBA8I:
        case TextureFormat::RGB16I:
        case TextureFormat::RG32I:
        case TextureFormat::RGBA16I:
        case TextureFormat::RGB32I:
        case TextureFormat::RGBA32I:
            return "isampler2D";

        default:
            return "sampler2D";
    }

}
static SamplerFormat getSamplerFormat(TextureFormat textureFormat) {
    switch (textureFormat) {
        case TextureFormat::R8UI:
        case TextureFormat::R16UI:
        case TextureFormat::RG8UI:
        case TextureFormat::RGB8UI:
        case TextureFormat::R32UI:
        case TextureFormat::RG16UI:
        case TextureFormat::RGBA8UI:
        case TextureFormat::RGB16UI:
        case TextureFormat::RG32UI:
        case TextureFormat::RGBA16UI:
        case TextureFormat::RGB32UI:
        case TextureFormat::RGBA32UI:
            return SamplerFormat::UINT;

        case TextureFormat::R8I:
        case TextureFormat::R16I:
        case TextureFormat::RG8I:
        case TextureFormat::RGB8I:
        case TextureFormat::R32I:
        case TextureFormat::RG16I:
        case TextureFormat::RGBA8I:
        case TextureFormat::RGB16I:
        case TextureFormat::RG32I:
        case TextureFormat::RGBA16I:
        case TextureFormat::RGB32I:
        case TextureFormat::RGBA32I:
            return SamplerFormat::INT;

        default:
            return SamplerFormat::FLOAT;
    }
}

class LoadImageTest : public BackendTest {
public:
    LoadImageTest() : mTriangle(getDriverApi()) {
        mVertexShader = SharedShaders::getVertexShaderText(VertexShaderType::Noop,
                ShaderUniformType::None);

        // Checkerboard utils require square textures
        EXPECT_THAT(screenWidth(), testing::Eq(screenWidth()));
    }

    uint32_t kTexSize = screenWidth();
    uint32_t kHalfTexSize = kTexSize / 2;
    uint32_t kDoubleTexSize = kTexSize * 2;
    std::string mVertexShader;
    TrianglePrimitive mTriangle;

    std::string getFormattedFragment(const std::string& fragment, TextureFormat textureFormat) {
        std::string withSampler =
                stringReplace("{samplerType}", getSamplerTypeName(textureFormat), fragment);
        return stringReplace("{texSize}", std::to_string(kTexSize), withSampler);
    }

    std::string getFormattedFragment(const std::string& fragment, SamplerType samplerType) {
        std::string withSampler =
                stringReplace("{samplerType}", getSamplerTypeName(samplerType), fragment);
        return stringReplace("{texSize}", std::to_string(kTexSize), withSampler);
    }
};

TEST_F(LoadImageTest, UpdateImage2D) {
    // All of these test cases should result in the same rendered image, and thus the same hash.
    static const uint32_t expectedHash = 1875922935;

    struct TestCase {
        const char* name;
        PixelDataFormat pixelFormat;
        TextureFormat textureFormat;

        bool compressed;

        // Add a border of padding to the pixel buffer.
        size_t bufferPadding;

        // Upload subregions of the texture separately.
        bool uploadSubregions;

        union {
            CompressedPixelDataType compressedPixelType;
            PixelDataType pixelType;
        };

        TestCase(const char* name, PixelDataFormat pformat, PixelDataType ptype,
                TextureFormat tformat, size_t bpadding = 0, bool subregions = false) : name(name),
                pixelFormat(pformat), pixelType(ptype), textureFormat(tformat), compressed(false),
                bufferPadding(bpadding), uploadSubregions(subregions) { }

        TestCase(const char* name, PixelDataFormat pformat, CompressedPixelDataType ctype,
                TextureFormat tformat) : name(name), pixelFormat(pformat), compressedPixelType(ctype),
                textureFormat(tformat), compressed(true), bufferPadding(0), uploadSubregions(false) { }
    };

    std::vector<TestCase> testCases;

    // Test basic upload.
    testCases.emplace_back("RGBA UBYTE to RGBA8", PixelDataFormat::RGBA, PixelDataType::UBYTE, TextureFormat::RGBA8);

    // Test format conversion.
    // TODO: Vulkan crashes with `Texture at colorAttachment[0] has usage (0x01) which doesn't specify MTLTextureUsageRenderTarget (0x04)'
    // TODO: WebGPU Crashes with "destination texture usage doesn't have wgpu::TextureUsage::RenderAttachment"
    testCases.emplace_back("RGBA FLOAT to RGBA16F", PixelDataFormat::RGBA, PixelDataType::FLOAT, TextureFormat::RGBA16F);

    // Test texture formats not all backends support natively.
    // TODO: Vulkan crashes with "VK_FORMAT_R32G32B32_SFLOAT is not supported"
    // TODO: WebGPU Crashes with "destination texture usage doesn't have wgpu::TextureUsage::RenderAttachment"
    testCases.emplace_back("RGB FLOAT to RGB32F", PixelDataFormat::RGB, PixelDataType::FLOAT, TextureFormat::RGB32F);
    testCases.emplace_back("RGB FLOAT to RGB16F", PixelDataFormat::RGB, PixelDataType::FLOAT, TextureFormat::RGB16F);

    // Test packed format uploads.
    // TODO: Vulkan crashes with "Texture at colorAttachment[0] has usage (0x01) which doesn't specify MTLTextureUsageRenderTarget (0x04)"
    // TODO: WebGPU Crashes with "destination texture usage doesn't have wgpu::TextureUsage::RenderAttachment"
    testCases.emplace_back("RGBA UINT_2_10_10_10_REV to RGB10_A2", PixelDataFormat::RGBA, PixelDataType::UINT_2_10_10_10_REV, TextureFormat::RGB10_A2);
    testCases.emplace_back("RGB UINT_10F_11F_11F_REV to R11F_G11F_B10F", PixelDataFormat::RGB, PixelDataType::UINT_10F_11F_11F_REV, TextureFormat::R11F_G11F_B10F);
    testCases.emplace_back("RGB HALF to R11F_G11F_B10F", PixelDataFormat::RGB, PixelDataType::HALF, TextureFormat::R11F_G11F_B10F);

    // Test integer format uploads.
    // TODO: These cases fail on OpenGL and Vulkan.
    // TODO: These cases now also fail on Metal, but at some point previously worked.
    // TODO: These cases fail for WebGPU. However, leaving them causes
    //       Tint Reader Error: error: sampled image must have float component type
    //       Beginning SpirV-output dump with ret 0
//     testCases.emplace_back("RGB_INTEGER UBYTE to RGB8UI", PixelDataFormat::RGB_INTEGER, PixelDataType::UBYTE, TextureFormat::RGB8UI);
//     testCases.emplace_back("RGB_INTEGER USHORT to RGB16UI", PixelDataFormat::RGB_INTEGER, PixelDataType::USHORT, TextureFormat::RGB16UI);
//     testCases.emplace_back("RGB_INTEGER INT to RGB32I", PixelDataFormat::RGB_INTEGER, PixelDataType::INT, TextureFormat::RGB32I);

    // Test uploads with buffer padding.
    // TODO: Vulkan crashes with "Assertion failed: (offset + size <= allocationSize)"
    testCases.emplace_back("RGBA UBYTE to RGBA8 (with buffer padding)", PixelDataFormat::RGBA, PixelDataType::UBYTE, TextureFormat::RGBA8, 64u);
    testCases.emplace_back("RGBA FLOAT to RGBA16F (with buffer padding)", PixelDataFormat::RGBA, PixelDataType::FLOAT, TextureFormat::RGBA16F, 64u);
    testCases.emplace_back("RGB FLOAT to RGB32F (with buffer padding)", PixelDataFormat::RGB, PixelDataType::FLOAT, TextureFormat::RGB32F, 64u);

    // Upload subregions separately.
    // TODO: Vulkan crashes with "Offsets not yet supported"
    testCases.emplace_back("RGBA UBYTE to RGBA8 (subregions)", PixelDataFormat::RGBA, PixelDataType::UBYTE, TextureFormat::RGBA8, 0u, true);
    testCases.emplace_back("RGBA FLOAT to RGBA16F (subregions)", PixelDataFormat::RGBA, PixelDataType::FLOAT, TextureFormat::RGBA16F, 0u, true);
    testCases.emplace_back("RGBA UBYTE to RGBA8 (subregions and buffer padding)", PixelDataFormat::RGBA, PixelDataType::UBYTE, TextureFormat::RGBA8, 64u, true);
    testCases.emplace_back("RGB FLOAT to RGB32F (subregions and buffer padding)", PixelDataFormat::RGB, PixelDataType::FLOAT, TextureFormat::RGB32F, 64u, true);

    auto& api = getDriverApi();

    api.startCapture();

    // The test is executed within this block scope to force destructors to run before
    // executeCommands().
    auto defaultRenderTarget = addCleanup(api.createDefaultRenderTarget());
    for (const auto& t : testCases) {
        // Create a platform-specific SwapChain and make it current.
        auto swapChain = addCleanup(createSwapChain(SWAP_CHAIN_CONFIG_READABLE));
        api.makeCurrent(swapChain, swapChain);

        // Create a program.
        filament::SamplerInterfaceBlock::SamplerInfo samplerInfo { "test", "tex", 0,
            SamplerType::SAMPLER_2D, getSamplerFormat(t.textureFormat), Precision::HIGH, false };

        std::string const fragment = getFormattedFragment(fragmentTemplate, t.textureFormat);
        Shader shader(api, *mCleanup, ShaderConfig{
           .vertexShader = mVertexShader,
           .fragmentShader= fragment,
           .uniforms = {{"test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo}}
        });

        // Create a Texture.
        auto usage = TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE;
        Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                t.textureFormat, 1, kTexSize, kTexSize, 1u, usage));

        // Upload some pixel data.
        if (t.uploadSubregions) {
            api.update3DImage(texture, 0, 0, 0, 0, kHalfTexSize, kHalfTexSize, 1,
                    checkerboardPixelBuffer(t.pixelFormat, t.pixelType, kHalfTexSize,
                            t.bufferPadding));
            api.update3DImage(texture, 0, kHalfTexSize, 0, 0, kHalfTexSize, kHalfTexSize, 1,
                    checkerboardPixelBuffer(t.pixelFormat, t.pixelType, kHalfTexSize,
                            t.bufferPadding));
            api.update3DImage(texture, 0, 0, kHalfTexSize, 0, kHalfTexSize, kHalfTexSize, 1,
                    checkerboardPixelBuffer(t.pixelFormat, t.pixelType, kHalfTexSize,
                            t.bufferPadding));
            api.update3DImage(texture, 0, kHalfTexSize, kHalfTexSize, 0, kHalfTexSize, kHalfTexSize,
                    1,
                    checkerboardPixelBuffer(t.pixelFormat, t.pixelType, kHalfTexSize,
                            t.bufferPadding));
        } else {
            api.update3DImage(texture, 0, 0, 0, 0, kTexSize, kTexSize, 1,
                    checkerboardPixelBuffer(t.pixelFormat, t.pixelType, kTexSize, t.bufferPadding));
        }

        DescriptorSetHandle  descriptorSet = shader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(descriptorSet, 0, texture, SamplerParams{
                .filterMag = SamplerMagFilter::NEAREST,
                .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST });

        api.bindDescriptorSet(descriptorSet, 0, {});

        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport.width = kTexSize;
        params.viewport.height = kTexSize;
        PipelineState state = getColorWritePipelineState();
        shader.addProgramToPipelineState(state);
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = mTriangle.getVertexBufferInfo();
        api.beginRenderPass(defaultRenderTarget, params);
        api.bindPipeline(state);
        api.bindRenderPrimitive(mTriangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        EXPECT_IMAGE(defaultRenderTarget,
                ScreenshotParams(kTexSize, kTexSize, t.name, expectedHash));

        api.commit(swapChain);
        api.endFrame(0);
    }

    api.stopCapture();
}

TEST_F(LoadImageTest, UpdateImageSRGB) {
    auto& api = getDriverApi();
    api.startCapture();

    PixelDataFormat const pixelFormat = PixelDataFormat::RGBA;
    PixelDataType const pixelType = PixelDataType::UBYTE;
    TextureFormat const textureFormat = TextureFormat::SRGB8_A8;

    // Create a platform-specific SwapChain and make it current.
    auto swapChain = addCleanup(createSwapChain(SWAP_CHAIN_CONFIG_READABLE));
    api.makeCurrent(swapChain, swapChain);
    auto defaultRenderTarget = addCleanup(api.createDefaultRenderTarget());

    // Create a program.
    filament::SamplerInterfaceBlock::SamplerInfo samplerInfo { "test", "tex", 0,
        SamplerType::SAMPLER_2D, getSamplerFormat(textureFormat), Precision::HIGH, false };
    std::string const fragment = getFormattedFragment(fragmentTemplate, textureFormat);
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = mVertexShader, .fragmentShader = fragment, .uniforms = {{
            "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo
    }}});

    // Create a texture.
    Handle<HwTexture> const texture =
            addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1, textureFormat, 1, kTexSize,
                    kTexSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    // Create image data.
    size_t components; int bpp;
    getPixelInfo(pixelFormat, pixelType, components, bpp);
    size_t bpl = size_t(kTexSize) * kTexSize * bpp;
    size_t bufferSize = bpl;
    void* buffer = calloc(1, bufferSize);
    PixelBufferDescriptor descriptor(buffer, bufferSize, pixelFormat, pixelType,
            1, 0, 0, kTexSize, [](void* buffer, size_t size, void* user) {
                free(buffer);
            }, nullptr);

    // Add a gradient.
    uint8_t* pixel = (uint8_t*) buffer;
    for (int r = 0; r < kTexSize; r++) {
        for (int c = 0; c < kTexSize; c++) {
            for (int n = 0; n < components; n++) {
                *pixel++ = (c / static_cast<float>(kTexSize)) * 255;
            }
        }
    }

    api.update3DImage(texture, 0, 0, 0, 0, kTexSize, kTexSize, 1, std::move(descriptor));

    api.beginFrame(0, 0, 0);

    // Update samplers.
    DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(descriptorSet, 0, texture, SamplerParams{
            .filterMag = SamplerMagFilter::LINEAR,
            .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST
    });

    api.bindDescriptorSet(descriptorSet, 0, {});

    RenderPassParams params = getClearColorDepthRenderPass();
    params.viewport.width = kTexSize;
    params.viewport.height = kTexSize;
    PipelineState state = getColorWritePipelineState();
    shader.addProgramToPipelineState(state);
    state.primitiveType = PrimitiveType::TRIANGLES;
    state.vertexBufferInfo = mTriangle.getVertexBufferInfo();
    api.beginRenderPass(defaultRenderTarget, params);
    api.bindPipeline(state);
    api.bindRenderPrimitive(mTriangle.getRenderPrimitive());
    api.draw2(0, 3, 1);
    api.endRenderPass();

    EXPECT_IMAGE(defaultRenderTarget,
            ScreenshotParams(kTexSize, kTexSize, "UpdateImageSRGB", 3300305265, false, 8000, 5));

    api.commit(swapChain);
    api.endFrame(0);

    api.stopCapture();
}

TEST_F(LoadImageTest, UpdateImageMipLevel) {
    auto& api = getDriverApi();
    api.startCapture();

    PixelDataFormat pixelFormat = PixelDataFormat::RGBA;
    PixelDataType pixelType = PixelDataType::HALF;
    TextureFormat textureFormat = TextureFormat::RGBA32F;

    // Create a platform-specific SwapChain and make it current.
    auto swapChain = addCleanup(createSwapChain(SWAP_CHAIN_CONFIG_READABLE));
    api.makeCurrent(swapChain, swapChain);
    auto defaultRenderTarget = addCleanup(api.createDefaultRenderTarget());

    // Create a program.
    filament::SamplerInterfaceBlock::SamplerInfo samplerInfo { "test", "tex", 0,
        SamplerType::SAMPLER_2D, getSamplerFormat(textureFormat), Precision::HIGH, false };
    std::string const fragment = getFormattedFragment(fragmentUpdateImageMip, textureFormat);
    Shader shader(api, *mCleanup, ShaderConfig {
        .vertexShader = mVertexShader,
        .fragmentShader = fragment,
        .uniforms = {{"test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo}}
    });

    // Create a texture with 3 mip levels.
    // Base level: 1024
    // Level 1:     512     <-- upload data and sample from this level
    // Level 2:     256
    Handle<HwTexture> texture = addCleanup(
            api.createTexture(SamplerType::SAMPLER_2D, 3, textureFormat, 1, kDoubleTexSize,
                    kDoubleTexSize, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

    // Create image data.
    PixelBufferDescriptor descriptor = checkerboardPixelBuffer(pixelFormat, pixelType, kTexSize);
    api.update3DImage(texture, /* level*/ 1, 0, 0, 0, kTexSize, kTexSize, 1, std::move(descriptor));

    // Update samplers.
    DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(descriptorSet, 0, texture, SamplerParams{
            .filterMag = SamplerMagFilter::LINEAR,
            .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST
    });

    api.bindDescriptorSet(descriptorSet, 0, {});

    {
        RenderFrame frame(api);
        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport.width = kTexSize;
        params.viewport.height = kTexSize;
        PipelineState state = getColorWritePipelineState();
        shader.addProgramToPipelineState(state);
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = mTriangle.getVertexBufferInfo();
        api.beginRenderPass(defaultRenderTarget, params);
        api.bindPipeline(state);
        api.bindRenderPrimitive(mTriangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        EXPECT_IMAGE(defaultRenderTarget,
                ScreenshotParams(kTexSize, kTexSize, "UpdateImageMipLevel", 1875922935));
    }

    api.commit(swapChain);

    api.stopCapture();
}

TEST_F(LoadImageTest, UpdateImage3D) {
    auto& api = getDriverApi();
    api.startCapture();

    PixelDataFormat pixelFormat = PixelDataFormat::RGBA;
    PixelDataType pixelType = PixelDataType::FLOAT;
    TextureFormat textureFormat = TextureFormat::RGBA16F;
    SamplerType samplerType = SamplerType::SAMPLER_2D_ARRAY;
    TextureUsage usage = TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE | TextureUsage::COLOR_ATTACHMENT;

    // Create a platform-specific SwapChain and make it current.
    auto swapChain = addCleanup(createSwapChain(SWAP_CHAIN_CONFIG_READABLE));
    api.makeCurrent(swapChain, swapChain);
    auto defaultRenderTarget = addCleanup(api.createDefaultRenderTarget());

    // Create a program.
    filament::SamplerInterfaceBlock::SamplerInfo samplerInfo { "test", "tex", 0,
        SamplerType::SAMPLER_2D_ARRAY, getSamplerFormat(textureFormat), Precision::HIGH, false };
    std::string fragment = getFormattedFragment(fragmentUpdateImage3DTemplate, samplerType);
    Shader shader(api, *mCleanup, ShaderConfig {
        .vertexShader = mVertexShader,
        .fragmentShader = fragment,
        .uniforms = {{"test_tex", DescriptorType::SAMPLER_2D_ARRAY_FLOAT, samplerInfo}}
    });

    // Create a texture.
    Handle<HwTexture> texture = addCleanup(api.createTexture(samplerType, 1,
            textureFormat, 1, kTexSize, kTexSize, 4, usage));

    // Create image data for all 4 layers.
    size_t components; int bpp;
    getPixelInfo(pixelFormat, pixelType, components, bpp);
    size_t bpl = size_t(kTexSize) * kTexSize * bpp;
    size_t bufferSize = bpl * 4;
    void* buffer = calloc(1, bufferSize);
    PixelBufferDescriptor descriptor(buffer, bufferSize, pixelFormat, pixelType,
            1, 0, 0, kTexSize, [](void* buffer, size_t size, void* user) {
                free(buffer);
            }, nullptr);

    // Only add checkerboard data to the 3rd layer, which we'll sample from.
    uint8_t* thirdLayer = (uint8_t*) buffer + (bpl * 2);
    fillCheckerboard<float>(thirdLayer, kTexSize, kTexSize, components, 1.0f);

    api.update3DImage(texture, 0, 0, 0, 0, kTexSize, kTexSize, 4, std::move(descriptor));

    {
        RenderFrame frame(api);

        // Update samplers.
        DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(descriptorSet, 0, texture, SamplerParams{
                .filterMag = SamplerMagFilter::LINEAR,
                .filterMin = SamplerMinFilter::LINEAR_MIPMAP_NEAREST });

        api.bindDescriptorSet(descriptorSet, 0, {});

        RenderPassParams params = getClearColorDepthRenderPass();
        params.viewport.width = kTexSize;
        params.viewport.height = kTexSize;
        PipelineState state = getColorWritePipelineState();
        shader.addProgramToPipelineState(state);
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = mTriangle.getVertexBufferInfo();
        api.beginRenderPass(defaultRenderTarget, params);
        api.bindPipeline(state);
        api.bindRenderPrimitive(mTriangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        EXPECT_IMAGE(defaultRenderTarget,
                ScreenshotParams(kTexSize, kTexSize, "UpdateImage3D", 1875922935));
    }

    api.stopCapture();
}

TEST_F(LoadImageTest, UpdateImageCompressedMipLevels) {
    auto& driver = getDriver();
    for (TextureFormat const fmt : {
                 TextureFormat::DXT1_RGBA,
                 TextureFormat::DXT1_SRGBA,
                 TextureFormat::DXT5_SRGBA,
                 TextureFormat::ETC2_EAC_RGBA8,
                 TextureFormat::ETC2_EAC_SRGBA8,
                 TextureFormat::RGBA_ASTC_4x4,
                 TextureFormat::SRGB8_ALPHA8_ASTC_4x4,
                 TextureFormat::RGBA_ASTC_6x6,
         }) {
        EXPECT_FALSE(driver.isTextureFormatMipmappable(fmt));
    }

    struct CompressedFormatCase {
        TextureFormat textureFormat;
        CompressedPixelDataType pixelType;
        size_t bytesPerBlock;
        std::array<uint8_t, 16> redBlock;
        std::array<uint8_t, 16> greenBlock;
        std::array<uint8_t, 16> blueBlock;
        std::array<uint8_t, 16> whiteBlock;
    };

    std::array<CompressedFormatCase, 3> const cases = {{
        {
            .textureFormat = TextureFormat::DXT1_RGBA,
            .pixelType = CompressedPixelDataType::DXT1_RGBA,
            .bytesPerBlock = 8,
            // BC1/DXT1 opaque 4-color blocks (color0 > color1, all indices = 0 -> color0).
            .redBlock   = { 0x00, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
            .greenBlock = { 0xE0, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
            .blueBlock  = { 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
            .whiteBlock = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
        },
        {
            .textureFormat = TextureFormat::DXT1_SRGBA,
            .pixelType = CompressedPixelDataType::DXT1_SRGBA,
            .bytesPerBlock = 8,
            .redBlock   = { 0x00, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
            .greenBlock = { 0xE0, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
            .blueBlock  = { 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
            .whiteBlock = { 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
        },
        {
            .textureFormat = TextureFormat::RGBA_ASTC_4x4,
            .pixelType = CompressedPixelDataType::RGBA_ASTC_4x4,
            .bytesPerBlock = 16,
            // ASTC LDR UNORM16 void-extent blocks with constant RGBA values.
            .redBlock   = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                            0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF },
            .greenBlock = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                            0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xFF },
            .blueBlock  = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                            0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF },
            .whiteBlock = { 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF },
        },
    }};

    std::string const fragmentAllMips = R"(#version 450 core

layout(location = 0) out vec4 fragColor;
layout(binding = 0, set = 0) uniform sampler2D test_tex;

void main() {
    vec2 uv = vec2(0.5);
    float m0 = textureLod(test_tex, uv, 0.0).r;
    float m1 = textureLod(test_tex, uv, 1.0).g;
    float m2 = textureLod(test_tex, uv, 2.0).b;
    float m3 = textureLod(test_tex, uv, 3.0).r;
    fragColor = vec4(m0, m1, m2, m3);
}
)";

    auto& api = getDriverApi();
    bool testedAny = false;
    constexpr uint32_t kBaseSize = 8;
    constexpr uint8_t kLevels = 4; // 8x8, 4x4, 2x2, 1x1

    auto swapChain = addCleanup(api.createSwapChainHeadless(kBaseSize, kBaseSize, 0));
    api.makeCurrent(swapChain, swapChain);

    TrianglePrimitive fsTriangle(api);
    math::float2 const fsVertices[3] = { { -1.0f, -1.0f }, { 3.0f, -1.0f }, { -1.0f, 3.0f } };
    fsTriangle.updateVertices(fsVertices);

    filament::SamplerInterfaceBlock::SamplerInfo samplerInfo = { "test", "tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false };
    Shader shader(api, *mCleanup, ShaderConfig{
        .vertexShader = mVertexShader,
        .fragmentShader = fragmentAllMips,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });

    for (auto const& c : cases) {
        if (!driver.isTextureFormatSupported(c.textureFormat)) {
            continue;
        }
        testedAny = true;

        Handle<HwTexture> const texture = addCleanup(api.createTexture(SamplerType::SAMPLER_2D,
                kLevels, c.textureFormat, 1, kBaseSize, kBaseSize, 1,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));

        std::array<std::array<uint8_t, 16> const*, kLevels> const mipBlocks = {
            &c.redBlock, &c.greenBlock, &c.blueBlock, &c.whiteBlock
        };
        for (uint8_t level = 0; level < kLevels; ++level) {
            uint32_t const mipDim = std::max(1u, kBaseSize >> level);
            uint32_t const blocksPerSide = (mipDim + 3u) / 4u;
            uint32_t const blockCount = blocksPerSide * blocksPerSide;
            size_t const dataSize = blockCount * c.bytesPerBlock;
            auto* data = static_cast<uint8_t*>(malloc(dataSize));
            for (uint32_t b = 0; b < blockCount; ++b) {
                memcpy(data + b * c.bytesPerBlock, mipBlocks[level]->data(), c.bytesPerBlock);
            }
            PixelBufferDescriptor descriptor(data, dataSize, c.pixelType,
                    static_cast<uint32_t>(dataSize),
                    [](void* buf, size_t, void*) { free(buf); }, nullptr);
            api.update3DImage(texture, level, 0, 0, 0, mipDim, mipDim, 1, std::move(descriptor));
        }

        Handle<HwTexture> const rtTex = addCleanup(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kBaseSize, kBaseSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_SRC));
        Handle<HwRenderTarget> const rt = addCleanup(api.createRenderTarget(
                TargetBufferFlags::COLOR, kBaseSize, kBaseSize, 1, 0, {{ rtTex, 0 }}, {}, {}));

        DescriptorSetHandle descriptorSet = shader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(descriptorSet, 0, texture, SamplerParams{
                .filterMag = SamplerMagFilter::NEAREST,
                .filterMin = SamplerMinFilter::NEAREST_MIPMAP_NEAREST,
        });

        RenderPassParams params = getClearColorDepthRenderPass(math::double4(0, 0, 0, 0));
        params.viewport.width = kBaseSize;
        params.viewport.height = kBaseSize;
        PipelineState state = getColorWritePipelineState();
        shader.addProgramToPipelineState(state);
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = fsTriangle.getVertexBufferInfo();

        api.beginFrame(0, 0, 0);
        api.bindDescriptorSet(descriptorSet, 0, {});
        api.beginRenderPass(rt, params);
        api.bindPipeline(state);
        api.bindRenderPrimitive(fsTriangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        size_t const readSize = kBaseSize * kBaseSize * 4;
        void* readBuf = calloc(1, readSize);
        bool finished = false;
        PixelBufferDescriptor readDesc(readBuf, readSize, PixelDataFormat::RGBA,
                PixelDataType::UBYTE, 1, 0, 0, kBaseSize,
                [](void* buf, size_t size, void* user) {
                    *static_cast<bool*>(user) = true;
                    auto const* pixels = static_cast<uint8_t const*>(buf);
                    EXPECT_GE(size, 4u);
                    EXPECT_EQ(pixels[0], 255);
                    EXPECT_EQ(pixels[1], 255);
                    EXPECT_EQ(pixels[2], 255);
                    EXPECT_EQ(pixels[3], 255);
                    free(buf);
                },
                &finished);
        api.readTexture(rtTex, 0, 0, 0, 0, kBaseSize, kBaseSize, std::move(readDesc));
        api.commit(swapChain);
        api.endFrame(0);
        flushAndWait();
        EXPECT_TRUE(finished);
    }

    if (!testedAny) {
        GTEST_SKIP() << "Neither DXT1_RGBA nor RGBA_ASTC_4x4 is supported on this device.";
    }
}

} // namespace test
