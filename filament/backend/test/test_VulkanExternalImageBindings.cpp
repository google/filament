/*
 * Copyright (C) 2027 The Android Open Source Project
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
#include "ShaderGenerator.h"
#include "TrianglePrimitive.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanStreamedImageManager.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>
#include <backend/Program.h>

#include <bluevk/BlueVK.h>

#include <math/vec3.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

struct VulkanExternalImageTestPeer {
    static fvkmemory::resource_ptr<VulkanDescriptorSet> getSet(VulkanDriver& driver,
            DescriptorSetHandle dsh) {
        return fvkmemory::resource_ptr<VulkanDescriptorSet>::cast(&driver.mResourceManager, dsh);
    }

    // What the command queued by updateStreams() does, except for wrapping the raw image, which is
    // only possible on Android.
    static void acquireStreamedImage(VulkanDriver& driver, StreamHandle sh,
            Platform::ExternalImageHandle image) {
        auto stream = fvkmemory::resource_ptr<VulkanStream>::cast(&driver.mResourceManager, sh);
        void* const key = image.get();
        auto texture = driver.mStreamedImageManager.getTexture(stream, key);
        if (!texture) {
            texture = driver.importStreamedImage(stream, key, image);
        }
        ASSERT_TRUE(bool(texture));
        driver.setStreamedImage(stream, texture);
    }

    static bool canAcquireStage(VulkanDriver& driver, size_t size) {
        return bool(driver.mStagePool.tryAcquireStage(size));
    }

    // The number of VkDescriptorSets that `set` owns, including the retired ones.
    static size_t vkSetCount(VulkanDescriptorSet const& set) {
        return size_t(std::count_if(set.mSets.begin(), set.mSets.end(),
                [](auto const& entry) { return entry.vkSet != VK_NULL_HANDLE; }));
    }

    // Makes the staging memory that is not in use available again, as is done between frames.
    static void reclaimStages(VulkanDriver& driver) {
        driver.mResourceManager.gc();
        driver.mStagePool.reclaimCompleted();
    }

    static size_t cachedStreamTextureCount(VulkanDriver& driver) {
        return driver.mStreamedImageManager.mStreamTextures.size();
    }

    static size_t streamedBindingCount(VulkanDriver& driver) {
        return driver.mStreamedImageManager.mStreamedTexturesBindings.size();
    }

    static size_t externalBindingCount(VulkanDriver& driver) {
        return driver.mExternalImageManager.mSetBindings.size();
    }

    static uint32_t externalSamplerSetCount(VulkanDriver& driver) {
        return driver.mExternalSamplerSetCount;
    }

    static bool hasExternalSamplers(VulkanDriver& driver) { return driver.hasExternalSamplers(); }

    static bool isBindInDrawPending(VulkanDriver& driver) {
        return driver.mPipelineState.bindInDraw.first;
    }

    static VkPipelineLayout getPipelineLayout(VulkanDriver& driver) {
        return driver.mPipelineState.pipelineLayout;
    }

    static VkPhysicalDeviceMemoryProperties const& getMemoryProperties(VulkanDriver& driver) {
        return driver.mContext.getMemoryProperties();
    }
};

namespace {

using Peer = VulkanExternalImageTestPeer;

constexpr uint32_t SIZE = 16;
constexpr uint32_t YUV_SIZE = 32;
constexpr size_t MIN_CMD_BUFFER_SIZE = 1 * 1024 * 1024;
constexpr size_t CMD_BUFFER_SIZE = 3 * MIN_CMD_BUFFER_SIZE;
constexpr VkFormat NV12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;

std::string const FULLSCREEN_VERTEX_SHADER(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const FRAGMENT_SHADER(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 color;
} params;
layout(set = 1, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = params.color * vec4(texture(test_tex, vec2(0.5)).rgb, 1.0);
}
)");

std::string const PUSH_CONSTANT_FRAGMENT_SHADER(R"(#version 450 core
layout(push_constant) uniform Constants {
    float scale;
} constants;
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 color;
} params;
layout(set = 1, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = constants.scale * params.color * vec4(texture(test_tex, vec2(0.5)).rgb, 1.0);
}
)");

// A picture with a single color. Images use an identity conversion by default, in which case
// sampling them returns (v, y, u).
struct FakeExternalImage : public Platform::ExternalImage {
    bool isYuv = true;
    uint32_t size = YUV_SIZE;
    ubyte3 yuv = {};
    VkSamplerYcbcrModelConversion model = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
};

// Creates actual images on desktop, in the same way as VulkanPlatformAndroid does.
class FakeExternalImagePlatform : public VulkanPlatform {
public:
    mutable int extractCalls = 0;
    mutable int createCalls = 0;
    mutable int createWithMetadataCalls = 0;
    mutable int copyCalls = 0;
    mutable std::set<VkImage> images;

    static Platform::ExternalImageHandle createYuvImage(ubyte3 yuv,
            VkSamplerYcbcrModelConversion model =
                    VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY) {
        auto* image = new FakeExternalImage();
        image->yuv = yuv;
        image->model = model;
        return Platform::ExternalImageHandle(image);
    }

    static Platform::ExternalImageHandle createRgbaImage() {
        auto* image = new FakeExternalImage();
        image->isYuv = false;
        return Platform::ExternalImageHandle(image);
    }

    VkFormatFeatureFlags getNv12Features() const {
        VkFormatProperties props = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(getPhysicalDevice(), NV12, &props);
        return props.optimalTilingFeatures;
    }

    bool isNv12Supported() const {
        constexpr VkFormatFeatureFlags REQUIRED = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT;
        constexpr VkFormatFeatureFlags CHROMA_LOCATIONS =
                VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT |
                VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
        VkFormatFeatureFlags const features = getNv12Features();
        return (features & REQUIRED) == REQUIRED && (features & CHROMA_LOCATIONS) != 0;
    }

    bool areCachedPropertiesValid() const {
        VkPhysicalDeviceMemoryProperties memory = {};
        bluevk::vkGetPhysicalDeviceMemoryProperties(getPhysicalDevice(), &memory);
        VkPhysicalDeviceProperties properties = {};
        bluevk::vkGetPhysicalDeviceProperties(getPhysicalDevice(), &properties);
        auto const& cached = getPhysicalDeviceMemoryProperties();
        bool same = cached.memoryTypeCount > 0 && cached.memoryTypeCount == memory.memoryTypeCount;
        for (uint32_t i = 0; same && i < memory.memoryTypeCount; ++i) {
            same = cached.memoryTypes[i].propertyFlags == memory.memoryTypes[i].propertyFlags;
        }
        return same && getPhysicalDeviceLimits().maxImageDimension2D ==
                properties.limits.maxImageDimension2D;
    }

    ExternalImageMetadata extractExternalImageMetadata(
            ExternalImageHandleRef handle) const override {
        ++extractCalls;
        auto const& image = static_cast<FakeExternalImage const&>(*handle);
        ExternalImageMetadata metadata = {
            .filamentFormat = TextureFormat::RGBA8,
            .filamentUsage = TextureUsage::SAMPLEABLE,
            .width = image.size,
            .height = image.size,
            .mipLevels = 1,
            .layers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .format = image.isYuv ? NV12 : VK_FORMAT_R8G8B8A8_UNORM,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        };
        metadata.ycbcrModel = image.model;
        metadata.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
        VkChromaLocation const chromaLocation =
                (getNv12Features() & VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT)
                        ? VK_CHROMA_LOCATION_COSITED_EVEN
                        : VK_CHROMA_LOCATION_MIDPOINT;
        metadata.xChromaOffset = chromaLocation;
        metadata.yChromaOffset = chromaLocation;
        metadata.isStagingRequired = image.isYuv;
        metadata.isChromaConversionRequired = image.isYuv;
        return metadata;
    }

    bool copyExternalImageToMemoryYUV(ExternalImageHandleRef handle, void* dstData, size_t dstSize,
            uint32_t width, uint32_t height) const override {
        ++copyCalls;
        auto const& image = static_cast<FakeExternalImage const&>(*handle);
        auto const layout = fvkutils::computeYuv420StagingLayout(width, height);
        EXPECT_GE(dstSize, layout.totalBufferSize);
        EXPECT_EQ(uintptr_t(dstData) % 4, 0u);
        auto* dst = static_cast<uint8_t*>(dstData);
        std::memset(dst, image.yuv[0], layout.yPlaneSize);
        for (size_t i = layout.uvPlaneOffset; i < layout.totalBufferSize; i += 2) {
            dst[i] = image.yuv[1];
            dst[i + 1] = image.yuv[2];
        }
        return true;
    }

    ImageData createVkImageFromExternal(ExternalImageHandleRef image, uint32_t logicalWidth,
            uint32_t logicalHeight) const override {
        ++createCalls;
        return createVkImageFromExternal(image, logicalWidth, logicalHeight,
                extractExternalImageMetadata(image));
    }

    ImageData createVkImageFromExternal(ExternalImageHandleRef, uint32_t, uint32_t,
            ExternalImageMetadata const& metadata) const override {
        ++createWithMetadataCalls;
        ImageData data;
        VkImageCreateInfo const imageInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = metadata.format,
            .extent = { metadata.width, metadata.height, 1 },
            .mipLevels = metadata.mipLevels,
            .arrayLayers = metadata.layers,
            .samples = metadata.samples,
            .usage = metadata.usage,
        };
        auto& internal = data.internal;
        bluevk::vkCreateImage(getDevice(), &imageInfo, VKALLOC, &internal.image);
        images.insert(internal.image);

        VkMemoryRequirements reqs;
        bluevk::vkGetImageMemoryRequirements(getDevice(), internal.image, &reqs);
        VkMemoryAllocateInfo const allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = reqs.size,
            .memoryTypeIndex =
                    VulkanContext::selectMemoryType(getPhysicalDeviceMemoryProperties(),
                            reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
        };
        bluevk::vkAllocateMemory(getDevice(), &allocInfo, VKALLOC, &internal.memory);
        bluevk::vkBindImageMemory(getDevice(), internal.image, internal.memory, 0);
        if (metadata.isStagingRequired) {
            internal.stagingWidth = metadata.width;
            internal.stagingHeight = metadata.height;
        }
        return data;
    }

protected:
    VkDevice createVkDevice(VkDeviceCreateInfo const& info) noexcept override;

    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }
};

struct Hooks {
    FakeExternalImagePlatform* platform = nullptr;

    // These are only seen by VMA, which loads its own function pointers.
    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
    PFN_vkCreateBuffer vmaCreateBuffer = nullptr;
    PFN_vkMapMemory vmaMapMemory = nullptr;
    bool failAllocations = false;
    bool failMaps = false;
    int failures = 0;

    PFN_vkUpdateDescriptorSets updateDescriptorSets = nullptr;
    PFN_vkCmdBindDescriptorSets cmdBindDescriptorSets = nullptr;
    PFN_vkCreateDescriptorSetLayout createDescriptorSetLayout = nullptr;
    PFN_vkCreateDescriptorPool createDescriptorPool = nullptr;
    PFN_vkCmdPushConstants cmdPushConstants = nullptr;
    PFN_vkCmdCopyBufferToImage cmdCopyBufferToImage = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;

    // The sets bound since the last time the GPU was idle.
    std::set<VkDescriptorSet> boundSets;
    int invalidDescriptorUpdates = 0;
    // Bit i is set if binding i of any set was copied.
    uint64_t copiedBindings = 0;
    int viewsWithoutFormat = 0;
    int createdSetLayouts = 0;
    int createdDescriptorPools = 0;
    int pushConstants = 0;
    std::vector<std::pair<VkBuffer, VkDeviceSize>> lumaCopies;
} gHooks;

// This is easier to make fail than vkAllocateMemory, because VMA may have enough free memory left.
VKAPI_ATTR VkResult VKAPI_CALL hookedVmaCreateBuffer(VkDevice device,
        VkBufferCreateInfo const* info, VkAllocationCallbacks const* allocator,
        VkBuffer* buffer) {
    if (gHooks.failAllocations) {
        gHooks.failures++;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return gHooks.vmaCreateBuffer(device, info, allocator, buffer);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedVmaMapMemory(VkDevice device, VkDeviceMemory memory,
        VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** data) {
    if (gHooks.failMaps) {
        gHooks.failures++;
        return VK_ERROR_MEMORY_MAP_FAILED;
    }
    return gHooks.vmaMapMemory(device, memory, offset, size, flags, data);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL hookedGetDeviceProcAddr(VkDevice device,
        char const* name) {
    PFN_vkVoidFunction const function = gHooks.getDeviceProcAddr(device, name);
    if (!std::strcmp(name, "vkCreateBuffer")) {
        gHooks.vmaCreateBuffer = PFN_vkCreateBuffer(function);
        return PFN_vkVoidFunction(hookedVmaCreateBuffer);
    }
    if (!std::strcmp(name, "vkMapMemory")) {
        gHooks.vmaMapMemory = PFN_vkMapMemory(function);
        return PFN_vkVoidFunction(hookedVmaMapMemory);
    }
    return function;
}

VkDevice FakeExternalImagePlatform::createVkDevice(VkDeviceCreateInfo const& info) noexcept {
    gHooks = {};
    gHooks.platform = this;
    gHooks.getDeviceProcAddr =
            std::exchange(bluevk::vkGetDeviceProcAddr, hookedGetDeviceProcAddr);
    return VulkanPlatform::createVkDevice(info);
}

VKAPI_ATTR void VKAPI_CALL hookedUpdateDescriptorSets(VkDevice device, uint32_t writeCount,
        VkWriteDescriptorSet const* writes, uint32_t copyCount, VkCopyDescriptorSet const* copies) {
    for (uint32_t i = 0; i < writeCount; ++i) {
        gHooks.invalidDescriptorUpdates += int(gHooks.boundSets.count(writes[i].dstSet));
    }
    for (uint32_t i = 0; i < copyCount; ++i) {
        gHooks.invalidDescriptorUpdates += int(gHooks.boundSets.count(copies[i].dstSet));
        gHooks.copiedBindings |= uint64_t(1) << copies[i].dstBinding;
    }
    gHooks.updateDescriptorSets(device, writeCount, writes, copyCount, copies);
}

VKAPI_ATTR void VKAPI_CALL hookedCmdBindDescriptorSets(VkCommandBuffer commands,
        VkPipelineBindPoint bindPoint, VkPipelineLayout layout, uint32_t firstSet,
        uint32_t setCount, VkDescriptorSet const* sets, uint32_t offsetCount,
        uint32_t const* offsets) {
    gHooks.boundSets.insert(sets, sets + setCount);
    gHooks.cmdBindDescriptorSets(commands, bindPoint, layout, firstSet, setCount, sets, offsetCount,
            offsets);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateDescriptorSetLayout(VkDevice device,
        VkDescriptorSetLayoutCreateInfo const* info, VkAllocationCallbacks const* allocator,
        VkDescriptorSetLayout* layout) {
    gHooks.createdSetLayouts++;
    return gHooks.createDescriptorSetLayout(device, info, allocator, layout);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateDescriptorPool(VkDevice device,
        VkDescriptorPoolCreateInfo const* info, VkAllocationCallbacks const* allocator,
        VkDescriptorPool* pool) {
    gHooks.createdDescriptorPools++;
    return gHooks.createDescriptorPool(device, info, allocator, pool);
}

VKAPI_ATTR void VKAPI_CALL hookedCmdPushConstants(VkCommandBuffer commands, VkPipelineLayout layout,
        VkShaderStageFlags stages, uint32_t offset, uint32_t size, void const* values) {
    gHooks.pushConstants++;
    gHooks.cmdPushConstants(commands, layout, stages, offset, size, values);
}

VKAPI_ATTR void VKAPI_CALL hookedCmdCopyBufferToImage(VkCommandBuffer commands, VkBuffer buffer,
        VkImage image, VkImageLayout layout, uint32_t regionCount,
        VkBufferImageCopy const* regions) {
    if (regions[0].imageSubresource.aspectMask == VK_IMAGE_ASPECT_PLANE_0_BIT) {
        gHooks.lumaCopies.emplace_back(buffer, regions[0].bufferOffset);
    }
    gHooks.cmdCopyBufferToImage(commands, buffer, image, layout, regionCount, regions);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateImageView(VkDevice device,
        VkImageViewCreateInfo const* info, VkAllocationCallbacks const* allocator,
        VkImageView* view) {
    gHooks.viewsWithoutFormat += int(info->format == VK_FORMAT_UNDEFINED);
    return gHooks.createImageView(device, info, allocator, view);
}

VKAPI_ATTR void VKAPI_CALL hookedDestroyImage(VkDevice device, VkImage image,
        VkAllocationCallbacks const* allocator) {
    gHooks.platform->images.erase(image);
    gHooks.destroyImage(device, image, allocator);
}

class VulkanExternalImageBindingsTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (BackendTest::sBackend != Backend::VULKAN) {
            GTEST_SKIP() << "This test requires the Vulkan backend.";
        }
        mDriver = static_cast<VulkanDriver*>(
                mPlatform.createDriver(nullptr, Platform::DriverConfig{}));
        ASSERT_NE(mDriver, nullptr);
        mApi = std::make_unique<CommandStream>(*mDriver, mQueue.getCircularBuffer());
        installHooks();
        if (!mPlatform.isNv12Supported()) {
            GTEST_SKIP() << "This test requires a device that can sample NV12 images.";
        }

        auto& api = *mApi;
        mCleanup = std::make_unique<Cleanup>(api);
        mSwapChain = mCleanup->add(api.createSwapChainHeadless(SIZE, SIZE, 0));
        api.makeCurrent(mSwapChain, mSwapChain);
        mTriangle = std::make_unique<TrianglePrimitive>(api);

        mParamsLayout = mCleanup->add(createLayout(DescriptorType::UNIFORM_BUFFER));
        mTextureLayout = mCleanup->add(createLayout(DescriptorType::SAMPLER_EXTERNAL));
        mPipeline = createPipeline(FRAGMENT_SHADER, {});
        mWhite = createParams({ 1.0f, 1.0f, 1.0f, 1.0f });
    }

    void TearDown() override {
        if (!mDriver) {
            return;
        }
        mTriangle.reset();
        mCleanup.reset();
        flushAndWait();
        EXPECT_EQ(gHooks.invalidDescriptorUpdates, 0);
        // This is only allowed for images with an external format, which don't exist on desktop.
        EXPECT_EQ(gHooks.viewsWithoutFormat, 0);
        EXPECT_EQ(Peer::externalSamplerSetCount(*mDriver), 0u);
        EXPECT_EQ(Peer::externalBindingCount(*mDriver), 0u);
        EXPECT_EQ(Peer::streamedBindingCount(*mDriver), 0u);
        EXPECT_EQ(Peer::cachedStreamTextureCount(*mDriver), 0u);
        Driver* const driver = mDriver;
        driver->terminate();
        EXPECT_TRUE(mPlatform.images.empty());
        uninstallHooks();
        mApi.reset();
        delete driver;
    }

    void flushAndWait() {
        mApi->finish();
        mQueue.flush();
        for (auto& item: mQueue.waitForCommands()) {
            if (item.begin) {
                mApi->execute(item.begin);
                mQueue.releaseBuffer(item);
            }
        }
        mDriver->purge();
        gHooks.boundSets.clear();
    }

    // Runs code in order with the other commands.
    void queue(std::function<void(VulkanDriver&)> f) {
        mApi->queueCommand([this, f = std::move(f)]() { f(*mDriver); });
    }

    DescriptorSetLayoutHandle createLayout(DescriptorType type) {
        utils::FixedCapacityVector<DescriptorSetLayoutDescriptor> descriptors(1);
        descriptors[0] = { type, ShaderStageFlags::FRAGMENT, 0 };
        return mApi->createDescriptorSetLayout(
                DescriptorSetLayout{ .descriptors = std::move(descriptors) });
    }

    PipelineState createPipeline(std::string const& fragmentShader,
            ShaderGenerator::PushConstants pushConstants) {
        SamplerInterfaceBlock::SamplerInfo const samplerInfo{ "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false };
        auto constexpr STAGES = ShaderStageFlags::FRAGMENT;
        filamat::DescriptorSets sets;
        sets[0] = filamat::DescriptorSetInfo(1);
        sets[0][0] = { "Params", { DescriptorType::UNIFORM_BUFFER, STAGES, 0 }, {} };
        sets[1] = filamat::DescriptorSetInfo(1);
        sets[1][0] = { "test_tex", { DescriptorType::SAMPLER_2D_FLOAT, STAGES, 0 }, samplerInfo };
        ShaderGenerator generator(FULLSCREEN_VERTEX_SHADER, fragmentShader, BackendTest::sBackend,
                BackendTest::sIsMobilePlatform, std::move(sets));
        Program program = generator.getProgramWithPushConstants(*mApi,
                {{ {}, std::move(pushConstants), {} }});
        program.descriptorBindings(0, { { "Params", DescriptorType::UNIFORM_BUFFER, 0 } });
        program.descriptorBindings(1, { { "test_tex", DescriptorType::SAMPLER_EXTERNAL, 0 } });

        PipelineState state = {};
        state.program = mCleanup->add(mApi->createProgram(std::move(program)));
        state.pipelineLayout.setLayout[0] = mParamsLayout;
        state.pipelineLayout.setLayout[1] = mTextureLayout;
        state.primitiveType = PrimitiveType::TRIANGLES;
        state.vertexBufferInfo = mTriangle->getVertexBufferInfo();
        state.rasterState.colorWrite = true;
        state.rasterState.depthWrite = false;
        state.rasterState.depthFunc = RasterState::DepthFunc::A;
        state.rasterState.culling = CullingMode::NONE;
        return state;
    }

    DescriptorSetHandle createParams(float4 color) {
        auto buffer = mCleanup->add(mApi->createBufferObject(sizeof(float4),
                BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
        auto* data = static_cast<float4*>(std::malloc(sizeof(float4)));
        *data = color;
        mApi->updateBufferObject(buffer, BufferDescriptor(data, sizeof(float4),
                [](void* p, size_t, void*) { std::free(p); }), 0);
        auto set = mCleanup->add(mApi->createDescriptorSet(mParamsLayout));
        mApi->updateDescriptorSetBuffer(set, 0, buffer, 0, sizeof(float4));
        return set;
    }

    void setTexture(DescriptorSetHandle set, TextureHandle texture) {
        mApi->updateDescriptorSetTexture(set, 0, texture, {
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
        });
    }

    DescriptorSetHandle createTextureSet(TextureHandle texture) {
        auto set = mCleanup->add(mApi->createDescriptorSet(mTextureLayout));
        setTexture(set, texture);
        return set;
    }

    TextureHandle createExternalTexture(Platform::ExternalImageHandle image) {
        return mCleanup->add(mApi->createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
                TextureFormat::RGBA8, YUV_SIZE, YUV_SIZE, TextureUsage::SAMPLEABLE, image));
    }

    TextureHandle createRegularTexture(ubyte4 color) {
        auto texture = mCleanup->add(mApi->createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, 1, 1, 1,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
        auto* data = static_cast<ubyte4*>(std::malloc(sizeof(ubyte4)));
        *data = color;
        mApi->update3DImage(texture, 0, 0, 0, 0, 1, 1, 1,
                PixelBufferDescriptor(data, sizeof(ubyte4), PixelDataFormat::RGBA,
                        PixelDataType::UBYTE, [](void* p, size_t, void*) { std::free(p); }));
        return texture;
    }

    // Returns a texture that is associated with `stream`.
    TextureHandle createStreamTexture(StreamHandle stream) {
        auto texture = mCleanup->add(mApi->createTexture(SamplerType::SAMPLER_EXTERNAL, 1,
                TextureFormat::RGBA8, 1, 1, 1, 1, TextureUsage::SAMPLEABLE));
        mApi->setExternalStream(texture, stream);
        return texture;
    }

    void acquire(StreamHandle stream, Platform::ExternalImageHandle image) {
        queue([stream, image](VulkanDriver& driver) {
            Peer::acquireStreamedImage(driver, stream, image);
        });
    }

    struct Target {
        RenderTargetHandle rt;
        std::vector<uint8_t> pixels = std::vector<uint8_t>(SIZE * SIZE * 4);
    };

    std::unique_ptr<Target> createTarget() {
        auto color = mCleanup->add(mApi->createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, SIZE, SIZE, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC));
        auto target = std::make_unique<Target>();
        target->rt = mCleanup->add(mApi->createRenderTarget(TargetBufferFlags::COLOR0, SIZE, SIZE,
                1, 1, { { color } }, {}, {}));
        return target;
    }

    void beginPass(Target const& target) {
        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR0;
        params.flags.discardStart = TargetBufferFlags::COLOR0;
        params.viewport = { 0, 0, SIZE, SIZE };
        mApi->beginRenderPass(target.rt, params);
        mApi->bindRenderPrimitive(mTriangle->getRenderPrimitive());
    }

    void renderPass(Target const& target, DescriptorSetHandle set) {
        beginPass(target);
        mApi->bindDescriptorSet(mWhite, 0, {});
        mApi->bindDescriptorSet(set, 1, {});
        mApi->bindPipeline(mPipeline);
        mApi->draw2(0, 3, 1);
        mApi->endRenderPass();
    }

    void readBack(Target& target) {
        mApi->readPixels(target.rt, 0, 0, SIZE, SIZE,
                PixelBufferDescriptor(target.pixels.data(), target.pixels.size(),
                        PixelDataFormat::RGBA, PixelDataType::UBYTE));
    }

    static void expectColor(Target const& target, int3 expected) {
        uint8_t const* p = target.pixels.data() + (SIZE / 2 * SIZE + SIZE / 2) * 4;
        EXPECT_NEAR(p[0], expected.r, 2);
        EXPECT_NEAR(p[1], expected.g, 2);
        EXPECT_NEAR(p[2], expected.b, 2);
    }

    // The color that FakeExternalImagePlatform images with an identity conversion have.
    static int3 toColor(ubyte3 yuv) { return { yuv[2], yuv[0], yuv[1] }; }

    FakeExternalImagePlatform mPlatform;
    VulkanDriver* mDriver = nullptr;
    CommandBufferQueue mQueue{ MIN_CMD_BUFFER_SIZE, CMD_BUFFER_SIZE, /*paused=*/false };
    std::unique_ptr<CommandStream> mApi;
    std::unique_ptr<Cleanup> mCleanup;
    std::unique_ptr<TrianglePrimitive> mTriangle;
    SwapChainHandle mSwapChain;
    DescriptorSetLayoutHandle mParamsLayout;
    DescriptorSetLayoutHandle mTextureLayout;
    DescriptorSetHandle mWhite;
    PipelineState mPipeline;

