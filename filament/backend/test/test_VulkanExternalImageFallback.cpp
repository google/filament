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
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/utils/Image.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <math/mat3.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr uint32_t SIZE = 64;
constexpr uint32_t MAX_IMAGE_DIM = 4096;
constexpr uint32_t MAX_IMAGE_ARRAY_LAYERS = 512;
constexpr size_t MIN_CMD_BUFFER_SIZE = 1 * 1024 * 1024;
constexpr size_t CMD_BUFFER_SIZE = 3 * MIN_CMD_BUFFER_SIZE;

std::string const CENTER_VERTEX_SHADER(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.25, 1.0);
}
)");

std::string const SAMPLE_FRAGMENT_SHADER(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = texelFetch(test_tex, ivec2(0, 0), 0);
}
)");

fvkutils::AndroidExternalImageDesc makeValidAndroidDesc() {
    return {
        .width = 64,
        .height = 64,
        .layers = 1,
    };
}

VulkanPlatform::ExternalImageMetadata makeValidRgbaMetadata() {
    return {
        .filamentFormat = TextureFormat::RGBA8,
        .filamentUsage = TextureUsage::SAMPLEABLE,
        .width = 64,
        .height = 64,
        .mipLevels = 1,
        .layers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
        .allocationSize = 64u * 64u * 4u,
        .memoryTypeBits = 1u,
    };
}

RenderPassParams makeClearPass(math::double4 clearColor) {
    RenderPassParams params = {};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = clearColor;
    params.viewport = { 0, 0, SIZE, SIZE };
    return params;
}

void queueReadback(DriverApi& api, Handle<HwRenderTarget> rt, std::vector<uint8_t>& pixels,
        bool& readDone) {
    pixels.assign(SIZE * SIZE * 4, 0);
    readDone = false;
    PixelBufferDescriptor descriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) {
                *static_cast<bool*>(user) = true;
            },
            &readDone);
    api.readPixels(rt, 0, 0, SIZE, SIZE, std::move(descriptor));
}

void expectPixel(std::vector<uint8_t> const& pixels, uint32_t x, uint32_t y,
        uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    size_t const offset = (y * SIZE + x) * 4;
    EXPECT_EQ(pixels[offset + 0], r);
    EXPECT_EQ(pixels[offset + 1], g);
    EXPECT_EQ(pixels[offset + 2], b);
    EXPECT_EQ(pixels[offset + 3], a);
}

// Reproduces the driver-thread import failure where frame-thread metadata passes validation
// (e.g. valid width/height) while createVkImageFromExternal fails and returns an empty ImageData.
class FailingCreateExternalImagePlatform : public VulkanPlatform {
public:
    ExternalImageMetadata metadataToReturn = {};
    mutable int extractMetadataCalls = 0;
    mutable int createVkImageCalls = 0;

    ExternalImageMetadata extractExternalImageMetadata(
            ExternalImageHandleRef image) const override {
        ++extractMetadataCalls;
        return metadataToReturn;
    }

    ImageData createVkImageFromExternal(ExternalImageHandleRef image,
            uint32_t logicalWidth, uint32_t logicalHeight) const override {
        ++createVkImageCalls;
        return {};
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }
};