private:
    void installHooks() {
        gHooks.updateDescriptorSets =
                std::exchange(bluevk::vkUpdateDescriptorSets, hookedUpdateDescriptorSets);
        gHooks.cmdBindDescriptorSets =
                std::exchange(bluevk::vkCmdBindDescriptorSets, hookedCmdBindDescriptorSets);
        gHooks.createDescriptorSetLayout =
                std::exchange(bluevk::vkCreateDescriptorSetLayout, hookedCreateDescriptorSetLayout);
        gHooks.createDescriptorPool =
                std::exchange(bluevk::vkCreateDescriptorPool, hookedCreateDescriptorPool);
        gHooks.cmdPushConstants =
                std::exchange(bluevk::vkCmdPushConstants, hookedCmdPushConstants);
        gHooks.cmdCopyBufferToImage =
                std::exchange(bluevk::vkCmdCopyBufferToImage, hookedCmdCopyBufferToImage);
        gHooks.createImageView = std::exchange(bluevk::vkCreateImageView, hookedCreateImageView);
        gHooks.destroyImage = std::exchange(bluevk::vkDestroyImage, hookedDestroyImage);
    }

    void uninstallHooks() {
        bluevk::vkGetDeviceProcAddr = gHooks.getDeviceProcAddr;
        bluevk::vkUpdateDescriptorSets = gHooks.updateDescriptorSets;
        bluevk::vkCmdBindDescriptorSets = gHooks.cmdBindDescriptorSets;
        bluevk::vkCreateDescriptorSetLayout = gHooks.createDescriptorSetLayout;
        bluevk::vkCreateDescriptorPool = gHooks.createDescriptorPool;
        bluevk::vkCmdPushConstants = gHooks.cmdPushConstants;
        bluevk::vkCmdCopyBufferToImage = gHooks.cmdCopyBufferToImage;
        bluevk::vkCreateImageView = gHooks.createImageView;
        bluevk::vkDestroyImage = gHooks.destroyImage;
    }
};