class VulkanExternalImageFallbackTest : public BackendTest {
protected:
    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(SIZE, SIZE, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    Handle<HwTexture> createColorTexture() {
        TextureUsage const usage = TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                TextureUsage::BLIT_SRC;
        return addCleanup(getDriverApi().createTexture(
                SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, SIZE, SIZE, 1, usage));
    }
};

TEST(VulkanExternalImageValidationTest, AcceptsValidExternalImageDescriptorsAndProperties) {
    auto const desc = makeValidAndroidDesc();
    EXPECT_TRUE(fvkutils::validateAndroidExternalImageDesc(
            desc, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto protectedDesc = desc;
    protectedDesc.isProtected = true;
    EXPECT_TRUE(fvkutils::validateAndroidExternalImageDesc(
            protectedDesc, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, true));

    auto stereoDesc = desc;
    stereoDesc.layers = 2;
    EXPECT_TRUE(fvkutils::validateAndroidExternalImageDesc(
            stereoDesc, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto maxLayersDesc = desc;
    maxLayersDesc.layers = 255;
    EXPECT_TRUE(fvkutils::validateAndroidExternalImageDesc(
            maxLayersDesc, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto cubemapDesc = desc;
    cubemapDesc.layers = 6;
    cubemapDesc.hasGpuCubeMapUsage = true;
    EXPECT_TRUE(fvkutils::validateAndroidExternalImageDesc(
            cubemapDesc, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto cubemapArrayDesc = cubemapDesc;
    cubemapArrayDesc.layers = 12;
    EXPECT_TRUE(fvkutils::validateAndroidExternalImageDesc(
            cubemapArrayDesc, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto const rgbaMeta = makeValidRgbaMetadata();
    EXPECT_TRUE(rgbaMeta.valid());
    EXPECT_TRUE(fvkutils::validateExternalImageProperties(rgbaMeta, true, 0, false));

    auto cubemapRgbaMeta = rgbaMeta;
    cubemapRgbaMeta.layers = 6;
    EXPECT_TRUE(fvkutils::validateExternalImageProperties(cubemapRgbaMeta, true, 0, true));

    // Drivers such as Goldfish/gfxstream report allocationSize == 0 for GPU-only AHardwareBuffers.
    auto zeroAllocRgbaMeta = rgbaMeta;
    zeroAllocRgbaMeta.allocationSize = 0;
    EXPECT_TRUE(fvkutils::validateExternalImageProperties(zeroAllocRgbaMeta, true, 0, false));

    auto hwYuvMeta = rgbaMeta;
    hwYuvMeta.format = VK_FORMAT_UNDEFINED;
    hwYuvMeta.isChromaConversionRequired = true;
    EXPECT_TRUE(fvkutils::validateExternalImageProperties(hwYuvMeta, true, 0x1234u, false));

    auto zeroAllocHwYuvMeta = hwYuvMeta;
    zeroAllocHwYuvMeta.allocationSize = 0;
    EXPECT_TRUE(fvkutils::validateExternalImageProperties(zeroAllocHwYuvMeta, true, 0x1234u, false));

    auto swYuvMeta = rgbaMeta;
    swYuvMeta.isStagingRequired = true;
    swYuvMeta.allocationSize = 0;
    swYuvMeta.memoryTypeBits = 0;
    EXPECT_TRUE(fvkutils::validateExternalImageProperties(swYuvMeta, false, 0, false));
}

TEST(VulkanExternalImageValidationTest, RejectsInvalidLayerCountsAndCubemapAhb) {
    auto zeroLayers = makeValidAndroidDesc();
    zeroLayers.layers = 0;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            zeroLayers, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    // Capped at uint8_t max (255) even when maxImageArrayLayers is larger.
    auto tooManyLayersForUint8 = makeValidAndroidDesc();
    tooManyLayersForUint8.layers = 256;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            tooManyLayersForUint8, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto exceedsDeviceLimit = makeValidAndroidDesc();
    exceedsDeviceLimit.layers = 5;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            exceedsDeviceLimit, MAX_IMAGE_DIM, /*maxImageArrayLayers=*/4, false));

    auto cubemapOneLayer = makeValidAndroidDesc();
    cubemapOneLayer.hasGpuCubeMapUsage = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            cubemapOneLayer, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto cubemapFiveLayers = makeValidAndroidDesc();
    cubemapFiveLayers.layers = 5;
    cubemapFiveLayers.hasGpuCubeMapUsage = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            cubemapFiveLayers, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto cubemapNonMultipleOfSix = makeValidAndroidDesc();
    cubemapNonMultipleOfSix.layers = 7;
    cubemapNonMultipleOfSix.hasGpuCubeMapUsage = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            cubemapNonMultipleOfSix, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto cubemapNonSquare = makeValidAndroidDesc();
    cubemapNonSquare.width = 64;
    cubemapNonSquare.height = 32;
    cubemapNonSquare.layers = 6;
    cubemapNonSquare.hasGpuCubeMapUsage = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            cubemapNonSquare, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));
}

// Unmapped usage yielding VkImageUsageFlags=0 (e.g. GPU_CUBE_MAP or GPU_MIPMAP_COMPLETE alone),
// GPU_DATA_BUFFER, and BLOB format.
TEST(VulkanExternalImageValidationTest, RejectsZeroUsageAndUnsupportedAhbUsages) {
    auto cubeMapZeroUsage = makeValidRgbaMetadata();
    cubeMapZeroUsage.layers = 6;
    cubeMapZeroUsage.usage = 0;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(cubeMapZeroUsage, false, 0, true));

    auto zeroMappedUsage = makeValidRgbaMetadata();
    zeroMappedUsage.usage = 0;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(zeroMappedUsage, false, 0, false));

    auto dataBuffer = makeValidAndroidDesc();
    dataBuffer.hasGpuDataBufferUsage = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            dataBuffer, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto blobFormat = makeValidAndroidDesc();
    blobFormat.isBlobFormat = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            blobFormat, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));
}

TEST(VulkanExternalImageValidationTest, RejectsInvalidDimensionsAndUnsupportedProtected) {
    auto zeroWidth = makeValidAndroidDesc();
    zeroWidth.width = 0;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            zeroWidth, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto zeroHeight = makeValidAndroidDesc();
    zeroHeight.height = 0;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            zeroHeight, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto oversizedWidth = makeValidAndroidDesc();
    oversizedWidth.width = MAX_IMAGE_DIM + 1;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            oversizedWidth, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto oversizedHeight = makeValidAndroidDesc();
    oversizedHeight.height = MAX_IMAGE_DIM + 1;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            oversizedHeight, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));

    auto protectedWithoutSupport = makeValidAndroidDesc();
    protectedWithoutSupport.isProtected = true;
    EXPECT_FALSE(fvkutils::validateAndroidExternalImageDesc(
            protectedWithoutSupport, MAX_IMAGE_DIM, MAX_IMAGE_ARRAY_LAYERS, false));
}

TEST(VulkanExternalImageValidationTest, RejectsInvalidExternalFormatAndNonYuvProperties) {
    auto hwYuv = makeValidRgbaMetadata();
    hwYuv.format = VK_FORMAT_UNDEFINED;
    hwYuv.isChromaConversionRequired = true;

    EXPECT_FALSE(fvkutils::validateExternalImageProperties(hwYuv, true, 0, false));
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(hwYuv, false, 0x1234u, false));