TEST_F(VulkanExternalImageBindingsTest, StreamedFramesWithSameSamplerKeepLayout) {
    auto& api = *mApi;
    ubyte3 const yuvA = { 200, 50, 100 };
    ubyte3 const yuvB = { 20, 150, 250 };
    auto const imageA = FakeExternalImagePlatform::createYuvImage(yuvA);
    auto const imageB = FakeExternalImagePlatform::createYuvImage(yuvB);

    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    auto const target1 = createTarget();
    auto const target2 = createTarget();
    auto const target3 = createTarget();

    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet vkSet1 = VK_NULL_HANDLE;
    VkDescriptorSet vkSet2 = VK_NULL_HANDLE;
    VkDescriptorSet vkSet3 = VK_NULL_HANDLE;

    acquire(stream, imageA);
    queue([set](VulkanDriver& driver) { EXPECT_TRUE(Peer::getSet(driver, set)->isLayoutDirty); });
    renderPass(*target1, set);
    queue([&, set](VulkanDriver& driver) {
        auto const s = Peer::getSet(driver, set);
        layout = s->boundLayout;
        vkSet1 = s->getVkSet();
        EXPECT_NE(layout, s->getLayout()->getVkLayout());
        gHooks.createdSetLayouts = 0;
    });

    // The set is bound in the command buffer that is being recorded, so the new image must go in
    // another VkDescriptorSet.
    acquire(stream, imageB);
    queue([set](VulkanDriver& driver) {
        auto const s = Peer::getSet(driver, set);
        EXPECT_FALSE(s->isLayoutDirty);
        EXPECT_TRUE(s->isExternalImageDirty);
    });
    renderPass(*target2, set);
    queue([&, set](VulkanDriver& driver) { vkSet2 = Peer::getSet(driver, set)->getVkSet(); });

    readBack(*target1);
    readBack(*target2);
    flushAndWait();
    EXPECT_NE(vkSet1, vkSet2);
    expectColor(*target1, toColor(yuvA));
    expectColor(*target2, toColor(yuvB));

    // The GPU is done with the set, so it can be updated in place.
    acquire(stream, imageA);
    renderPass(*target3, set);
    queue([&, set](VulkanDriver& driver) {
        auto const s = Peer::getSet(driver, set);
        vkSet3 = s->getVkSet();
        EXPECT_EQ(s->boundLayout, layout);
        EXPECT_FALSE(s->isExternalImageDirty);
    });
    readBack(*target3);
    flushAndWait();
    EXPECT_EQ(vkSet2, vkSet3);
    expectColor(*target3, toColor(yuvA));

    EXPECT_EQ(gHooks.createdSetLayouts, 0);
    EXPECT_EQ(mPlatform.createWithMetadataCalls, 2);

    api.destroyStream(stream);
}

// Nothing waits for the GPU between the frames, other than the command buffer pool, so this updates
// the set while some of the previous frames are still executing.
TEST_F(VulkanExternalImageBindingsTest, StreamedFramesInFlightUseDifferentSets) {
    auto& api = *mApi;
    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    std::vector<Platform::ExternalImageHandle> images;
    for (uint8_t i = 0; i < 3; ++i) {
        images.push_back(FakeExternalImagePlatform::createYuvImage({ uint8_t(50 * i), 0, 255 }));
    }

    constexpr int FRAME_COUNT = 50;
    std::vector<std::unique_ptr<Target>> targets;
    for (int i = 0; i < FRAME_COUNT; ++i) {
        targets.push_back(createTarget());
        acquire(stream, images[i % 3]);
        RenderFrame frame(api);
        renderPass(*targets[i], set);
    }
    // The hook doesn't know which of the previous frames have completed, and the sets that were
    // only used by those can be updated. So this only checks the result.
    queue([](VulkanDriver&) { gHooks.invalidDescriptorUpdates = 0; });
    for (auto& target: targets) {
        readBack(*target);
    }
    flushAndWait();

    for (int i = 0; i < FRAME_COUNT; ++i) {
        expectColor(*targets[i], toColor({ uint8_t(50 * (i % 3)), 0, 255 }));
    }
    // One pool for each of the two layouts, plus one in case all the sets of the first are in use.
    EXPECT_LE(gHooks.createdDescriptorPools, 3);
    api.destroyStream(stream);
}