    auto hwYuvCubeMap = hwYuv;
    hwYuvCubeMap.layers = 6;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(hwYuvCubeMap, true, 0x1234u, true));

    auto hwYuvZeroMemBits = hwYuv;
    hwYuvZeroMemBits.memoryTypeBits = 0;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(hwYuvZeroMemBits, true, 0x1234u, false));

    auto swYuvMultiLayer = makeValidRgbaMetadata();
    swYuvMultiLayer.isStagingRequired = true;
    swYuvMultiLayer.layers = 2;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(swYuvMultiLayer, false, 0, false));

    auto swYuvCubeMap = swYuvMultiLayer;
    swYuvCubeMap.layers = 6;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(swYuvCubeMap, false, 0, true));

    auto undefinedFormat = makeValidRgbaMetadata();
    undefinedFormat.format = VK_FORMAT_UNDEFINED;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(undefinedFormat, true, 0, false));

    auto zeroMemBits = makeValidRgbaMetadata();
    zeroMemBits.memoryTypeBits = 0;
    EXPECT_FALSE(fvkutils::validateExternalImageProperties(zeroMemBits, true, 0, false));

    VulkanPlatform::ExternalImageMetadata zeroMips = makeValidRgbaMetadata();
    zeroMips.mipLevels = 0;
    EXPECT_FALSE(zeroMips.valid());

    VulkanPlatform::ExternalImageMetadata zeroLayers = makeValidRgbaMetadata();
    zeroLayers.layers = 0;
    EXPECT_FALSE(zeroLayers.valid());
}