TEST_F(VulkanExternalImageBindingsTest, StreamedFrameWithDifferentSamplerUpdatesLayout) {
    auto& api = *mApi;
    ubyte3 const yuvA = { 200, 50, 100 };
    // No chroma, hence this is gray.
    ubyte3 const yuvB = { 77, 128, 128 };
    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    auto const target1 = createTarget();
    auto const target2 = createTarget();

    acquire(stream, FakeExternalImagePlatform::createYuvImage(yuvA));
    renderPass(*target1, set);
    acquire(stream, FakeExternalImagePlatform::createYuvImage(yuvB,
            VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709));
    queue([set](VulkanDriver& driver) { EXPECT_TRUE(Peer::getSet(driver, set)->isLayoutDirty); });
    renderPass(*target2, set);
    readBack(*target1);
    readBack(*target2);
    flushAndWait();

    expectColor(*target1, toColor(yuvA));
    expectColor(*target2, { 77, 77, 77 });
    api.destroyStream(stream);
}

TEST_F(VulkanExternalImageBindingsTest, DrawsReuseSetsAndLayoutsOfPreviousDraws) {
    auto& api = *mApi;
    ubyte3 const yuvA = { 200, 50, 100 };
    ubyte3 const yuvB = { 20, 150, 250 };
    ubyte3 const yuvC = { 77, 128, 128 };
    auto const setA = createTextureSet(
            createExternalTexture(FakeExternalImagePlatform::createYuvImage(yuvA)));
    auto const setB = createTextureSet(
            createExternalTexture(FakeExternalImagePlatform::createYuvImage(yuvB)));
    auto const setC = createTextureSet(createExternalTexture(
            FakeExternalImagePlatform::createYuvImage(yuvC,
                    VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709)));
    auto const half = createParams({ 0.5f, 0.5f, 0.5f, 1.0f });
    auto const target = createTarget();
    auto const targetB = createTarget();

    VkPipelineLayout layoutA = VK_NULL_HANDLE;
    auto const expectPending = [this](bool pending) {
        queue([pending](VulkanDriver& driver) {
            EXPECT_EQ(Peer::isBindInDrawPending(driver), pending);
        });
    };

    // Set 0 is only bound once per pass.
    beginPass(*targetB);
    api.bindDescriptorSet(half, 0, {});
    api.bindDescriptorSet(setA, 1, {});
    api.bindPipeline(mPipeline);
    expectPending(true);
    api.draw2(0, 3, 1);
    expectPending(false);
    queue([&](VulkanDriver& driver) { layoutA = Peer::getPipelineLayout(driver); });

    // B uses the same sampler as A.
    api.bindDescriptorSet(setB, 1, {});
    expectPending(false);
    api.draw2(0, 3, 1);
    queue([&](VulkanDriver& driver) { EXPECT_EQ(Peer::getPipelineLayout(driver), layoutA); });

    // Both sets are still bound, so the pipeline must be created with their layouts.
    api.bindPipeline(mPipeline);
    api.draw2(0, 3, 1);
    queue([&](VulkanDriver& driver) { EXPECT_EQ(Peer::getPipelineLayout(driver), layoutA); });
    api.endRenderPass();

    beginPass(*target);
    api.bindDescriptorSet(half, 0, {});
    api.bindDescriptorSet(setB, 1, {});
    api.bindPipeline(mPipeline);
    api.draw2(0, 3, 1);

    // C doesn't.
    api.bindDescriptorSet(setC, 1, {});
    expectPending(true);
    api.draw2(0, 3, 1);
    queue([&](VulkanDriver& driver) { EXPECT_NE(Peer::getPipelineLayout(driver), layoutA); });
    api.endRenderPass();

    readBack(*target);
    readBack(*targetB);
    flushAndWait();
    expectColor(*targetB, toColor(yuvB) / 2);
    expectColor(*target, { 38, 38, 38 });
}