TEST_F(VulkanExternalImageFallbackTest, InvalidExternalImageBindsClearedFallback) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan external image fallback is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = CENTER_VERTEX_SHADER,
            .fragmentShader = SAMPLE_FRAGMENT_SHADER,
            .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
    });

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    // Desktop VulkanPlatform returns empty metadata, exercising the shared fallback texture.
    auto extTex1 = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, 16, 16, TextureUsage::SAMPLEABLE,
            Platform::ExternalImageHandle());
    auto extTex2 = addCleanup(api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, 32, 32, TextureUsage::SAMPLEABLE,
            Platform::ExternalImageHandle()));
    auto swizzledFallback = addCleanup(api.createTextureViewSwizzle(extTex1,
            TextureSwizzle::CHANNEL_3, TextureSwizzle::CHANNEL_0, TextureSwizzle::CHANNEL_1,
            TextureSwizzle::CHANNEL_2));

    auto makeDescriptorSet = [&](Handle<HwTexture> tex) {
        DescriptorSetHandle const ds = shader.createDescriptorSet(api);
        api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
                .filterMag = SamplerMagFilter::NEAREST,
                .filterMin = SamplerMinFilter::NEAREST,
        });
        return ds;
    };
    DescriptorSetHandle const ds1 = makeDescriptorSet(extTex1);
    DescriptorSetHandle const ds2 = makeDescriptorSet(extTex2);
    DescriptorSetHandle const dsSwizzle = makeDescriptorSet(swizzledFallback);

    auto colorTex = createColorTexture();
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, SIZE, SIZE, 1, 1, {{ colorTex }}, {}, {}));

    auto renderAndReadback = [&](math::double4 clearColor, DescriptorSetHandle ds,
                                     std::vector<uint8_t>& pixels, bool& readDone) {
        api.beginRenderPass(rt, makeClearPass(clearColor));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(api, rt, pixels, readDone);
    };

    std::vector<uint8_t> pixels1;
    std::vector<uint8_t> pixels2;
    std::vector<uint8_t> pixelsSwizzle;
    bool readDone1 = false;
    bool readDone2 = false;
    bool readDoneSwizzle = false;

    // Pass 1: red clear, sample first fallback handle -> opaque black (0, 0, 0, 255).
    {
        RenderFrame frame(api);
        renderAndReadback({ 1.0, 0.0, 0.0, 1.0 }, ds1, pixels1, readDone1);
        api.commit(swapChain);
    }
    flushAndWait();

    // Destroy the first fallback handle before sampling the remaining handles sharing its state.
    api.destroyTexture(extTex1);
    flushAndWait();

    // Pass 2 & 3: green clear with second fallback handle; blue clear with swizzle view (A -> R).
    {
        RenderFrame frame(api);
        renderAndReadback({ 0.0, 1.0, 0.0, 1.0 }, ds2, pixels2, readDone2);
        renderAndReadback({ 0.0, 0.0, 1.0, 1.0 }, dsSwizzle, pixelsSwizzle, readDoneSwizzle);
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone1);
    expectPixel(pixels1, 0, 0, 255, 0, 0, 255);
    expectPixel(pixels1, SIZE / 2, SIZE / 2, 0, 0, 0, 255);

    ASSERT_TRUE(readDone2);
    expectPixel(pixels2, 0, 0, 0, 255, 0, 255);
    expectPixel(pixels2, SIZE / 2, SIZE / 2, 0, 0, 0, 255);

    ASSERT_TRUE(readDoneSwizzle);
    expectPixel(pixelsSwizzle, 0, 0, 0, 0, 255, 255);
    expectPixel(pixelsSwizzle, SIZE / 2, SIZE / 2, 255, 0, 0, 0);
}

TEST_F(VulkanExternalImageFallbackTest, InvalidStreamedExternalImageSkipsFrame) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan external image stream handling is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto stream = api.createStreamAcquired();

    int dummyBuffer = 0;
    auto noopRelease = +[](void*, void*) {};
    api.setAcquiredImage(stream, &dummyBuffer, math::mat3f{}, nullptr, noopRelease, nullptr);
    api.updateStreams(&api);

    {
        RenderFrame frame(api);
        api.commit(swapChain);
    }
    flushAndWait();

    api.destroyStream(stream);
    flushAndWait();
}