TEST_F(VulkanExternalImageBindingsTest, PushConstantsCanBeSetBeforePipelineLayoutIsKnown) {
    auto& api = *mApi;
    ubyte3 const yuv = { 200, 50, 100 };
    auto const set = createTextureSet(
            createExternalTexture(FakeExternalImagePlatform::createYuvImage(yuv)));
    ShaderGenerator::PushConstants constants(1);
    constants[0] = { "constants.scale", ConstantType::FLOAT };
    PipelineState const pipeline =
            createPipeline(PUSH_CONSTANT_FRAGMENT_SHADER, std::move(constants));
    auto const target = createTarget();

    // Nothing is drawn with this one, so its push constant must never be written.
    beginPass(*target);
    api.bindDescriptorSet(mWhite, 0, {});
    api.bindDescriptorSet(set, 1, {});
    api.bindPipeline(pipeline);
    api.setPushConstant(ShaderStage::FRAGMENT, 0, 1.0f);
    api.endRenderPass();
    flushAndWait();
    EXPECT_EQ(gHooks.pushConstants, 0);

    beginPass(*target);
    api.bindDescriptorSet(mWhite, 0, {});
    api.bindDescriptorSet(set, 1, {});
    api.bindPipeline(pipeline);
    api.setPushConstant(ShaderStage::FRAGMENT, 0, 0.5f);
    api.draw2(0, 3, 1);
    api.endRenderPass();
    readBack(*target);
    flushAndWait();
    EXPECT_EQ(gHooks.pushConstants, 1);
    expectColor(*target, toColor(yuv) / 2);
}

TEST_F(VulkanExternalImageBindingsTest, ExternalSamplerCountsFollowBindings) {
    auto& api = *mApi;
    auto const texture = createExternalTexture(
            FakeExternalImagePlatform::createYuvImage({ 200, 50, 100 }));
    auto const regular = createRegularTexture({ 10, 60, 110, 255 });
    auto const stream = api.createStreamAcquired();
    auto const streamTexture = createStreamTexture(stream);
    auto const expectCounts = [&](uint32_t sets, size_t external, size_t streamed) {
        flushAndWait();
        EXPECT_EQ(Peer::externalSamplerSetCount(*mDriver), sets);
        EXPECT_EQ(Peer::externalBindingCount(*mDriver), external);
        EXPECT_EQ(Peer::streamedBindingCount(*mDriver), streamed);
        EXPECT_EQ(Peer::hasExternalSamplers(*mDriver), sets > 0 && external + streamed > 0);
    };

    auto const setA = api.createDescriptorSet(mTextureLayout);
    auto const setB = api.createDescriptorSet(mTextureLayout);
    expectCounts(2, 0, 0);

    // Setting the same binding again must not be counted twice.
    setTexture(setA, texture);
    setTexture(setA, texture);
    expectCounts(2, 1, 0);

    setTexture(setB, streamTexture);
    setTexture(setB, streamTexture);
    expectCounts(2, 1, 1);

    // The stream must not replace a texture that was set after it.
    setTexture(setB, texture);
    expectCounts(2, 2, 0);

    setTexture(setA, regular);
    setTexture(setB, regular);
    expectCounts(2, 0, 0);

    setTexture(setA, streamTexture);
    setTexture(setB, texture);
    expectCounts(2, 1, 1);
    auto const setC = api.createDescriptorSet(mTextureLayout);
    setTexture(setC, streamTexture);
    expectCounts(3, 1, 2);
    api.destroyDescriptorSet(setC);
    expectCounts(2, 1, 1);
    api.destroyDescriptorSet(setB);
    expectCounts(1, 0, 1);
    api.destroyStream(stream);
    expectCounts(1, 0, 0);
    setTexture(setA, texture);
    expectCounts(1, 1, 0);
    api.destroyDescriptorSet(setA);
    expectCounts(0, 0, 0);
}

TEST_F(VulkanExternalImageBindingsTest, RegularTextureReplacesExternalImage) {
    ubyte3 const yuv = { 200, 50, 100 };
    auto const set = createTextureSet(
            createExternalTexture(FakeExternalImagePlatform::createYuvImage(yuv)));
    auto const target1 = createTarget();
    auto const target2 = createTarget();
    renderPass(*target1, set);

    setTexture(set, createRegularTexture({ 10, 60, 110, 255 }));
    queue([set](VulkanDriver& driver) {
        auto const s = Peer::getSet(driver, set);
        EXPECT_EQ(s->boundLayout, s->getLayout()->getVkLayout());
    });
    renderPass(*target2, set);
    readBack(*target1);
    readBack(*target2);
    flushAndWait();
    // The only descriptor has always been replaced.
    EXPECT_EQ(gHooks.copiedBindings, 0u);
    expectColor(*target1, toColor(yuv));
    expectColor(*target2, { 10, 60, 110 });
}

TEST_F(VulkanExternalImageBindingsTest, ReplacingExternalImagePreservesOtherBindings) {
    auto& api = *mApi;
    utils::FixedCapacityVector<DescriptorSetLayoutDescriptor> descriptors(3);
    descriptors[0] = { DescriptorType::SAMPLER_EXTERNAL, ShaderStageFlags::FRAGMENT, 0 };
    descriptors[1] = { DescriptorType::UNIFORM_BUFFER, ShaderStageFlags::VERTEX, 1 };
    descriptors[2] = { DescriptorType::SAMPLER_2D_FLOAT, ShaderStageFlags::FRAGMENT, 2 };
    auto const layout = mCleanup->add(api.createDescriptorSetLayout(
            DescriptorSetLayout{ .descriptors = std::move(descriptors) }));
    auto const set = mCleanup->add(api.createDescriptorSet(layout));
    auto const buffer = mCleanup->add(api.createBufferObject(sizeof(float4),
            BufferObjectBinding::UNIFORM, BufferUsage::STATIC));
    auto const external = createExternalTexture(
            FakeExternalImagePlatform::createYuvImage({ 200, 50, 100 }));
    auto const regular = createRegularTexture({ 10, 60, 110, 255 });
    auto const setBinding = [&](descriptor_binding_t binding, TextureHandle texture) {
        api.updateDescriptorSetTexture(set, binding, texture, {});
    };
    auto const expectCopied = [&](uint64_t bindings) {
        flushAndWait();
        EXPECT_EQ(std::exchange(gHooks.copiedBindings, 0), bindings);
    };

    api.updateDescriptorSetBuffer(set, 1, buffer, 0, sizeof(float4));
    setBinding(2, regular);
    setBinding(0, external);
    api.bindDescriptorSet(set, 0, {});
    expectCopied(0b110);

    setBinding(0, regular);
    expectCopied(0b110);

    // Bindings that are not samplers, or that don't exist, are ignored.
    for (descriptor_binding_t const binding: { 1, 5, 63 }) {
        setBinding(binding, external);
        flushAndWait();
        EXPECT_EQ(Peer::externalBindingCount(*mDriver), 0u);
        setBinding(binding, regular);
        api.bindDescriptorSet(set, 0, {});
        expectCopied(0);
    }
}

// No external image exists when the pipeline is bound, so its layout is created without any.
TEST_F(VulkanExternalImageBindingsTest, ExternalImageCanBeBoundAfterPipeline) {
    auto& api = *mApi;
    ubyte3 const yuv = { 200, 50, 100 };
    auto const texture = createExternalTexture(FakeExternalImagePlatform::createYuvImage(yuv));
    // Uploads must be done before the render pass.
    api.destroyDescriptorSet([&] {
        auto const set = api.createDescriptorSet(mTextureLayout);
        setTexture(set, texture);
        return set;
    }());
    auto const set = mCleanup->add(api.createDescriptorSet(mTextureLayout));
    auto const target = createTarget();

    VkPipelineLayout baseLayout = VK_NULL_HANDLE;
    beginPass(*target);
    api.bindDescriptorSet(mWhite, 0, {});
    api.bindPipeline(mPipeline);
    queue([&](VulkanDriver& driver) {
        EXPECT_FALSE(Peer::isBindInDrawPending(driver));
        baseLayout = Peer::getPipelineLayout(driver);
        EXPECT_NE(baseLayout, VkPipelineLayout(VK_NULL_HANDLE));
    });
    setTexture(set, texture);
    api.bindDescriptorSet(set, 1, {});
    queue([](VulkanDriver& driver) { EXPECT_TRUE(Peer::isBindInDrawPending(driver)); });
    api.draw2(0, 3, 1);
    queue([&](VulkanDriver& driver) { EXPECT_NE(Peer::getPipelineLayout(driver), baseLayout); });
    api.endRenderPass();
    readBack(*target);
    flushAndWait();
    expectColor(*target, toColor(yuv));
}

// This is the order in which the renderer does it: streams are updated before the materials.
TEST_F(VulkanExternalImageBindingsTest, StreamCanAcquireImageBeforeSetIsCreated) {
    auto& api = *mApi;
    ubyte3 const yuvA = { 200, 50, 100 };
    ubyte3 const yuvB = { 20, 150, 250 };
    auto const stream = api.createStreamAcquired();
    auto const texture = createStreamTexture(stream);
    auto const target1 = createTarget();
    auto const target2 = createTarget();

    acquire(stream, FakeExternalImagePlatform::createYuvImage({ 1, 2, 3 }));
    acquire(stream, FakeExternalImagePlatform::createYuvImage(yuvA));
    auto const set = createTextureSet(texture);
    renderPass(*target1, set);

    acquire(stream, FakeExternalImagePlatform::createYuvImage(yuvB));
    renderPass(*target2, set);

    readBack(*target1);
    readBack(*target2);
    flushAndWait();
    expectColor(*target1, toColor(yuvA));
    expectColor(*target2, toColor(yuvB));

    // The set keeps the last image, but the stream can't provide it to other sets anymore.
    api.destroyStream(stream);
    flushAndWait();
    EXPECT_EQ(Peer::externalBindingCount(*mDriver), 1u);
    EXPECT_EQ(Peer::streamedBindingCount(*mDriver), 0u);
    createTextureSet(texture);
    flushAndWait();
    EXPECT_EQ(Peer::externalBindingCount(*mDriver), 1u);
    EXPECT_EQ(Peer::streamedBindingCount(*mDriver), 0u);
}

TEST_F(VulkanExternalImageBindingsTest, RetiredSetsAreReclaimedByUpdatesInPlace) {
    auto& api = *mApi;
    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    auto const target = createTarget();
    auto const expectVkSets = [this, set](size_t count) {
        queue([set, count](VulkanDriver& driver) {
            EXPECT_EQ(Peer::vkSetCount(*Peer::getSet(driver, set).get()), count);
        });
    };

    // All of these are in the same command buffer. The last one is the current one.
    constexpr int COUNT = 12;
    for (int i = 0; i < COUNT; ++i) {
        acquire(stream, FakeExternalImagePlatform::createYuvImage({ uint8_t(i), 0, 0 }));
        renderPass(*target, set);
    }
    expectVkSets(COUNT);
    { RenderFrame frame(api); }
    flushAndWait();

    acquire(stream, FakeExternalImagePlatform::createYuvImage({ 200, 50, 100 }));
    renderPass(*target, set);
    expectVkSets(1);
    readBack(*target);
    flushAndWait();
    expectColor(*target, toColor({ 200, 50, 100 }));
    api.destroyStream(stream);
}