// Repro driver-thread path: metadata has valid dimensions (e.g. layers=6 cubemap or usage=0
// slipping past a width/height-only check) and createVkImageFromExternal fails returning empty
// ImageData. Verifies createTextureExternalImage2R binds the fallback texture without aborting.
TEST(VulkanExternalImageDriverFallbackTest, CreateVkImageFailureFallsBackWithoutAbort) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    FailingCreateExternalImagePlatform platform;
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    CommandBufferQueue queue(MIN_CMD_BUFFER_SIZE, CMD_BUFFER_SIZE, /*paused=*/false);
    CommandStream api(*driver, queue.getCircularBuffer());

    auto flushAndWait = [&]() {
        api.finish();
        queue.flush();
        auto buffers = queue.waitForCommands();
        for (auto& item : buffers) {
            if (item.begin) {
                api.execute(item.begin);
                queue.releaseBuffer(item);
            }
        }
        driver->purge();
    };

    {
        Cleanup cleanup(api);
        auto swapChain = cleanup.add(api.createSwapChainHeadless(SIZE, SIZE, 0));
        api.makeCurrent(swapChain, swapChain);

        TrianglePrimitive triangle(api);
        SamplerInterfaceBlock::SamplerInfo const samplerInfo{
                "backend_test", "test_tex", 0,
                SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
        };
        Shader shader(api, cleanup, ShaderConfig{
                .vertexShader = CENTER_VERTEX_SHADER,
                .fragmentShader = SAMPLE_FRAGMENT_SHADER,
                .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo }},
        });

        PipelineState ps = {};
        ps.rasterState.colorWrite = true;
        ps.rasterState.depthWrite = false;
        ps.rasterState.depthFunc = RasterState::DepthFunc::A;
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();

        // Trigger (a) shape on driver thread: 64x64 layers=6 reaches createVkImageFromExternal,
        // which fails Vulkan image creation and returns empty ImageData.
        platform.metadataToReturn = makeValidRgbaMetadata();
        platform.metadataToReturn.layers = 6;
        auto extTexLayers = cleanup.add(api.createTextureExternalImage2(
                SamplerType::SAMPLER_EXTERNAL, TextureFormat::RGBA8, 64, 64,
                TextureUsage::SAMPLEABLE, Platform::ExternalImageHandle()));
        flushAndWait();

        // Trigger (b) shape on driver thread: 64x64 usage=0 reaches createVkImageFromExternal,
        // which fails Vulkan image creation and returns empty ImageData.
        platform.metadataToReturn = makeValidRgbaMetadata();
        platform.metadataToReturn.usage = 0;
        auto extTexZeroUsage = cleanup.add(api.createTextureExternalImage2(
                SamplerType::SAMPLER_EXTERNAL, TextureFormat::RGBA8, 64, 64,
                TextureUsage::SAMPLEABLE, Platform::ExternalImageHandle()));
        flushAndWait();

        EXPECT_EQ(platform.extractMetadataCalls, 2);
        EXPECT_EQ(platform.createVkImageCalls, 2);

        auto colorTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE |
                        TextureUsage::BLIT_SRC));
        auto rt = cleanup.add(api.createRenderTarget(
                TargetBufferFlags::COLOR0, SIZE, SIZE, 1, 1, {{ colorTex }}, {}, {}));

        auto bindAndDraw = [&](Handle<HwTexture> tex, math::double4 clearColor,
                                   std::vector<uint8_t>& pixels, bool& readDone) {
            DescriptorSetHandle const ds = shader.createDescriptorSet(api);
            api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
                    .filterMag = SamplerMagFilter::NEAREST,
                    .filterMin = SamplerMinFilter::NEAREST,
            });
            RenderFrame frame(api);
            api.beginRenderPass(rt, makeClearPass(clearColor));
            api.bindDescriptorSet(ds, 0, {});
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();
            queueReadback(api, rt, pixels, readDone);
            api.commit(swapChain);
        };

        std::vector<uint8_t> pixelsLayers;
        std::vector<uint8_t> pixelsZeroUsage;
        bool readDoneLayers = false;
        bool readDoneZeroUsage = false;

        bindAndDraw(extTexLayers, { 1.0, 0.0, 0.0, 1.0 }, pixelsLayers, readDoneLayers);
        flushAndWait();

        bindAndDraw(extTexZeroUsage, { 0.0, 1.0, 0.0, 1.0 }, pixelsZeroUsage, readDoneZeroUsage);
        flushAndWait();

        ASSERT_TRUE(readDoneLayers);
        expectPixel(pixelsLayers, 0, 0, 255, 0, 0, 255);
        expectPixel(pixelsLayers, SIZE / 2, SIZE / 2, 0, 0, 0, 255);

        ASSERT_TRUE(readDoneZeroUsage);
        expectPixel(pixelsZeroUsage, 0, 0, 0, 255, 0, 255);
        expectPixel(pixelsZeroUsage, SIZE / 2, SIZE / 2, 0, 0, 0, 255);
    }
    flushAndWait();

    driver->terminate();
    delete driver;
}

} // anonymous namespace

} // namespace test