TEST_F(VulkanExternalImageBindingsTest, MetadataIsExtractedOncePerImport) {
    auto& api = *mApi;
    EXPECT_TRUE(mPlatform.areCachedPropertiesValid());

    createExternalTexture(FakeExternalImagePlatform::createYuvImage({ 1, 2, 3 }));
    flushAndWait();
    EXPECT_EQ(mPlatform.extractCalls, 1);
    EXPECT_EQ(mPlatform.createWithMetadataCalls, 1);
    EXPECT_EQ(mPlatform.createCalls, 0);

    auto const stream = api.createStreamAcquired();
    auto const image = FakeExternalImagePlatform::createRgbaImage();
    acquire(stream, image);
    acquire(stream, image);
    flushAndWait();
    EXPECT_EQ(mPlatform.extractCalls, 2);
    EXPECT_EQ(mPlatform.createWithMetadataCalls, 2);
    EXPECT_EQ(mPlatform.createCalls, 0);
    api.destroyStream(stream);
}

TEST_F(VulkanExternalImageBindingsTest, StreamedImageCacheIsBounded) {
    constexpr size_t MAX = VulkanStreamedImageManager::MAX_CACHED_TEXTURES_PER_STREAM;
    auto& api = *mApi;
    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    auto const target = createTarget();

    // Formats that don't need a conversion are cached as well.
    std::vector<Platform::ExternalImageHandle> images;
    for (size_t i = 0; i < 4 * MAX; ++i) {
        images.push_back(FakeExternalImagePlatform::createRgbaImage());
        acquire(stream, images.back());
        // This one is used all the time, so it must never be evicted.
        acquire(stream, images.front());
        acquire(stream, images.back());
        {
            RenderFrame frame(api);
            renderPass(*target, set);
        }
        flushAndWait();
        EXPECT_LE(Peer::cachedStreamTextureCount(*mDriver), MAX);
        // Besides the cached ones, there can only be the ones that were evicted since the last
        // time that the resources released by a frame were reclaimed.
        EXPECT_LE(mPlatform.images.size(), MAX + 2);
    }
    EXPECT_EQ(mPlatform.createWithMetadataCalls, int(images.size()));

    // The oldest one was evicted.
    acquire(stream, images[1]);
    flushAndWait();
    EXPECT_EQ(mPlatform.createWithMetadataCalls, int(images.size()) + 1);

    api.destroyStream(stream);
}

TEST_F(VulkanExternalImageBindingsTest, YuvUploadsUseDistinctStaging) {
    auto& api = *mApi;
    ubyte3 const yuvA = { 200, 50, 100 };
    ubyte3 const yuvB = { 20, 150, 250 };
    auto image = FakeExternalImagePlatform::createYuvImage(yuvA);
    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    auto const target1 = createTarget();
    auto const target2 = createTarget();

    // Complete the uploads of the setup, such that the staging memory is only used by the image.
    { RenderFrame frame(api); }
    flushAndWait();
    queue([](VulkanDriver& driver) { Peer::reclaimStages(driver); });

    // The contents of the same image change while its previous copy is still pending.
    acquire(stream, image);
    renderPass(*target1, set);
    auto* const fakeImage = static_cast<FakeExternalImage*>(image.get());
    queue([fakeImage, yuvB](VulkanDriver& driver) {
        fakeImage->yuv = yuvB;
        Peer::reclaimStages(driver);
    });
    acquire(stream, image);
    renderPass(*target2, set);
    readBack(*target1);
    readBack(*target2);
    flushAndWait();

    EXPECT_EQ(mPlatform.createWithMetadataCalls, 1);
    EXPECT_EQ(mPlatform.copyCalls, 2);
    ASSERT_EQ(gHooks.lumaCopies.size(), 2u);
    EXPECT_NE(gHooks.lumaCopies[0], gHooks.lumaCopies[1]);
    EXPECT_NE(gHooks.lumaCopies[1].second, 0u);
    expectColor(*target1, toColor(yuvA));
    expectColor(*target2, toColor(yuvB));
    api.destroyStream(stream);
}

TEST_F(VulkanExternalImageBindingsTest, StaticYuvImageIsUploadedOnce) {
    ubyte3 const yuv = { 200, 50, 100 };
    auto const texture = createExternalTexture(FakeExternalImagePlatform::createYuvImage(yuv));
    auto const setA = createTextureSet(texture);
    auto const setB = createTextureSet(texture);
    setTexture(setA, texture);
    flushAndWait();
    setTexture(setB, texture);

    auto const target = createTarget();
    renderPass(*target, setB);
    readBack(*target);
    flushAndWait();
    EXPECT_EQ(mPlatform.copyCalls, 1);
    expectColor(*target, toColor(yuv));
}

TEST_F(VulkanExternalImageBindingsTest, StagingAllocationFailureSkipsFrame) {
    auto& api = *mApi;
    ubyte3 const yuv = { 200, 50, 100 };
    auto const image = FakeExternalImagePlatform::createYuvImage(yuv);
    // Large enough to need its own staging buffer.
    static_cast<FakeExternalImage&>(const_cast<Platform::ExternalImage&>(*image)).size = 1024;
    auto const stream = api.createStreamAcquired();
    auto const set = createTextureSet(createStreamTexture(stream));
    auto const target = createTarget();
    flushAndWait();

    for (bool* const fail: { &gHooks.failAllocations, &gHooks.failMaps }) {
        gHooks.failures = 0;
        *fail = true;
        acquire(stream, image);
        flushAndWait();
        *fail = false;
        EXPECT_GT(gHooks.failures, 0);
        EXPECT_EQ(mPlatform.copyCalls, 0);
        EXPECT_EQ(Peer::externalBindingCount(*mDriver), 0u);
    }

    // The failures must not have left anything unusable in the pool.
    acquire(stream, image);
    renderPass(*target, set);
    readBack(*target);
    flushAndWait();
    EXPECT_EQ(mPlatform.copyCalls, 1);
    expectColor(*target, toColor(yuv));

    // Requests that don't fit in 32 bits are rejected as well.
    EXPECT_FALSE(Peer::canAcquireStage(*mDriver, std::numeric_limits<size_t>::max()));
    if constexpr (sizeof(size_t) > 4) {
        EXPECT_FALSE(Peer::canAcquireStage(*mDriver, size_t(1) << 32));
    }
    api.destroyStream(stream);
}

// Once all the recycled sets of a layout have been handed out again, new ones must come from the
// remaining capacity of the pool.
TEST_F(VulkanExternalImageBindingsTest, DescriptorPoolCapacityIsUsedAfterRecycling) {
    auto& api = *mApi;
    api.destroyDescriptorSet(api.createDescriptorSet(mTextureLayout));
    // Destroyed sets are recycled at the end of the frame.
    { RenderFrame frame(api); }
    flushAndWait();
    gHooks.createdDescriptorPools = 0;
    for (int i = 0; i < 5; ++i) {
        mCleanup->add(api.createDescriptorSet(mTextureLayout));
    }
    flushAndWait();
    EXPECT_EQ(gHooks.createdDescriptorPools, 0);
}

} // anonymous namespace

} // namespace test
