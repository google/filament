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
#include "ShaderGenerator.h"
#include "SharedShaders.h"
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/CommandBufferAgeCounter.h"
#include "vulkan/utils/Conversion.h"
#include "vulkan/utils/Image.h"
#include "vulkan/utils/RefCountedHandleCache.h"
#include "vulkan/VulkanConstants.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanDescriptorSetLayoutCache.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanPipelineCache.h"
#include "vulkan/VulkanPipelineLayoutCache.h"
#include "vulkan/VulkanReadPixels.h"
#include "vulkan/VulkanSamplerCache.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/VulkanTexture.h"
#include "vulkan/VulkanYcbcrConversionCache.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/Condition.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Mutex.h>

#include <math/mat3.h>
#include <math/vec4.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct MetadataCacheTestPeer {
    static size_t ycbcrCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mYcbcrConversionCache.mCache.size();
    }

    static size_t ycbcrHandleCount(VulkanDriver const& driver) noexcept {
        return driver.mYcbcrConversionCache.mRefs.size();
    }

    static size_t externalSamplerCacheSize(VulkanDriver const& driver) noexcept {
        size_t count = 0;
        for (auto const& [params, sampler]: driver.mSamplerCache.mCache) {
            if (params.conversion != VK_NULL_HANDLE) {
                ++count;
            }
        }
        return count;
    }

    static size_t externalSamplerHandleCount(VulkanDriver const& driver) noexcept {
        return driver.mSamplerCache.mExternalRefs.size();
    }

    static size_t regularSamplerCacheSize(VulkanDriver const& driver) noexcept {
        size_t count = 0;
        for (auto const& [params, sampler]: driver.mSamplerCache.mCache) {
            if (params.conversion == VK_NULL_HANDLE) {
                ++count;
            }
        }
        return count;
    }

    static size_t descriptorSetLayoutCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mDescriptorSetLayoutCache.mVkLayouts.size();
    }

    static size_t descriptorSetLayoutHandleCount(VulkanDriver const& driver) noexcept {
        return driver.mDescriptorSetLayoutCache.mRefs.size();
    }

    static size_t pipelineLayoutCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mPipelineLayoutCache.mPipelineLayouts.size();
    }

    static size_t pipelineLayoutHandleCount(VulkanDriver const& driver) noexcept {
        return driver.mPipelineLayoutCache.mRefs.size();
    }

    static size_t pipelineCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mPipelineCache.mPipelines.size();
    }

    static size_t descriptorPoolCount(VulkanDriver const& driver) noexcept {
        return driver.mDescriptorSetCache.getDescriptorPoolCount();
    }

    static size_t descriptorPoolTotalCapacity(VulkanDriver const& driver) noexcept {
        return driver.mDescriptorSetCache.getDescriptorPoolTotalCapacity();
    }

    static size_t readPixelsFreeBufferCount(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mFreeBuffers.size();
    }

    static size_t readPixelsFreeCmdBufferCount(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mFreeCmdBuffers.size();
    }

    static size_t readPixelsFreeFenceCount(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mFreeFences.size();
    }

    static size_t readPixelsInFlightCount(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mInFlightRequests.size();
    }

    static VkBuffer readPixelsFirstFreeBuffer(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mFreeBuffers.empty()
                ? VK_NULL_HANDLE
                : driver.mReadPixels.mFreeBuffers.front().buffer.buffer;
    }

    static VkCommandBuffer readPixelsFirstFreeCmdBuffer(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mFreeCmdBuffers.empty()
                ? VK_NULL_HANDLE
                : fvkutils::fromHandleKey<VkCommandBuffer>(
                          driver.mReadPixels.mFreeCmdBuffers.front().handle);
    }

    static VkFence readPixelsFirstFreeFence(VulkanDriver const& driver) noexcept {
        return driver.mReadPixels.mFreeFences.empty()
                ? VK_NULL_HANDLE
                : fvkutils::fromHandleKey<VkFence>(driver.mReadPixels.mFreeFences.front().handle);
    }

    static size_t stagePoolFreeLargeStageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mFreeLargeStages.size();
    }

    static size_t stagePoolStageCount(VulkanDriver const& driver) noexcept {
        return driver.mStagePool.mStages.size();
    }

    static VulkanLayout getTextureLayout(VulkanDriver& driver, Handle<HwTexture> th,
            uint32_t layer, uint32_t level) noexcept {
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(&driver.mResourceManager, th);
        return tex->getLayout(layer, level);
    }

    static void setTextureLayout(VulkanDriver& driver, Handle<HwTexture> th, uint32_t layer,
            uint32_t level, VulkanLayout layout) noexcept {
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(&driver.mResourceManager, th);
        VkImageSubresourceRange const range = {
            .aspectMask = tex->getImageAspect(),
            .baseMipLevel = level,
            .levelCount = 1,
            .baseArrayLayer = layer,
            .layerCount = 1,
        };
        tex->setLayout(range, layout);
    }

    static bool isTextureYUVStaging(VulkanDriver& driver, Handle<HwTexture> th) noexcept {
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::cast(&driver.mResourceManager, th);
        return tex->isYUVStaging();
    }

    static VkDescriptorSetLayout getDescriptorSetBoundLayout(VulkanDriver& driver,
            Handle<HwDescriptorSet> dsh) noexcept {
        auto set = fvkmemory::resource_ptr<VulkanDescriptorSet>::cast(
                &driver.mResourceManager, dsh);
        return set->boundLayout;
    }

    static size_t getUnusedDescriptorSetCountForLayout(VulkanDriver const& driver,
            VkDescriptorSetLayout layout) noexcept {
        return driver.mDescriptorSetCache.getUnusedSetCountForLayout(layout);
    }

    // Forces VulkanPipelineCache to evict all cached pipelines immediately, simulating size-budget
    // eviction while an earlier command buffer is still in flight.
    static void expirePipelines(VulkanDriver& driver) noexcept {
        driver.mPipelineCache.mCurrentTime += FVK_MAX_PIPELINE_AGE + 2;
        driver.mPipelineCache.gc();
    }

    static uint64_t getCurrentCommandBufferAge(VulkanDriver& driver) noexcept {
        return driver.mCommands.get().age();
    }

    static VkDescriptorSetLayout createUnreferencedExternalLayoutAndMarkInFlight(
            VulkanDriver& driver, VkSamplerYcbcrModelConversion model,
            VkChromaLocation chromaLocation, uint64_t age) {
        VulkanYcbcrConversionCache::Params convParams = {
            .conversion = {
                .ycbcrModel = fvkutils::getYcbcrModelConversionFilament(model),
                .r = TextureSwizzle::CHANNEL_0,
                .g = TextureSwizzle::CHANNEL_1,
                .b = TextureSwizzle::CHANNEL_2,
                .a = TextureSwizzle::CHANNEL_3,
                .ycbcrRange = fvkutils::getYcbcrRangeFilament(VK_SAMPLER_YCBCR_RANGE_ITU_FULL),
                .xChromaOffset = fvkutils::getChromaLocationFilament(chromaLocation),
                .yChromaOffset = fvkutils::getChromaLocationFilament(chromaLocation),
                .chromaFilter = SamplerMagFilter::LINEAR,
            },
            .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            .externalFormat = 0,
        };
        VkSamplerYcbcrConversion const conv =
                driver.mYcbcrConversionCache.getConversion(convParams);
        if (conv == VK_NULL_HANDLE) {
            return VK_NULL_HANDLE;
        }
        SamplerParams sp = {};
        sp.filterMag = SamplerMagFilter::LINEAR;
        sp.filterMin = SamplerMinFilter::LINEAR;
        sp.wrapS = SamplerWrapMode::CLAMP_TO_EDGE;
        sp.wrapT = SamplerWrapMode::CLAMP_TO_EDGE;
        sp.wrapR = SamplerWrapMode::CLAMP_TO_EDGE;
        VkSampler const sampler = driver.mSamplerCache.getSampler({
            .sampler = sp,
            .conversion = conv,
        });
        VulkanDescriptorSetLayout::Bitmask mask = {};
        mask.sampler.set(0 + fvkutils::getFragmentStageShift<fvkutils::SamplerBitmask>());
        mask.externalSampler.set(0 + fvkutils::getFragmentStageShift<fvkutils::SamplerBitmask>());
        utils::FixedCapacityVector<std::pair<uint64_t, VkSampler>> imm(1);
        imm[0] = { 0, sampler };
        VkDescriptorSetLayout const dsl =
                driver.mDescriptorSetLayoutCache.getVkLayout(mask, std::move(imm));
        driver.mDescriptorSetLayoutCache.referencedBy(dsl, age);
        return dsl;
    }

    static VkSamplerYcbcrConversion getOrCreateYcbcrConversion(VulkanDriver& driver,
            VkSamplerYcbcrModelConversion model, VkSamplerYcbcrRange range,
            VkChromaLocation chromaLocation) {
        VulkanYcbcrConversionCache::Params params = {
            .conversion = {
                .ycbcrModel = fvkutils::getYcbcrModelConversionFilament(model),
                .r = TextureSwizzle::CHANNEL_0,
                .g = TextureSwizzle::CHANNEL_1,
                .b = TextureSwizzle::CHANNEL_2,
                .a = TextureSwizzle::CHANNEL_3,
                .ycbcrRange = fvkutils::getYcbcrRangeFilament(range),
                .xChromaOffset = fvkutils::getChromaLocationFilament(chromaLocation),
                .yChromaOffset = fvkutils::getChromaLocationFilament(chromaLocation),
                .chromaFilter = SamplerMagFilter::LINEAR,
            },
            .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            .externalFormat = 0,
        };
        return driver.mYcbcrConversionCache.getConversion(params);
    }

    static void acquireYcbcr(VulkanDriver& driver, VkSamplerYcbcrConversion conv) noexcept {
        driver.mYcbcrConversionCache.acquire(conv);
    }

    static void releaseYcbcr(VulkanDriver& driver, VkSamplerYcbcrConversion conv) noexcept {
        driver.mYcbcrConversionCache.release(conv);
    }

    static VkSampler getOrCreateExternalSampler(VulkanDriver& driver,
            VkSamplerYcbcrConversion conv, SamplerCompareFunc compareFunc) {
        SamplerParams sp = {};
        sp.filterMag = SamplerMagFilter::LINEAR;
        sp.filterMin = SamplerMinFilter::LINEAR;
        sp.wrapS = SamplerWrapMode::CLAMP_TO_EDGE;
        sp.wrapT = SamplerWrapMode::CLAMP_TO_EDGE;
        sp.wrapR = SamplerWrapMode::CLAMP_TO_EDGE;
        sp.compareFunc = compareFunc;
        return driver.mSamplerCache.getSampler({
            .sampler = sp,
            .conversion = conv,
        });
    }

    static void acquireSampler(VulkanDriver& driver, VkSampler sampler) noexcept {
        driver.mSamplerCache.acquire(sampler);
    }

    static void releaseSampler(VulkanDriver& driver, VkSampler sampler) noexcept {
        driver.mSamplerCache.release(sampler);
    }

    static VkPipelineLayout getOrCreatePipelineLayout(VulkanDriver& driver,
            VkDescriptorSetLayout dsl, Handle<HwProgram> ph) {
        auto program = fvkmemory::resource_ptr<VulkanProgram>::cast(&driver.mResourceManager, ph);
        VulkanPipelineLayoutCache::DescriptorSetLayoutArray layouts = {
            dsl, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE
        };
        return driver.mPipelineLayoutCache.getLayout(layouts, program);
    }

    static void acquirePipelineLayout(VulkanDriver& driver, VkPipelineLayout layout) noexcept {
        driver.mPipelineLayoutCache.acquire(layout);
    }

    static void releasePipelineLayout(VulkanDriver& driver, VkPipelineLayout layout) noexcept {
        driver.mPipelineLayoutCache.release(layout);
    }
};

namespace {

constexpr uint32_t kSize = 64;
constexpr size_t kMinCmdBufferSize = 1 * 1024 * 1024;
constexpr size_t kCmdBufferSize = 3 * kMinCmdBufferSize;

std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const kSampleExternalFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = texture(test_tex, vec2(0.5, 0.5));
}
)");

struct FakeYuvDesc {
    uint32_t width = 64;
    uint32_t height = 64;
    uint8_t yValue = 235;
    uint8_t uValue = 128;
    uint8_t vValue = 128;
    VkSamplerYcbcrModelConversion ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    VkSamplerYcbcrRange ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    VkChromaLocation xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
    VkChromaLocation yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
    bool isStagingRequired = false;
    bool omitStagingDimensions = false;
    bool failCopy = false;
};

struct FakeYuvExternalImage : public Platform::ExternalImage {
    explicit FakeYuvExternalImage(FakeYuvDesc const& d) : desc(d) {}
    mutable FakeYuvDesc desc;
};

// Minimal VulkanPlatform subclass that creates real device-local 2-plane NV12 VkImages
// (VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) on desktop for exercising YCbCr metadata caches and the
// VulkanStagePool-backed software-YUV staging path end to end.
class SyntheticYuvVulkanPlatform : public VulkanPlatform {
public:
    mutable std::atomic<int> copyCalls{ 0 };
    mutable std::atomic<bool> sawMisalignedDst{ false };

    bool supportsNv12Sampled() const {
        VkFormatProperties props = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(getPhysicalDevice(),
                VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, &props);
        VkFormatFeatureFlags const required =
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT;
        VkFormatFeatureFlags const chromaLocations =
                VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT |
                VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT;
        return (props.optimalTilingFeatures & required) == required &&
                (props.optimalTilingFeatures & chromaLocations) != 0;
    }

    VkChromaLocation supportedChromaLocation() const {
        VkFormatProperties props = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(getPhysicalDevice(),
                VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, &props);
        if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT) {
            return VK_CHROMA_LOCATION_MIDPOINT;
        }
        return VK_CHROMA_LOCATION_COSITED_EVEN;
    }

    ExternalImageHandle createExternalImageHandle(FakeYuvDesc const& desc) const {
        return ExternalImageHandle(new FakeYuvExternalImage(desc));
    }

    void registerPrewarmExternalFormat(ExternalYcbcrFormat const& format) noexcept {
        registerPipelineCachePrewarmExternalFormat(format);
    }

    ExternalImageMetadata extractExternalImageMetadata(
            ExternalImageHandleRef image) const override {
        auto const* fake = static_cast<FakeYuvExternalImage const*>(image.get());
        if (!fake) {
            return {};
        }
        auto const& d = fake->desc;
        return {
            .filamentFormat = TextureFormat::RGBA8,
            .filamentUsage = TextureUsage::SAMPLEABLE,
            .width = d.width,
            .height = d.height,
            .mipLevels = 1,
            .layers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            .externalFormat = 0,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .ycbcrConversionComponents = {
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
            },
            .ycbcrModel = d.ycbcrModel,
            .ycbcrRange = d.ycbcrRange,
            .xChromaOffset = supportedChromaLocation(),
            .yChromaOffset = supportedChromaLocation(),
            .isStagingRequired = d.isStagingRequired,
            .isChromaConversionRequired = true,
        };
    }

    ImageData createVkImageFromExternal(ExternalImageHandleRef image,
            uint32_t logicalWidth, uint32_t logicalHeight) const override {
        auto const* fake = static_cast<FakeYuvExternalImage const*>(image.get());
        if (!fake || !supportsNv12Sampled()) {
            return {};
        }
        auto const& d = fake->desc;

        uint32_t const effectiveW = (logicalWidth > 0 && logicalWidth <= d.width)
                ? logicalWidth
                : d.width;
        uint32_t const effectiveH = (logicalHeight > 0 && logicalHeight <= d.height)
                ? logicalHeight
                : d.height;
        auto const layout = fvkutils::computeYuv420StagingLayout(effectiveW, effectiveH,
                getPhysicalDeviceLimits().maxImageDimension2D);
        if (!layout.valid()) {
            return {};
        }

        VkDevice const device = getDevice();
        VkImageCreateInfo const imageInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM,
            .extent = { layout.imageWidth, layout.imageHeight, 1u },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkImage vkImage = VK_NULL_HANDLE;
        if (bluevk::vkCreateImage(device, &imageInfo, VKALLOC, &vkImage) != VK_SUCCESS) {
            return {};
        }

        VkMemoryRequirements reqs = {};
        bluevk::vkGetImageMemoryRequirements(device, vkImage, &reqs);
        VkPhysicalDeviceMemoryProperties memProps = {};
        bluevk::vkGetPhysicalDeviceMemoryProperties(getPhysicalDevice(), &memProps);
        uint32_t memType = VK_MAX_MEMORY_TYPES;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((reqs.memoryTypeBits & (1u << i)) &&
                    (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
                memType = i;
                break;
            }
        }
        if (memType == VK_MAX_MEMORY_TYPES) {
            bluevk::vkDestroyImage(device, vkImage, VKALLOC);
            return {};
        }

        VkMemoryAllocateInfo const allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = reqs.size,
            .memoryTypeIndex = memType,
        };
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (bluevk::vkAllocateMemory(device, &allocInfo, VKALLOC, &memory) != VK_SUCCESS) {
            bluevk::vkDestroyImage(device, vkImage, VKALLOC);
            return {};
        }
        if (bluevk::vkBindImageMemory(device, vkImage, memory, 0) != VK_SUCCESS) {
            bluevk::vkFreeMemory(device, memory, VKALLOC);
            bluevk::vkDestroyImage(device, vkImage, VKALLOC);
            return {};
        }

        ImageData data = {};
        data.internal.image = vkImage;
        data.internal.memory = memory;
        if (d.isStagingRequired && !d.omitStagingDimensions) {
            // Deliberately leave stagingBuffer/stagingMemory null: VulkanDriver stages via
            // VulkanStagePool.
            data.internal.stagingBufferSize = layout.totalBufferSize;
            data.internal.stagingWidth = effectiveW;
            data.internal.stagingHeight = effectiveH;
        }
        return data;
    }

    bool copyExternalImageToMemoryYUV(ExternalImageHandleRef image, void* dstData,
            size_t dstSize, uint32_t width, uint32_t height) const override {
        ++copyCalls;
        if (reinterpret_cast<uintptr_t>(dstData) % 4u != 0u) {
            sawMisalignedDst.store(true, std::memory_order_relaxed);
        }
        auto const* fake = static_cast<FakeYuvExternalImage const*>(image.get());
        if (!fake || fake->desc.failCopy) {
            return false;
        }
        auto const layout = fvkutils::computeYuv420StagingLayout(width, height);
        if (!layout.valid() || dstSize < layout.totalBufferSize) {
            return false;
        }
        auto* dst = static_cast<uint8_t*>(dstData);
        std::memset(dst, fake->desc.yValue, static_cast<size_t>(layout.yPlaneSize));
        uint8_t* uv = dst + layout.uvPlaneOffset;
        size_t const uvPairs = static_cast<size_t>(layout.uvPlaneSize) / 2u;
        for (size_t i = 0; i < uvPairs; ++i) {
            uv[i * 2 + 0] = fake->desc.uValue;
            uv[i * 2 + 1] = fake->desc.vValue;
        }
        return true;
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }
};

struct StandaloneDriverHarness {
    SyntheticYuvVulkanPlatform platform;
    Driver* driver = nullptr;
    VulkanDriver* vkDriver = nullptr;
    std::unique_ptr<CommandBufferQueue> queue;
    std::unique_ptr<CommandStream> api;

    explicit StandaloneDriverHarness(Platform::DriverConfig const& config = {}) {
        driver = platform.createDriver(nullptr, config);
        assert_invariant(driver != nullptr);
        vkDriver = static_cast<VulkanDriver*>(driver);
        queue = std::make_unique<CommandBufferQueue>(kMinCmdBufferSize, kCmdBufferSize, false);
        api = std::make_unique<CommandStream>(*driver, queue->getCircularBuffer());
    }

    ~StandaloneDriverHarness() {
        shutdown();
    }

    void execute() {
        queue->flush();
        auto buffers = queue->waitForCommands();
        for (auto& item: buffers) {
            if (item.begin) {
                api->execute(item.begin);
                queue->releaseBuffer(item);
            }
        }
        driver->purge();
    }

    void flushAndWait() {
        api->finish();
        execute();
    }

    void shutdown() {
        if (driver) {
            flushAndWait();
            driver->terminate();
            driver->purge();
            delete driver;
            driver = nullptr;
            vkDriver = nullptr;
        }
    }
};

// BlueVK hook counters for verifying exact Vulkan object creation/destruction.
struct BlueVkCounterState {
    PFN_vkCreateSamplerYcbcrConversion origCreateYcbcr = nullptr;
    PFN_vkDestroySamplerYcbcrConversion origDestroyYcbcr = nullptr;
    PFN_vkCreateSampler origCreateSampler = nullptr;
    PFN_vkDestroySampler origDestroySampler = nullptr;
    PFN_vkCreateDescriptorSetLayout origCreateDsl = nullptr;
    PFN_vkDestroyDescriptorSetLayout origDestroyDsl = nullptr;
    PFN_vkCreatePipelineLayout origCreatePl = nullptr;
    PFN_vkDestroyPipelineLayout origDestroyPl = nullptr;
    PFN_vkCreateBuffer origCreateBuffer = nullptr;
    PFN_vkAllocateCommandBuffers origAllocCmdBufs = nullptr;
    PFN_vkFreeCommandBuffers origFreeCmdBufs = nullptr;
    PFN_vkResetCommandBuffer origResetCmdBuf = nullptr;
    PFN_vkCreateFence origCreateFence = nullptr;
    PFN_vkMapMemory origMapMemory = nullptr;
    PFN_vkUnmapMemory origUnmapMemory = nullptr;

    std::atomic<int> ycbcrCreates{ 0 };
    std::atomic<int> ycbcrDestroys{ 0 };
    std::atomic<int> samplerCreates{ 0 };
    std::atomic<int> samplerDestroys{ 0 };
    std::atomic<int> dslCreates{ 0 };
    std::atomic<int> dslDestroys{ 0 };
    std::atomic<int> plCreates{ 0 };
    std::atomic<int> plDestroys{ 0 };
    std::atomic<int> transferDstBufferCreates{ 0 };
    std::atomic<int> cmdBufAllocs{ 0 };
    std::atomic<int> cmdBufFrees{ 0 };
    std::atomic<int> fenceCreates{ 0 };
    std::atomic<int> mapCalls{ 0 };
    std::atomic<int> unmapCalls{ 0 };
    std::atomic<bool> failNextResetCmdBuf{ false };
    std::atomic<bool> patchUndefinedYcbcrFormat{ false };
    std::atomic<VkChromaLocation> patchedChromaLocation{ VK_CHROMA_LOCATION_COSITED_EVEN };
};

BlueVkCounterState* gCounterState = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateYcbcr(VkDevice device,
        VkSamplerYcbcrConversionCreateInfo const* pCreateInfo,
        VkAllocationCallbacks const* pAllocator, VkSamplerYcbcrConversion* pYcbcrConversion) {
    VkSamplerYcbcrConversionCreateInfo patched = {};
    VkSamplerYcbcrConversionCreateInfo const* effectiveInfo = pCreateInfo;
    if (gCounterState->patchUndefinedYcbcrFormat.load(std::memory_order_relaxed) && pCreateInfo &&
            pCreateInfo->format == VK_FORMAT_UNDEFINED && pCreateInfo->pNext == nullptr) {
        patched = *pCreateInfo;
        patched.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        VkChromaLocation const loc =
                gCounterState->patchedChromaLocation.load(std::memory_order_relaxed);
        patched.xChromaOffset = loc;
        patched.yChromaOffset = loc;
        effectiveInfo = &patched;
    }
    VkResult const res = gCounterState->origCreateYcbcr(device, effectiveInfo, pAllocator,
            pYcbcrConversion);
    if (res == VK_SUCCESS) {
        gCounterState->ycbcrCreates.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedDestroyYcbcr(VkDevice device,
        VkSamplerYcbcrConversion ycbcrConversion, VkAllocationCallbacks const* pAllocator) {
    if (ycbcrConversion != VK_NULL_HANDLE) {
        gCounterState->ycbcrDestroys.fetch_add(1, std::memory_order_relaxed);
    }
    gCounterState->origDestroyYcbcr(device, ycbcrConversion, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateSampler(VkDevice device,
        VkSamplerCreateInfo const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkSampler* pSampler) {
    VkResult const res = gCounterState->origCreateSampler(device, pCreateInfo, pAllocator,
            pSampler);
    if (res == VK_SUCCESS) {
        gCounterState->samplerCreates.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedDestroySampler(VkDevice device, VkSampler sampler,
        VkAllocationCallbacks const* pAllocator) {
    if (sampler != VK_NULL_HANDLE) {
        gCounterState->samplerDestroys.fetch_add(1, std::memory_order_relaxed);
    }
    gCounterState->origDestroySampler(device, sampler, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateDsl(VkDevice device,
        VkDescriptorSetLayoutCreateInfo const* pCreateInfo,
        VkAllocationCallbacks const* pAllocator, VkDescriptorSetLayout* pSetLayout) {
    VkResult const res = gCounterState->origCreateDsl(device, pCreateInfo, pAllocator, pSetLayout);
    if (res == VK_SUCCESS) {
        gCounterState->dslCreates.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedDestroyDsl(VkDevice device, VkDescriptorSetLayout layout,
        VkAllocationCallbacks const* pAllocator) {
    if (layout != VK_NULL_HANDLE) {
        gCounterState->dslDestroys.fetch_add(1, std::memory_order_relaxed);
    }
    gCounterState->origDestroyDsl(device, layout, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreatePl(VkDevice device,
        VkPipelineLayoutCreateInfo const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkPipelineLayout* pPipelineLayout) {
    VkResult const res = gCounterState->origCreatePl(device, pCreateInfo, pAllocator,
            pPipelineLayout);
    if (res == VK_SUCCESS) {
        gCounterState->plCreates.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedDestroyPl(VkDevice device, VkPipelineLayout layout,
        VkAllocationCallbacks const* pAllocator) {
    if (layout != VK_NULL_HANDLE) {
        gCounterState->plDestroys.fetch_add(1, std::memory_order_relaxed);
    }
    gCounterState->origDestroyPl(device, layout, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateBuffer(VkDevice device,
        VkBufferCreateInfo const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkBuffer* pBuffer) {
    VkResult const res = gCounterState->origCreateBuffer(device, pCreateInfo, pAllocator, pBuffer);
    if (res == VK_SUCCESS && pCreateInfo &&
            (pCreateInfo->usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        gCounterState->transferDstBufferCreates.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL hookedAllocCmdBufs(VkDevice device,
        VkCommandBufferAllocateInfo const* pAllocateInfo, VkCommandBuffer* pCommandBuffers) {
    VkResult const res = gCounterState->origAllocCmdBufs(device, pAllocateInfo, pCommandBuffers);
    if (res == VK_SUCCESS && pAllocateInfo) {
        gCounterState->cmdBufAllocs.fetch_add(int(pAllocateInfo->commandBufferCount),
                std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedFreeCmdBufs(VkDevice device, VkCommandPool commandPool,
        uint32_t commandBufferCount, VkCommandBuffer const* pCommandBuffers) {
    gCounterState->cmdBufFrees.fetch_add(int(commandBufferCount), std::memory_order_relaxed);
    gCounterState->origFreeCmdBufs(device, commandPool, commandBufferCount, pCommandBuffers);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedResetCmdBuf(VkCommandBuffer commandBuffer,
        VkCommandBufferResetFlags flags) {
    if (gCounterState->failNextResetCmdBuf.exchange(false, std::memory_order_relaxed)) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    return gCounterState->origResetCmdBuf(commandBuffer, flags);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateFence(VkDevice device,
        VkFenceCreateInfo const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkFence* pFence) {
    VkResult const res = gCounterState->origCreateFence(device, pCreateInfo, pAllocator, pFence);
    if (res == VK_SUCCESS) {
        gCounterState->fenceCreates.fetch_add(1, std::memory_order_relaxed);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL hookedMapMemory(VkDevice device, VkDeviceMemory memory,
        VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void** ppData) {
    gCounterState->mapCalls.fetch_add(1, std::memory_order_relaxed);
    return gCounterState->origMapMemory(device, memory, offset, size, flags, ppData);
}

VKAPI_ATTR void VKAPI_CALL hookedUnmapMemory(VkDevice device, VkDeviceMemory memory) {
    gCounterState->unmapCalls.fetch_add(1, std::memory_order_relaxed);
    gCounterState->origUnmapMemory(device, memory);
}

struct ScopedBlueVkHooks {
    BlueVkCounterState state;

    ScopedBlueVkHooks() {
        gCounterState = &state;
        state.origCreateYcbcr = bluevk::vkCreateSamplerYcbcrConversion;
        state.origDestroyYcbcr = bluevk::vkDestroySamplerYcbcrConversion;
        state.origCreateSampler = bluevk::vkCreateSampler;
        state.origDestroySampler = bluevk::vkDestroySampler;
        state.origCreateDsl = bluevk::vkCreateDescriptorSetLayout;
        state.origDestroyDsl = bluevk::vkDestroyDescriptorSetLayout;
        state.origCreatePl = bluevk::vkCreatePipelineLayout;
        state.origDestroyPl = bluevk::vkDestroyPipelineLayout;
        state.origCreateBuffer = bluevk::vkCreateBuffer;
        state.origAllocCmdBufs = bluevk::vkAllocateCommandBuffers;
        state.origFreeCmdBufs = bluevk::vkFreeCommandBuffers;
        state.origResetCmdBuf = bluevk::vkResetCommandBuffer;
        state.origCreateFence = bluevk::vkCreateFence;
        state.origMapMemory = bluevk::vkMapMemory;
        state.origUnmapMemory = bluevk::vkUnmapMemory;

        bluevk::vkCreateSamplerYcbcrConversion = &hookedCreateYcbcr;
        bluevk::vkDestroySamplerYcbcrConversion = &hookedDestroyYcbcr;
        bluevk::vkCreateSampler = &hookedCreateSampler;
        bluevk::vkDestroySampler = &hookedDestroySampler;
        bluevk::vkCreateDescriptorSetLayout = &hookedCreateDsl;
        bluevk::vkDestroyDescriptorSetLayout = &hookedDestroyDsl;
        bluevk::vkCreatePipelineLayout = &hookedCreatePl;
        bluevk::vkDestroyPipelineLayout = &hookedDestroyPl;
        bluevk::vkCreateBuffer = &hookedCreateBuffer;
        bluevk::vkAllocateCommandBuffers = &hookedAllocCmdBufs;
        bluevk::vkFreeCommandBuffers = &hookedFreeCmdBufs;
        bluevk::vkResetCommandBuffer = &hookedResetCmdBuf;
        bluevk::vkCreateFence = &hookedCreateFence;
        bluevk::vkMapMemory = &hookedMapMemory;
        bluevk::vkUnmapMemory = &hookedUnmapMemory;
    }

    ~ScopedBlueVkHooks() {
        bluevk::vkCreateSamplerYcbcrConversion = state.origCreateYcbcr;
        bluevk::vkDestroySamplerYcbcrConversion = state.origDestroyYcbcr;
        bluevk::vkCreateSampler = state.origCreateSampler;
        bluevk::vkDestroySampler = state.origDestroySampler;
        bluevk::vkCreateDescriptorSetLayout = state.origCreateDsl;
        bluevk::vkDestroyDescriptorSetLayout = state.origDestroyDsl;
        bluevk::vkCreatePipelineLayout = state.origCreatePl;
        bluevk::vkDestroyPipelineLayout = state.origDestroyPl;
        bluevk::vkCreateBuffer = state.origCreateBuffer;
        bluevk::vkAllocateCommandBuffers = state.origAllocCmdBufs;
        bluevk::vkFreeCommandBuffers = state.origFreeCmdBufs;
        bluevk::vkResetCommandBuffer = state.origResetCmdBuf;
        bluevk::vkCreateFence = state.origCreateFence;
        bluevk::vkMapMemory = state.origMapMemory;
        bluevk::vkUnmapMemory = state.origUnmapMemory;
        gCounterState = nullptr;
    }
};

// Simulates a Vulkan driver that interns distinct creation calls onto the same non-dispatchable
// handle with driver-side reference counting (N creates require N destroys before destruction).
struct ScopedInterningHooks {
    static ScopedInterningHooks* sActive;

    PFN_vkCreateDescriptorSetLayout origCreateDsl = nullptr;
    PFN_vkDestroyDescriptorSetLayout origDestroyDsl = nullptr;
    PFN_vkCreatePipelineLayout origCreatePl = nullptr;
    PFN_vkDestroyPipelineLayout origDestroyPl = nullptr;
    PFN_vkCreateSampler origCreateSampler = nullptr;
    PFN_vkDestroySampler origDestroySampler = nullptr;
    PFN_vkCreateSamplerYcbcrConversion origCreateYcbcr = nullptr;
    PFN_vkDestroySamplerYcbcrConversion origDestroyYcbcr = nullptr;

    bool internDsl = false;
    bool internPl = false;
    bool internSampler = false;
    bool internYcbcr = false;

    VkDescriptorSetLayout internedDsl = VK_NULL_HANDLE;
    int dslDriverRefCount = 0;
    int dslDestroyCalls = 0;

    VkPipelineLayout internedPl = VK_NULL_HANDLE;
    int plDriverRefCount = 0;
    int plDestroyCalls = 0;

    VkSampler internedSampler = VK_NULL_HANDLE;
    int samplerDriverRefCount = 0;
    int samplerDestroyCalls = 0;

    VkSamplerYcbcrConversion internedYcbcr = VK_NULL_HANDLE;
    int ycbcrDriverRefCount = 0;
    int ycbcrDestroyCalls = 0;

    ScopedInterningHooks() {
        sActive = this;
        origCreateDsl = bluevk::vkCreateDescriptorSetLayout;
        origDestroyDsl = bluevk::vkDestroyDescriptorSetLayout;
        origCreatePl = bluevk::vkCreatePipelineLayout;
        origDestroyPl = bluevk::vkDestroyPipelineLayout;
        origCreateSampler = bluevk::vkCreateSampler;
        origDestroySampler = bluevk::vkDestroySampler;
        origCreateYcbcr = bluevk::vkCreateSamplerYcbcrConversion;
        origDestroyYcbcr = bluevk::vkDestroySamplerYcbcrConversion;

        bluevk::vkCreateDescriptorSetLayout = &createDsl;
        bluevk::vkDestroyDescriptorSetLayout = &destroyDsl;
        bluevk::vkCreatePipelineLayout = &createPl;
        bluevk::vkDestroyPipelineLayout = &destroyPl;
        bluevk::vkCreateSampler = &createSampler;
        bluevk::vkDestroySampler = &destroySampler;
        bluevk::vkCreateSamplerYcbcrConversion = &createYcbcr;
        bluevk::vkDestroySamplerYcbcrConversion = &destroyYcbcr;
    }

    ~ScopedInterningHooks() {
        bluevk::vkCreateDescriptorSetLayout = origCreateDsl;
        bluevk::vkDestroyDescriptorSetLayout = origDestroyDsl;
        bluevk::vkCreatePipelineLayout = origCreatePl;
        bluevk::vkDestroyPipelineLayout = origDestroyPl;
        bluevk::vkCreateSampler = origCreateSampler;
        bluevk::vkDestroySampler = origDestroySampler;
        bluevk::vkCreateSamplerYcbcrConversion = origCreateYcbcr;
        bluevk::vkDestroySamplerYcbcrConversion = origDestroyYcbcr;
        sActive = nullptr;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createDsl(VkDevice device,
            VkDescriptorSetLayoutCreateInfo const* info, VkAllocationCallbacks const* alloc,
            VkDescriptorSetLayout* out) {
        auto* self = sActive;
        if (self->internDsl && self->internedDsl != VK_NULL_HANDLE) {
            ++self->dslDriverRefCount;
            *out = self->internedDsl;
            return VK_SUCCESS;
        }
        VkResult const res = self->origCreateDsl(device, info, alloc, out);
        if (res == VK_SUCCESS && self->internDsl) {
            self->internedDsl = *out;
            self->dslDriverRefCount = 1;
        }
        return res;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyDsl(VkDevice device, VkDescriptorSetLayout layout,
            VkAllocationCallbacks const* alloc) {
        auto* self = sActive;
        if (layout != VK_NULL_HANDLE && layout == self->internedDsl) {
            ++self->dslDestroyCalls;
            if (--self->dslDriverRefCount == 0) {
                self->internedDsl = VK_NULL_HANDLE;
                self->origDestroyDsl(device, layout, alloc);
            }
            return;
        }
        self->origDestroyDsl(device, layout, alloc);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createPl(VkDevice device,
            VkPipelineLayoutCreateInfo const* info, VkAllocationCallbacks const* alloc,
            VkPipelineLayout* out) {
        auto* self = sActive;
        if (self->internPl && self->internedPl != VK_NULL_HANDLE) {
            ++self->plDriverRefCount;
            *out = self->internedPl;
            return VK_SUCCESS;
        }
        VkResult const res = self->origCreatePl(device, info, alloc, out);
        if (res == VK_SUCCESS && self->internPl) {
            self->internedPl = *out;
            self->plDriverRefCount = 1;
        }
        return res;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyPl(VkDevice device, VkPipelineLayout layout,
            VkAllocationCallbacks const* alloc) {
        auto* self = sActive;
        if (layout != VK_NULL_HANDLE && layout == self->internedPl) {
            ++self->plDestroyCalls;
            if (--self->plDriverRefCount == 0) {
                self->internedPl = VK_NULL_HANDLE;
                self->origDestroyPl(device, layout, alloc);
            }
            return;
        }
        self->origDestroyPl(device, layout, alloc);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createSampler(VkDevice device,
            VkSamplerCreateInfo const* info, VkAllocationCallbacks const* alloc, VkSampler* out) {
        auto* self = sActive;
        if (self->internSampler && info && info->pNext != nullptr &&
                self->internedSampler != VK_NULL_HANDLE) {
            ++self->samplerDriverRefCount;
            *out = self->internedSampler;
            return VK_SUCCESS;
        }
        VkResult const res = self->origCreateSampler(device, info, alloc, out);
        if (res == VK_SUCCESS && self->internSampler && info && info->pNext != nullptr) {
            self->internedSampler = *out;
            self->samplerDriverRefCount = 1;
        }
        return res;
    }

    static VKAPI_ATTR void VKAPI_CALL destroySampler(VkDevice device, VkSampler sampler,
            VkAllocationCallbacks const* alloc) {
        auto* self = sActive;
        if (sampler != VK_NULL_HANDLE && sampler == self->internedSampler) {
            ++self->samplerDestroyCalls;
            if (--self->samplerDriverRefCount == 0) {
                self->internedSampler = VK_NULL_HANDLE;
                self->origDestroySampler(device, sampler, alloc);
            }
            return;
        }
        self->origDestroySampler(device, sampler, alloc);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL createYcbcr(VkDevice device,
            VkSamplerYcbcrConversionCreateInfo const* info, VkAllocationCallbacks const* alloc,
            VkSamplerYcbcrConversion* out) {
        auto* self = sActive;
        if (self->internYcbcr && self->internedYcbcr != VK_NULL_HANDLE) {
            ++self->ycbcrDriverRefCount;
            *out = self->internedYcbcr;
            return VK_SUCCESS;
        }
        VkResult const res = self->origCreateYcbcr(device, info, alloc, out);
        if (res == VK_SUCCESS && self->internYcbcr) {
            self->internedYcbcr = *out;
            self->ycbcrDriverRefCount = 1;
        }
        return res;
    }

    static VKAPI_ATTR void VKAPI_CALL destroyYcbcr(VkDevice device,
            VkSamplerYcbcrConversion conv, VkAllocationCallbacks const* alloc) {
        auto* self = sActive;
        if (conv != VK_NULL_HANDLE && conv == self->internedYcbcr) {
            ++self->ycbcrDestroyCalls;
            if (--self->ycbcrDriverRefCount == 0) {
                self->internedYcbcr = VK_NULL_HANDLE;
                self->origDestroyYcbcr(device, conv, alloc);
            }
            return;
        }
        self->origDestroyYcbcr(device, conv, alloc);
    }
};

ScopedInterningHooks* ScopedInterningHooks::sActive = nullptr;

// Forces vkGetFenceStatus to report VK_NOT_READY for a captured fence so a submitted command
// buffer stays in flight across skipFrame() / gc() calls until released.
struct ScopedFenceHoldHook {
    static ScopedFenceHoldHook* sActive;
    PFN_vkQueueSubmit origQueueSubmit = nullptr;
    PFN_vkGetFenceStatus origGetFenceStatus = nullptr;
    std::atomic<bool> captureNextSubmit{ false };
    std::atomic<VkFence> heldFence{ VK_NULL_HANDLE };

    ScopedFenceHoldHook() {
        sActive = this;
        origQueueSubmit = bluevk::vkQueueSubmit;
        origGetFenceStatus = bluevk::vkGetFenceStatus;
        bluevk::vkQueueSubmit = &hookedQueueSubmit;
        bluevk::vkGetFenceStatus = &hookedGetFenceStatus;
    }

    ~ScopedFenceHoldHook() {
        release();
        bluevk::vkQueueSubmit = origQueueSubmit;
        bluevk::vkGetFenceStatus = origGetFenceStatus;
        sActive = nullptr;
    }

    void armCapture() noexcept {
        heldFence.store(VK_NULL_HANDLE, std::memory_order_release);
        captureNextSubmit.store(true, std::memory_order_release);
    }

    void release() noexcept {
        captureNextSubmit.store(false, std::memory_order_release);
        heldFence.store(VK_NULL_HANDLE, std::memory_order_release);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookedQueueSubmit(VkQueue queue, uint32_t submitCount,
            VkSubmitInfo const* pSubmits, VkFence fence) {
        auto* self = sActive;
        if (fence != VK_NULL_HANDLE &&
                self->captureNextSubmit.exchange(false, std::memory_order_acq_rel)) {
            self->heldFence.store(fence, std::memory_order_release);
        }
        return self->origQueueSubmit(queue, submitCount, pSubmits, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookedGetFenceStatus(VkDevice device, VkFence fence) {
        auto* self = sActive;
        if (fence != VK_NULL_HANDLE && fence == self->heldFence.load(std::memory_order_acquire)) {
            return VK_NOT_READY;
        }
        return self->origGetFenceStatus(device, fence);
    }
};

ScopedFenceHoldHook* ScopedFenceHoldHook::sActive = nullptr;

// Synchronizes with asyncPrewarmCache's worker thread inside vkCreateGraphicsPipelines.
struct PrewarmBarrierHook {
    static PrewarmBarrierHook* sActive;
    PFN_vkCreateGraphicsPipelines origCreatePipelines = nullptr;
    utils::Mutex mutex;
    utils::Condition cv;
    int enteredCount UTILS_GUARDED_BY(mutex) = 0;
    bool release UTILS_GUARDED_BY(mutex) = false;

    PrewarmBarrierHook() {
        sActive = this;
        origCreatePipelines = bluevk::vkCreateGraphicsPipelines;
        bluevk::vkCreateGraphicsPipelines = &hookedCreatePipelines;
    }

    ~PrewarmBarrierHook() {
        allowContinue();
        bluevk::vkCreateGraphicsPipelines = origCreatePipelines;
        sActive = nullptr;
    }

    bool waitUntilEntered(int targetCount = 1) {
        utils::UniqueLock lock(mutex);
        return cv.wait_for(lock, std::chrono::seconds(10),
                [this, targetCount]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                    return enteredCount >= targetCount;
                });
    }

    int getEnteredCount() {
        utils::LockGuard const lock(mutex);
        return enteredCount;
    }

    void allowContinue() {
        {
            utils::LockGuard const lock(mutex);
            release = true;
        }
        cv.notify_all();
    }

    static VKAPI_ATTR VkResult VKAPI_CALL hookedCreatePipelines(VkDevice device,
            VkPipelineCache pipelineCache, uint32_t createInfoCount,
            VkGraphicsPipelineCreateInfo const* pCreateInfos,
            VkAllocationCallbacks const* pAllocator, VkPipeline* pPipelines) {
        auto* self = sActive;
        {
            utils::UniqueLock lock(self->mutex);
            ++self->enteredCount;
            self->cv.notify_all();
            self->cv.wait(lock, [self]() UTILS_NO_THREAD_SAFETY_ANALYSIS {
                return self->release;
            });
        }
        // On drivers such as Mesa llvmpipe, dynamic rendering with VK_FORMAT_UNDEFINED in
        // pColorAttachmentFormats crashes inside vkCreateGraphicsPipelines. Patch only that
        // placeholder format on a local copy so the real driver compiles using the retained
        // VkPipelineLayout.
        if (createInfoCount == 1 && pCreateInfos && pCreateInfos->pNext) {
            auto const* header = static_cast<VkBaseInStructure const*>(pCreateInfos->pNext);
            if (header->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR) {
                auto const* origRendering =
                        reinterpret_cast<VkPipelineRenderingCreateInfoKHR const*>(header);
                if (origRendering->colorAttachmentCount == 1 &&
                        origRendering->pColorAttachmentFormats &&
                        origRendering->pColorAttachmentFormats[0] == VK_FORMAT_UNDEFINED) {
                    VkFormat const concreteFormat = VK_FORMAT_R8G8B8A8_UNORM;
                    VkPipelineRenderingCreateInfoKHR patchedRendering = *origRendering;
                    patchedRendering.pColorAttachmentFormats = &concreteFormat;
                    VkGraphicsPipelineCreateInfo patchedInfo = *pCreateInfos;
                    patchedInfo.pNext = &patchedRendering;
                    return self->origCreatePipelines(device, pipelineCache, 1, &patchedInfo,
                            pAllocator, pPipelines);
                }
            }
        }
        return self->origCreatePipelines(device, pipelineCache, createInfoCount, pCreateInfos,
                pAllocator, pPipelines);
    }
};

PrewarmBarrierHook* PrewarmBarrierHook::sActive = nullptr;

RenderPassParams makeClearPass(uint32_t size, math::double4 clearColor) {
    RenderPassParams params = {};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::COLOR0;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = clearColor;
    params.viewport = { 0, 0, size, size };
    return params;
}

void queueReadback(DriverApi& api, Handle<HwRenderTarget> rt, uint32_t size,
        std::vector<uint8_t>& pixels, bool& done) {
    pixels.assign(size * size * 4, 0);
    done = false;
    PixelBufferDescriptor descriptor(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
            &done);
    api.readPixels(rt, 0, 0, size, size, std::move(descriptor));
}

} // anonymous namespace

// Part 1: Verify VulkanDriver::terminate() destroys all cached VkSamplerYcbcrConversion handles
// without leaking them even if eviction never ran before shutdown.
TEST(VulkanMetadataEvictionTest, YcbcrConversionDestroyedOnTerminate) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    if (!harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Physical device does not support sampled NV12 format.";
    }

    ScopedBlueVkHooks hooks;
    {
        auto& api = *harness.api;
        Cleanup cleanup(api);

        FakeYuvDesc desc = {};
        desc.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
        auto handle = harness.platform.createExternalImageHandle(desc);

        auto tex = cleanup.add(api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
                TextureFormat::RGBA8, desc.width, desc.height, TextureUsage::SAMPLEABLE, handle));
        harness.flushAndWait();

        EXPECT_EQ(hooks.state.ycbcrCreates.load(), 1);
        EXPECT_EQ(hooks.state.ycbcrDestroys.load(), 0);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(*harness.vkDriver), 1u);
    }

    // Do NOT evict prior to shutdown: terminate() itself must destroy the cached conversion.
    harness.shutdown();
    EXPECT_EQ(hooks.state.ycbcrCreates.load(), 1);
    EXPECT_EQ(hooks.state.ycbcrDestroys.load(), 1);
}

// Part 2: Verify reverse-dependency eviction across PipelineLayoutCache, DescriptorSetLayoutCache
// (including DescriptorPool unused-set purging to prevent handle-reuse aliasing), SamplerCache
// (external samplers evicted while regular samplers stay cached), and YcbcrConversionCache.
TEST(VulkanMetadataEvictionTest, MetadataCachesEvictInReverseDependencyOrderWithoutAliasing) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    if (!harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Physical device does not support sampled NV12 format.";
    }

    ScopedBlueVkHooks hooks;
    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;
    Cleanup cleanup(api);

    auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    TrianglePrimitive triangle(api);
    SamplerInterfaceBlock::SamplerInfo const externalSamplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_EXTERNAL, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader externalShader(api, cleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSampleExternalFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_EXTERNAL, externalSamplerInfo }},
    });

    auto colorTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    // Also create a regular sampler to confirm regular samplers stay cached across eviction.
    SamplerInterfaceBlock::SamplerInfo const regularSamplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader regularShader(api, cleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSampleExternalFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, regularSamplerInfo }},
    });
    auto regularTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1,
            TextureFormat::RGBA8, 1, 4, 4, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
    DescriptorSetHandle const regularDs = regularShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(regularDs, 0, regularTex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST,
    });
    harness.flushAndWait();
    size_t const baselineRegularSamplers = MetadataCacheTestPeer::regularSamplerCacheSize(vkDriver);
    ASSERT_GE(baselineRegularSamplers, 1u);

    PipelineState ps = {};
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;
    ps.rasterState.culling = CullingMode::NONE;
    externalShader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    // Variant A: YUV 709 narrow, bright luma (Y=235 -> near white).
    FakeYuvDesc variantA = {};
    variantA.isStagingRequired = true;
    variantA.yValue = 235;
    variantA.uValue = 128;
    variantA.vValue = 128;
    variantA.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    variantA.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;

    auto extTexA = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, variantA.width, variantA.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(variantA));
    DescriptorSetHandle const dsA = api.createDescriptorSet(externalShader.getDescriptorSetLayout());
    api.updateDescriptorSetTexture(dsA, 0, extTexA, SamplerParams{});

    std::vector<uint8_t> pixelsA;
    bool doneA = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(dsA, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(api, rt, kSize, pixelsA, doneA);
        api.commit(swapChain);
    }
    harness.flushAndWait();
    ASSERT_TRUE(doneA);
    EXPECT_GT(pixelsA[(kSize / 2 * kSize + kSize / 2) * 4 + 0], 200u);

    VkDescriptorSetLayout const layoutA =
            MetadataCacheTestPeer::getDescriptorSetBoundLayout(vkDriver, dsA);
    ASSERT_NE(layoutA, VK_NULL_HANDLE);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);
    EXPECT_GE(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 1u);
    EXPECT_GE(MetadataCacheTestPeer::pipelineCacheSize(vkDriver), 1u);

    // While live resources still reference Variant A, skipFrame(EVICT_CACHES) must retain them.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);
    EXPECT_EQ(hooks.state.ycbcrDestroys.load(), 0);

    // Destroy Variant A's descriptor set and texture, then confirm KEEP_CACHES does not evict
    // while the pipeline still holds the pipeline layout.
    api.destroyDescriptorSet(dsA);
    api.destroyTexture(extTexA);
    harness.flushAndWait();

    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    harness.execute();
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);

    // Advance enough frames to evict Variant A's VkPipeline (FVK_MAX_PIPELINE_AGE), plus the
    // 4-level cascade TTL across pipeline layout -> descriptor set layout -> external sampler ->
    // YCbCr conversion.
    int const cascadeFrames =
            FVK_MAX_PIPELINE_AGE + 4 * (VulkanYcbcrConversionCache::TIME_BEFORE_EVICTION + 2);
    for (int i = 0; i < cascadeFrames; ++i) {
        RenderFrame frame(api);
        api.commit(swapChain);
    }
    harness.flushAndWait();

    EXPECT_EQ(MetadataCacheTestPeer::pipelineCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 0u);
    // Regular samplers must remain cached.
    EXPECT_EQ(MetadataCacheTestPeer::regularSamplerCacheSize(vkDriver), baselineRegularSamplers);
    // Unused descriptor sets keyed on layoutA must have been purged before destroying layoutA.
    EXPECT_EQ(MetadataCacheTestPeer::getUnusedDescriptorSetCountForLayout(vkDriver, layoutA), 0u);
    EXPECT_GE(hooks.state.plDestroys.load(), 1);
    EXPECT_GE(hooks.state.dslDestroys.load(), 1);
    EXPECT_GE(hooks.state.samplerDestroys.load(), 1);
    EXPECT_GE(hooks.state.ycbcrDestroys.load(), 1);

    // Variant B: YUV 601 full, dark luma (Y=16 -> dark gray/black). Creating and rendering after
    // eviction verifies no stale descriptor set aliasing on reused driver handles.
    FakeYuvDesc variantB = {};
    variantB.isStagingRequired = true;
    variantB.yValue = 16;
    variantB.uValue = 128;
    variantB.vValue = 128;
    variantB.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
    variantB.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

    auto extTexB = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, variantB.width, variantB.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(variantB));
    DescriptorSetHandle const dsB = api.createDescriptorSet(externalShader.getDescriptorSetLayout());
    api.updateDescriptorSetTexture(dsB, 0, extTexB, SamplerParams{});

    std::vector<uint8_t> pixelsB;
    bool doneB = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 1.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(dsB, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(api, rt, kSize, pixelsB, doneB);
        api.commit(swapChain);
    }
    harness.flushAndWait();
    ASSERT_TRUE(doneB);
    EXPECT_LT(pixelsB[(kSize / 2 * kSize + kSize / 2) * 4 + 0], 40u);

    // Test single-call EVICT_CACHES cascade once Variant B's resources and pipeline are retired.
    api.destroyDescriptorSet(dsB);
    api.destroyTexture(extTexB);
    harness.flushAndWait();
    for (int i = 0; i <= FVK_MAX_PIPELINE_AGE + 1; ++i) {
        RenderFrame frame(api);
        api.commit(swapChain);
    }
    harness.flushAndWait();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();

    EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 0u);
}

// Part 2B: Verify UAF guards — neither a cached VkPipeline's VkPipelineLayout chain nor any
// metadata object referenced by an unfinished command buffer is destroyed prematurely.
TEST(VulkanMetadataEvictionTest, EvictionBlockedByCachedPipelineAndInFlightCommandBuffers) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    if (!harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Physical device does not support sampled NV12 format.";
    }

    ScopedBlueVkHooks hooks;
    ScopedFenceHoldHook fenceHold;
    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;
    Cleanup cleanup(api);

    auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    TrianglePrimitive triangle(api);
    SamplerInterfaceBlock::SamplerInfo const externalSamplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_EXTERNAL, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader externalShader(api, cleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSampleExternalFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_EXTERNAL, externalSamplerInfo }},
    });

    auto colorTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    PipelineState ps = {};
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;
    ps.rasterState.culling = CullingMode::NONE;
    externalShader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    FakeYuvDesc variantA = {};
    variantA.isStagingRequired = true;
    variantA.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    variantA.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;

    auto extTexA = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, variantA.width, variantA.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(variantA));
    DescriptorSetHandle const dsA = api.createDescriptorSet(externalShader.getDescriptorSetLayout());
    api.updateDescriptorSetTexture(dsA, 0, extTexA, SamplerParams{});

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(dsA, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        api.commit(swapChain);
    }
    harness.flushAndWait();

    // 1. Cached VkPipeline retention: destroy dsA and extTexA so ONLY the cached VkPipeline still
    // holds pipelineLayoutA (-> dslA -> samplerA -> ycbcrA). EVICT_CACHES must NOT destroy any
    // level of the chain while the cached pipeline is still alive.
    api.destroyDescriptorSet(dsA);
    api.destroyTexture(extTexA);
    harness.flushAndWait();

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();
    EXPECT_GE(MetadataCacheTestPeer::pipelineCacheSize(vkDriver), 1u);
    EXPECT_GE(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);
    EXPECT_EQ(hooks.state.plDestroys.load(), 0);
    EXPECT_EQ(hooks.state.dslDestroys.load(), 0);
    EXPECT_EQ(hooks.state.samplerDestroys.load(), 0);
    EXPECT_EQ(hooks.state.ycbcrDestroys.load(), 0);

    // 2. In-flight command buffer protection: submit a draw command buffer whose fence is held
    // VK_NOT_READY, then expire the cached VkPipeline so pipelineLayout's refCount drops to 0.
    // Also mark an unreferenced external DSL + external sampler with the same in-flight age.
    // While the command buffer remains in flight, EVICT_CACHES must destroy NONE of them.
    auto extTexB = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, variantA.width, variantA.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(variantA));
    DescriptorSetHandle const dsB = api.createDescriptorSet(externalShader.getDescriptorSetLayout());
    api.updateDescriptorSetTexture(dsB, 0, extTexB, SamplerParams{});
    harness.flushAndWait();

    // Record the draw, capture the command buffer's age before flushing, and hold its fence.
    api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 0.0, 0.0, 1.0 }));
    api.bindDescriptorSet(dsB, 0, {});
    api.bindPipeline(ps);
    api.bindRenderPrimitive(triangle.getRenderPrimitive());
    api.draw2(0, 3, 1);
    api.endRenderPass();
    harness.execute();

    uint64_t const inFlightAge = MetadataCacheTestPeer::getCurrentCommandBufferAge(vkDriver);
    VkDescriptorSetLayout const unrefDsl =
            MetadataCacheTestPeer::createUnreferencedExternalLayoutAndMarkInFlight(vkDriver,
                    VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
                    harness.platform.supportedChromaLocation(), inFlightAge);
    ASSERT_NE(unrefDsl, VK_NULL_HANDLE);

    fenceHold.armCapture();
    api.flush();
    harness.execute();
    VkFence const heldFence = fenceHold.heldFence.load(std::memory_order_acquire);
    ASSERT_NE(heldFence, VK_NULL_HANDLE);

    // Wait on the real GPU fence directly so vkDestroyPipeline() below satisfies
    // VUID-vkDestroyPipeline-pipeline-00765 while ScopedFenceHoldHook keeps hiding completion from
    // Filament's VulkanCommands / CommandBufferAgeCounter.
    ASSERT_EQ(bluevk::vkWaitForFences(harness.platform.getDevice(), 1, &heldFence, VK_TRUE,
                      UINT64_MAX),
            VK_SUCCESS);

    // Evict all cached pipelines immediately so pipelineLayout's refCount reaches 0 while
    // Filament still considers the submitted command buffer in flight.
    MetadataCacheTestPeer::expirePipelines(vkDriver);
    EXPECT_EQ(MetadataCacheTestPeer::pipelineCacheSize(vkDriver), 0u);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();

    // Nothing referenced by the still-in-flight command buffer may be destroyed yet.
    EXPECT_EQ(hooks.state.plDestroys.load(), 0);
    EXPECT_EQ(hooks.state.dslDestroys.load(), 0);
    EXPECT_EQ(hooks.state.samplerDestroys.load(), 0);
    EXPECT_EQ(hooks.state.ycbcrDestroys.load(), 0);
    EXPECT_GE(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 2u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 2u);

    // Release the fence so the command buffer completes, destroy remaining live resources, and
    // verify EVICT_CACHES now reclaims every cache to 0.
    fenceHold.release();
    api.destroyDescriptorSet(dsB);
    api.destroyTexture(extTexB);
    harness.flushAndWait();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();

    EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 0u);
    EXPECT_GE(hooks.state.plDestroys.load(), 1);
    EXPECT_GE(hooks.state.dslDestroys.load(), 2);
    EXPECT_GE(hooks.state.samplerDestroys.load(), 2);
    EXPECT_GE(hooks.state.ycbcrDestroys.load(), 2);
}

// Part 2C: Verify rebinding external YUV textures A -> B on a single live VulkanDescriptorSet
// releases A's texture and YCbCr conversion once A's retired VkDescriptorSet completes, rather
// than pinning A forever on the persistent wrapper.
TEST(VulkanMetadataEvictionTest, RebindExternalYuvOnLiveDescriptorSetEvictsOldConversion) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    if (!harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Physical device does not support sampled NV12 format.";
    }

    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;
    Cleanup cleanup(api);

    auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    TrianglePrimitive triangle(api);
    SamplerInterfaceBlock::SamplerInfo const externalSamplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_EXTERNAL, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader externalShader(api, cleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSampleExternalFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_EXTERNAL, externalSamplerInfo }},
    });

    auto colorTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    PipelineState ps = {};
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;
    ps.rasterState.culling = CullingMode::NONE;
    externalShader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    // One persistent descriptor set rebound across two distinct YUV variants.
    DescriptorSetHandle const ds = api.createDescriptorSet(externalShader.getDescriptorSetLayout());

    FakeYuvDesc variantA = {};
    variantA.isStagingRequired = true;
    variantA.yValue = 235;
    variantA.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
    variantA.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;
    auto extTexA = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, variantA.width, variantA.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(variantA));
    api.updateDescriptorSetTexture(ds, 0, extTexA, SamplerParams{});

    std::vector<uint8_t> pixelsA;
    bool doneA = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(api, rt, kSize, pixelsA, doneA);
        api.commit(swapChain);
    }
    harness.flushAndWait();
    ASSERT_TRUE(doneA);
    EXPECT_GT(pixelsA[(kSize / 2 * kSize + kSize / 2) * 4 + 0], 200u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);

    // Rebind the SAME live descriptor set to Variant B and destroy Variant A's texture.
    FakeYuvDesc variantB = {};
    variantB.isStagingRequired = true;
    variantB.yValue = 16;
    variantB.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
    variantB.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
    auto extTexB = api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, variantB.width, variantB.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(variantB));
    api.updateDescriptorSetTexture(ds, 0, extTexB, SamplerParams{});

    std::vector<uint8_t> pixelsB;
    bool doneB = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 1.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(api, rt, kSize, pixelsB, doneB);
        api.commit(swapChain);
    }
    harness.flushAndWait();
    ASSERT_TRUE(doneB);
    EXPECT_LT(pixelsB[(kSize / 2 * kSize + kSize / 2) * 4 + 0], 40u);

    // Destroy Variant A's texture while `ds` and `extTexB` stay alive. Retiring Variant A's
    // pipeline and evicting caches must drop Variant A's sampler and conversion down to 1 live!
    api.destroyTexture(extTexA);
    harness.flushAndWait();
    MetadataCacheTestPeer::expirePipelines(vkDriver);
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();

    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);

    // Now destroy `ds` and `extTexB` and confirm all metadata caches drop to 0.
    api.destroyDescriptorSet(ds);
    api.destroyTexture(extTexB);
    harness.flushAndWait();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();

    EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 0u);
}

// Part 2D: Verify descriptor pool capacity stays bounded across 100+ cycles of descriptor set
// layout churn (both with frame-aged eviction and EVICT_CACHES, and with a pinned live set).
TEST(VulkanMetadataEvictionTest, DescriptorPoolCapacityBoundedUnderLayoutChurn) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;
    Cleanup cleanup(api);

    auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto makeUboLayout = [&](uint8_t binding) {
        DescriptorSetLayout dsl;
        dsl.descriptors.reserve(1);
        dsl.descriptors.push_back({
            .type = DescriptorType::UNIFORM_BUFFER,
            .stageFlags = ShaderStageFlags::VERTEX,
            .binding = binding,
            .flags = DescriptorFlags::NONE,
            .count = 0,
        });
        return api.createDescriptorSetLayout(std::move(dsl));
    };

    // 1. 100 cycles of creating a layout + 8 sets, destroying them, and aging out the layout.
    // Resetting purged pools with 0 live sets keeps capacity flat at the initial pool size (10).
    for (int cycle = 0; cycle < 100; ++cycle) {
        uint8_t const binding = static_cast<uint8_t>(cycle % 16);
        auto layout = makeUboLayout(binding);
        DescriptorSetHandle sets[8];
        for (int s = 0; s < 8; ++s) {
            sets[s] = api.createDescriptorSet(layout);
        }
        harness.execute();
        for (int s = 0; s < 8; ++s) {
            api.destroyDescriptorSet(sets[s]);
        }
        api.destroyDescriptorSetLayout(layout);
        for (uint32_t f = 0; f <= VulkanDescriptorSetLayoutCache::TIME_BEFORE_EVICTION + 1; ++f) {
            RenderFrame frame(api);
            api.commit(swapChain);
        }
        harness.flushAndWait();
    }
    EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 0u);
    EXPECT_LE(MetadataCacheTestPeer::descriptorPoolCount(vkDriver), 1u);
    EXPECT_LE(MetadataCacheTestPeer::descriptorPoolTotalCapacity(vkDriver), 10u);

    // 2. 100 cycles of 1 layout + 1 set + destroy + EVICT_CACHES must reclaim pools to 0.
    for (int cycle = 0; cycle < 100; ++cycle) {
        uint8_t const binding = static_cast<uint8_t>(cycle % 16);
        auto layout = makeUboLayout(binding);
        auto set = api.createDescriptorSet(layout);
        harness.execute();
        api.destroyDescriptorSet(set);
        api.destroyDescriptorSetLayout(layout);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
    }
    EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::descriptorPoolCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::descriptorPoolTotalCapacity(vkDriver), 0u);

    // 3. Churn 300 cycles of 8 ephemeral sets while accumulating a long-lived set of the same
    // descriptor shape every 30 cycles (10 long-lived sets total, peak 18 live sets). Freeing
    // purged sets via vkFreeDescriptorSets() reclaims slots in-place even while long-lived sets
    // remain alive in the same pool, keeping total capacity flat at 10 + 15 = 25.
    auto pinnedLayout = cleanup.add(makeUboLayout(15));
    std::vector<DescriptorSetHandle> longLivedSets;
    longLivedSets.push_back(cleanup.add(api.createDescriptorSet(pinnedLayout)));
    harness.execute();

    for (int cycle = 0; cycle < 300; ++cycle) {
        if (cycle > 0 && (cycle % 30) == 0) {
            longLivedSets.push_back(cleanup.add(api.createDescriptorSet(pinnedLayout)));
        }
        uint8_t const binding = static_cast<uint8_t>(cycle % 15);
        auto layout = makeUboLayout(binding);
        DescriptorSetHandle sets[8];
        for (int s = 0; s < 8; ++s) {
            sets[s] = api.createDescriptorSet(layout);
        }
        harness.execute();
        for (int s = 0; s < 8; ++s) {
            api.destroyDescriptorSet(sets[s]);
        }
        api.destroyDescriptorSetLayout(layout);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
    }
    EXPECT_EQ(longLivedSets.size(), 10u);
    EXPECT_LE(MetadataCacheTestPeer::descriptorPoolCount(vkDriver), 2u);
    EXPECT_LE(MetadataCacheTestPeer::descriptorPoolTotalCapacity(vkDriver), 25u);
}

// Part 2E: Verify canonicalization (SAMPLER_2D_FLOAT vs unbound SAMPLER_EXTERNAL) and handle
// interning (driver returning identical non-dispatchable handles for distinct keys) across all 4
// metadata caches without double-erasure, leaked entries, or refcount underflow.
TEST(VulkanMetadataEvictionTest, HandleInterningAcrossMetadataCaches) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    if (!harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Physical device does not support sampled NV12 format.";
    }

    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;

    // 1. Canonicalization: SAMPLER_2D_FLOAT and unbound SAMPLER_EXTERNAL at binding 0 share a
    // single canonical LayoutKey and a single vkCreateDescriptorSetLayout call.
    {
        ScopedBlueVkHooks hooks;
        DescriptorSetLayout dsl2d;
        dsl2d.descriptors.reserve(1);
        dsl2d.descriptors.push_back({
            .type = DescriptorType::SAMPLER_2D_FLOAT,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
            .count = 0,
        });
        DescriptorSetLayout dslExt;
        dslExt.descriptors.reserve(1);
        dslExt.descriptors.push_back({
            .type = DescriptorType::SAMPLER_EXTERNAL,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
            .count = 0,
        });

        auto h1 = api.createDescriptorSetLayout(std::move(dsl2d));
        auto h2 = api.createDescriptorSetLayout(std::move(dslExt));
        harness.execute();
        EXPECT_EQ(hooks.state.dslCreates.load(), 1);
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 1u);

        api.destroyDescriptorSetLayout(h2);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 1u);
        EXPECT_EQ(hooks.state.dslDestroys.load(), 0);

        api.destroyDescriptorSetLayout(h1);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 0u);
        EXPECT_EQ(hooks.state.dslDestroys.load(), 1);
    }

    // 2. Driver-level handle interning across all 4 metadata caches with refcounted interning hook.
    {
        ScopedInterningHooks intern;
        intern.internDsl = true;
        intern.internPl = true;
        intern.internSampler = true;
        intern.internYcbcr = true;

        // 2a. DescriptorSetLayoutCache: two distinct bindings interned onto one VkDescriptorSetLayout.
        auto makeUboDsl = [&](uint8_t binding) {
            DescriptorSetLayout dsl;
            dsl.descriptors.reserve(1);
            dsl.descriptors.push_back({
                .type = DescriptorType::UNIFORM_BUFFER,
                .stageFlags = ShaderStageFlags::VERTEX,
                .binding = binding,
                .flags = DescriptorFlags::NONE,
                .count = 0,
            });
            return api.createDescriptorSetLayout(std::move(dsl));
        };
        auto dslA = makeUboDsl(0);
        auto dslB = makeUboDsl(1);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 2u);
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.dslDriverRefCount, 2);

        // Destroy dslB, evict -> shared handle must stay alive (refCount == 1 from dslA).
        api.destroyDescriptorSetLayout(dslB);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.dslDestroyCalls, 0);

        // Recreate dslB (same key) -> hits cache cleanly with no underflow or extra driver ref.
        dslB = makeUboDsl(1);
        harness.execute();
        EXPECT_EQ(intern.dslDriverRefCount, 2);

        // Destroy both and evict -> both aliased keys retired, 2 matching vkDestroy calls issued.
        api.destroyDescriptorSetLayout(dslA);
        api.destroyDescriptorSetLayout(dslB);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 0u);
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutHandleCount(vkDriver), 0u);
        EXPECT_EQ(intern.dslDriverRefCount, 0);
        EXPECT_EQ(intern.dslDestroyCalls, 2);

        // 2b. YcbcrConversionCache + SamplerCache: two distinct conversions interned onto 1 handle,
        // and two distinct external samplers interned onto 1 handle.
        VkChromaLocation const chromaLoc = harness.platform.supportedChromaLocation();
        VkSamplerYcbcrConversion const conv1 = MetadataCacheTestPeer::getOrCreateYcbcrConversion(
                vkDriver, VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
                VK_SAMPLER_YCBCR_RANGE_ITU_NARROW, chromaLoc);
        VkSamplerYcbcrConversion const conv2 = MetadataCacheTestPeer::getOrCreateYcbcrConversion(
                vkDriver, VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601,
                VK_SAMPLER_YCBCR_RANGE_ITU_FULL, chromaLoc);
        ASSERT_NE(conv1, VK_NULL_HANDLE);
        EXPECT_EQ(conv1, conv2);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 2u);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.ycbcrDriverRefCount, 2);

        VkSampler const samp1 = MetadataCacheTestPeer::getOrCreateExternalSampler(
                vkDriver, conv1, SamplerCompareFunc::L);
        VkSampler const samp2 = MetadataCacheTestPeer::getOrCreateExternalSampler(
                vkDriver, conv2, SamplerCompareFunc::G);
        ASSERT_NE(samp1, VK_NULL_HANDLE);
        EXPECT_EQ(samp1, samp2);
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 2u);
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.samplerDriverRefCount, 2);

        MetadataCacheTestPeer::acquireSampler(vkDriver, samp1);
        MetadataCacheTestPeer::acquireSampler(vkDriver, samp2);
        MetadataCacheTestPeer::releaseSampler(vkDriver, samp2);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerHandleCount(vkDriver), 1u);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.samplerDestroyCalls, 0);
        EXPECT_EQ(intern.ycbcrDestroyCalls, 0);

        MetadataCacheTestPeer::releaseSampler(vkDriver, samp1);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 0u);
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerHandleCount(vkDriver), 0u);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 0u);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrHandleCount(vkDriver), 0u);
        EXPECT_EQ(intern.samplerDriverRefCount, 0);
        EXPECT_EQ(intern.samplerDestroyCalls, 2);
        EXPECT_EQ(intern.ycbcrDriverRefCount, 0);
        EXPECT_EQ(intern.ycbcrDestroyCalls, 2);

        // 2c. PipelineLayoutCache: two distinct pipeline layouts interned onto 1 handle.
        intern.internDsl = false; // distinct DSL handles to produce distinct PipelineLayoutKeys.
        auto plDsl1 = makeUboDsl(2);
        auto plDsl2 = makeUboDsl(3);
        ShaderGenerator gen(kFullscreenVertexShader, kSampleExternalFragmentShader, Backend::VULKAN,
                BackendTest::sIsMobilePlatform);
        auto prog = api.createProgram(gen.getProgram(api));
        harness.execute();

        auto ds1 = api.createDescriptorSet(plDsl1);
        auto ds2 = api.createDescriptorSet(plDsl2);
        harness.execute();
        VkDescriptorSetLayout const vkDsl1 =
                MetadataCacheTestPeer::getDescriptorSetBoundLayout(vkDriver, ds1);
        VkDescriptorSetLayout const vkDsl2 =
                MetadataCacheTestPeer::getDescriptorSetBoundLayout(vkDriver, ds2);
        ASSERT_NE(vkDsl1, vkDsl2);

        VkPipelineLayout const pl1 =
                MetadataCacheTestPeer::getOrCreatePipelineLayout(vkDriver, vkDsl1, prog);
        VkPipelineLayout const pl2 =
                MetadataCacheTestPeer::getOrCreatePipelineLayout(vkDriver, vkDsl2, prog);
        ASSERT_NE(pl1, VK_NULL_HANDLE);
        EXPECT_EQ(pl1, pl2);
        EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 2u);
        EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.plDriverRefCount, 2);

        MetadataCacheTestPeer::acquirePipelineLayout(vkDriver, pl1);
        MetadataCacheTestPeer::acquirePipelineLayout(vkDriver, pl2);
        MetadataCacheTestPeer::releasePipelineLayout(vkDriver, pl2);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutHandleCount(vkDriver), 1u);
        EXPECT_EQ(intern.plDestroyCalls, 0);

        MetadataCacheTestPeer::releasePipelineLayout(vkDriver, pl1);
        api.destroyDescriptorSet(ds1);
        api.destroyDescriptorSet(ds2);
        api.destroyDescriptorSetLayout(plDsl1);
        api.destroyDescriptorSetLayout(plDsl2);
        api.destroyProgram(prog);
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 0u);
        EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutHandleCount(vkDriver), 0u);
        EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 0u);
        EXPECT_EQ(intern.plDriverRefCount, 0);
        EXPECT_EQ(intern.plDestroyCalls, 2);
    }
}

// Part 2F: Verify asyncPrewarmCache (including the external-sampler binding-0 prewarm path) retains
// its VkPipelineLayout, VkDescriptorSetLayouts, external VkSampler, and VkSamplerYcbcrConversion
// until the compiler worker completes, even if EVICT_CACHES and collectGarbage() run meanwhile.
TEST(VulkanMetadataEvictionTest, AsyncPrewarmRetainsPipelineAndDescriptorSetLayouts) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    utils::FeatureFlagManager featureFlags;
    featureFlags.features.backend.vulkan.enable_pipeline_cache_prewarming = true;
    Platform::DriverConfig config;
    config.featureFlagManager = &featureFlags;

    // Declare callback state before the harness so it strictly outlives ServiceThread teardown
    // even if an assertion or timeout exits early.
    std::atomic<bool> prewarmDone{ false };
    StandaloneDriverHarness harness(config);
    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;

    if (!harness.driver->isParallelShaderCompileSupported() ||
            !harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Pipeline cache prewarming or sampled NV12 is not supported on this device.";
    }

    ScopedBlueVkHooks hooks;
    hooks.state.patchUndefinedYcbcrFormat.store(true, std::memory_order_relaxed);
    hooks.state.patchedChromaLocation.store(harness.platform.supportedChromaLocation(),
            std::memory_order_relaxed);
    PrewarmBarrierHook prewarmBarrier;

    // Guarantee the compiler worker and ServiceThread are joined BEFORE prewarmBarrier and hooks
    // are torn down, even on early ASSERT failure or timeout.
    struct WorkerTeardownGuard {
        PrewarmBarrierHook& barrier;
        StandaloneDriverHarness& harness;
        ~WorkerTeardownGuard() {
            barrier.allowContinue();
            harness.shutdown();
        }
    } teardownGuard{ prewarmBarrier, harness };

    // Register an external prewarm format so createProgramR() exercises BOTH the base prewarm job
    // and the external-sampler binding-0 prewarm job (retaining all 4 metadata caches).
    harness.platform.registerPrewarmExternalFormat({
        .externalFormat = 0,
        .ycbcrModelConversion = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
        .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
    });

    {
        Cleanup cleanup(api);
        auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);

        ShaderGenerator gen(kFullscreenVertexShader, kSampleExternalFragmentShader, Backend::VULKAN,
                BackendTest::sIsMobilePlatform);
        Program program = gen.getProgram(api);
        DescriptorSetLayout layoutDesc;
        layoutDesc.descriptors.reserve(1);
        layoutDesc.descriptors.push_back({
            .type = DescriptorType::SAMPLER_EXTERNAL,
            .stageFlags = ShaderStageFlags::FRAGMENT,
            .binding = 0,
            .flags = DescriptorFlags::NONE,
            .count = 0,
        });
        program.descriptorLayout(0, std::move(layoutDesc));
        auto programHandle = cleanup.add(api.createProgram(std::move(program)));
        (void) programHandle;
        harness.execute();

        // Wait until the compiler thread enters vkCreateGraphicsPipelines for the first job.
        // Both base and external-sampler prewarm jobs have already retained their pipeline layouts
        // on the backend thread before returning from createProgramR().
        ASSERT_TRUE(prewarmBarrier.waitUntilEntered(1));

        EXPECT_GE(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 2u);
        EXPECT_GE(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 2u);
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);

        // Aggressive eviction on the backend thread while workers are blocked must NOT destroy
        // any retained pipeline layout, descriptor set layout, external sampler, or conversion.
        api.skipFrame(SkipFrameFlags::EVICT_CACHES);
        harness.execute();
        for (int i = 0; i < 6; ++i) {
            RenderFrame frame(api);
            api.commit(swapChain);
        }
        harness.execute();

        EXPECT_GE(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 2u);
        EXPECT_GE(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 2u);
        EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 1u);
        EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 1u);
        EXPECT_EQ(hooks.state.plDestroys.load(), 0);
        EXPECT_EQ(hooks.state.dslDestroys.load(), 0);
        EXPECT_EQ(hooks.state.samplerDestroys.load(), 0);
        EXPECT_EQ(hooks.state.ycbcrDestroys.load(), 0);

        api.compilePrograms(CompilerPriorityQueue::HIGH, nullptr,
                [](void* user) {
                    static_cast<std::atomic<bool>*>(user)->store(true, std::memory_order_release);
                },
                &prewarmDone);
        harness.execute();
        prewarmBarrier.allowContinue();

        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!prewarmDone.load(std::memory_order_acquire) &&
                std::chrono::steady_clock::now() < deadline) {
            harness.driver->purge();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_TRUE(prewarmDone.load(std::memory_order_acquire));
        EXPECT_EQ(prewarmBarrier.getEnteredCount(), 2);
    }

    // Once the program is destroyed and both prewarm jobs have completed, EVICT_CACHES must drain
    // the deferred prewarm releases and evict all 4 metadata caches to 0.
    harness.flushAndWait();
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();

    EXPECT_EQ(MetadataCacheTestPeer::pipelineLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::descriptorSetLayoutCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::externalSamplerCacheSize(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::ycbcrCacheSize(vkDriver), 0u);
    EXPECT_GE(hooks.state.plDestroys.load(), 2);
    EXPECT_GE(hooks.state.dslDestroys.load(), 2);
    EXPECT_GE(hooks.state.samplerDestroys.load(), 1);
    EXPECT_GE(hooks.state.ycbcrDestroys.load(), 1);
}

// Part 3: Verify VulkanReadPixels pools staging buffers (with 2x slack cap + persistent mapping),
// command buffers (discarding any whose reset fails), and fences; handles back-to-back in-flight
// readbacks; does not evict on tick() or KEEP_CACHES; evicts on frame TTL and
// skipFrame(EVICT_CACHES); and restores the right layout for non-zero (level, layer) readbacks.
TEST(VulkanMetadataEvictionTest, ReadPixelsPoolingEvictionAndMipLayerLayoutRestore) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;
    Cleanup cleanup(api);

    auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    auto colorTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    // Warm up the frame machinery so counters below isolate VulkanReadPixels.
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 1.0, 0.0, 0.0, 1.0 }));
        api.endRenderPass();
        api.commit(swapChain);
    }
    harness.flushAndWait();

    ScopedBlueVkHooks hooks;

    // 1. Steady-state reuse across 5 sequential readbacks: buffer, cmdbuf, and fence are created
    // once on the first readback and reused (identical Vulkan handles) on calls 2..5 with zero
    // per-call vkMapMemory/vkUnmapMemory.
    VkBuffer firstBuf = VK_NULL_HANDLE;
    VkCommandBuffer firstCmdBuf = VK_NULL_HANDLE;
    VkFence firstFence = VK_NULL_HANDLE;
    for (int i = 0; i < 5; ++i) {
        std::vector<uint8_t> pixels;
        bool done = false;
        double const green = (i % 2 == 0) ? 1.0 : 0.0;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, green, 1.0, 1.0 }));
            api.endRenderPass();
            queueReadback(api, rt, kSize, pixels, done);
            api.commit(swapChain);
        }
        harness.flushAndWait();
        ASSERT_TRUE(done);
        EXPECT_EQ(pixels[0], 0u);
        EXPECT_EQ(pixels[1], (i % 2 == 0) ? 255u : 0u);
        EXPECT_EQ(pixels[2], 255u);
        EXPECT_EQ(pixels[3], 255u);

        if (i == 0) {
            firstBuf = MetadataCacheTestPeer::readPixelsFirstFreeBuffer(vkDriver);
            firstCmdBuf = MetadataCacheTestPeer::readPixelsFirstFreeCmdBuffer(vkDriver);
            firstFence = MetadataCacheTestPeer::readPixelsFirstFreeFence(vkDriver);
            ASSERT_NE(firstBuf, VK_NULL_HANDLE);
            ASSERT_NE(firstCmdBuf, VK_NULL_HANDLE);
            ASSERT_NE(firstFence, VK_NULL_HANDLE);
        } else {
            EXPECT_EQ(MetadataCacheTestPeer::readPixelsFirstFreeBuffer(vkDriver), firstBuf);
            EXPECT_EQ(MetadataCacheTestPeer::readPixelsFirstFreeCmdBuffer(vkDriver), firstCmdBuf);
            EXPECT_EQ(MetadataCacheTestPeer::readPixelsFirstFreeFence(vkDriver), firstFence);
        }
    }

    EXPECT_EQ(MetadataCacheTestPeer::readPixelsInFlightCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeCmdBufferCount(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeFenceCount(vkDriver), 1u);
    EXPECT_EQ(hooks.state.cmdBufAllocs.load(), 1);
    EXPECT_EQ(hooks.state.fenceCreates.load(), 1);
    EXPECT_EQ(hooks.state.mapCalls.load(), 0);
    EXPECT_EQ(hooks.state.unmapCalls.load(), 0);

    // 1b. If vkResetCommandBuffer fails on a pooled command buffer, it must be freed and replaced
    // cleanly so the readback still succeeds.
    {
        int const prevAllocs = hooks.state.cmdBufAllocs.load();
        int const prevFrees = hooks.state.cmdBufFrees.load();
        hooks.state.failNextResetCmdBuf.store(true, std::memory_order_relaxed);
        std::vector<uint8_t> pixels;
        bool done = false;
        queueReadback(api, rt, kSize, pixels, done);
        harness.flushAndWait();
        ASSERT_TRUE(done);
        EXPECT_EQ(pixels[2], 255u);
        EXPECT_EQ(hooks.state.cmdBufFrees.load(), prevFrees + 1);
        EXPECT_EQ(hooks.state.cmdBufAllocs.load(), prevAllocs + 1);
        EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeCmdBufferCount(vkDriver), 1u);
    }

    // 2. High-frequency tick() and skipFrame(KEEP_CACHES) must NOT evict idle readback pools.
    for (int i = 0; i < 20; ++i) {
        api.tick();
    }
    api.skipFrame(SkipFrameFlags::KEEP_CACHES);
    harness.execute();
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeCmdBufferCount(vkDriver), 1u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeFenceCount(vkDriver), 1u);

    // 3. Back-to-back in-flight readbacks (3 distinct colors without waiting in between).
    std::vector<uint8_t> pxR, pxG, pxB;
    bool doneR = false, doneG = false, doneB = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass(kSize, { 1.0, 0.0, 0.0, 1.0 }));
        api.endRenderPass();
        queueReadback(api, rt, kSize, pxR, doneR);

        api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 1.0, 0.0, 1.0 }));
        api.endRenderPass();
        queueReadback(api, rt, kSize, pxG, doneG);

        api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 0.0, 1.0, 1.0 }));
        api.endRenderPass();
        queueReadback(api, rt, kSize, pxB, doneB);

        api.commit(swapChain);
    }
    harness.flushAndWait();
    ASSERT_TRUE(doneR && doneG && doneB);
    EXPECT_EQ(pxR[0], 255u);
    EXPECT_EQ(pxR[1], 0u);
    EXPECT_EQ(pxG[0], 0u);
    EXPECT_EQ(pxG[1], 255u);
    EXPECT_EQ(pxB[2], 255u);
    EXPECT_EQ(hooks.state.mapCalls.load(), 0);
    EXPECT_EQ(hooks.state.unmapCalls.load(), 0);
    size_t const buffersBeforeSmall = MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver);
    EXPECT_GE(buffersBeforeSmall, 1u);

    // 4. 2x slack cap: a 16x16 readback (1024 B) is < 1/2 of 64x64 (16384 B) and must allocate
    // its own staging buffer rather than pinning the 64x64 buffer.
    std::vector<uint8_t> pxSmall;
    bool doneSmall = false;
    queueReadback(api, rt, 16, pxSmall, doneSmall);
    harness.flushAndWait();
    ASSERT_TRUE(doneSmall);
    EXPECT_EQ(pxSmall[2], 255u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver), buffersBeforeSmall + 1);
    EXPECT_EQ(hooks.state.mapCalls.load(), 0);
    EXPECT_EQ(hooks.state.unmapCalls.load(), 0);

    // 5. skipFrame(EVICT_CACHES) must immediately destroy all idle pooled readback objects.
    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeCmdBufferCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeFenceCount(vkDriver), 0u);

    // 6. Frame-based TTL eviction via collectGarbage() (endFrame).
    std::vector<uint8_t> pxTtl;
    bool doneTtl = false;
    queueReadback(api, rt, 16, pxTtl, doneTtl);
    harness.flushAndWait();
    ASSERT_TRUE(doneTtl);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver), 1u);

    for (uint32_t i = 0; i <= VulkanReadPixels::TIME_BEFORE_EVICTION + 1; ++i) {
        RenderFrame frame(api);
        api.commit(swapChain);
    }
    harness.flushAndWait();
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeBufferCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeCmdBufferCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::readPixelsFreeFenceCount(vkDriver), 0u);

    // 7. Non-zero (level, layer) layout preservation: reading (level=1, layer=2) of a 3-level,
    // 3-layer 2D array texture must restore (layer=2, level=1)'s layout, NOT (layer=1, level=2)'s.
    auto arrayTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D_ARRAY, /*levels=*/3,
            TextureFormat::RGBA8, 1, 32, 32, /*depth/layers=*/3,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto mipLayerRt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, 16, 16, 1, 1,
            {{ arrayTex, /*level=*/1, /*layer=*/2 }}, {}, {}));
    {
        RenderFrame frame(api);
        api.beginRenderPass(mipLayerRt, makeClearPass(16, { 0.0, 1.0, 0.0, 1.0 }));
        api.endRenderPass();
        api.commit(swapChain);
    }
    harness.flushAndWait();

    VulkanLayout const expectedLayout =
            MetadataCacheTestPeer::getTextureLayout(vkDriver, arrayTex, /*layer=*/2, /*level=*/1);
    ASSERT_NE(expectedLayout, VulkanLayout::UNDEFINED);
    MetadataCacheTestPeer::setTextureLayout(vkDriver, arrayTex, /*layer=*/1, /*level=*/2,
            VulkanLayout::TRANSFER_DST);
    ASSERT_NE(expectedLayout, VulkanLayout::TRANSFER_DST);

    std::vector<uint8_t> mipLayerPixels(16 * 16 * 4, 0);
    bool mipLayerDone = false;
    PixelBufferDescriptor mipLayerPbd(mipLayerPixels.data(), mipLayerPixels.size(),
            PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
            &mipLayerDone);
    api.readTexture(arrayTex, /*level=*/1, /*layer=*/2, 0, 0, 16, 16, std::move(mipLayerPbd));
    harness.flushAndWait();

    ASSERT_TRUE(mipLayerDone);
    EXPECT_EQ(mipLayerPixels[0], 0u);
    EXPECT_EQ(mipLayerPixels[1], 255u);
    EXPECT_EQ(mipLayerPixels[2], 0u);
    EXPECT_EQ(mipLayerPixels[3], 255u);
    EXPECT_EQ(MetadataCacheTestPeer::getTextureLayout(vkDriver, arrayTex, /*layer=*/2, /*level=*/1),
            expectedLayout);
}

// Part 4: Verify software-YUV staging works via VulkanStagePool without allocating any per-texture
// stagingBuffer/stagingMemory, preserves 4-byte alignment, handles consecutive rapid frame updates
// without corruption, falls back gracefully when a custom platform omits staging dimensions, and
// bounds/evicts large staging allocations cleanly.
TEST(VulkanMetadataEvictionTest, SoftwareYuvStagingUsesStagePoolAndHandlesRapidUpdates) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    StandaloneDriverHarness harness;
    if (!harness.platform.supportsNv12Sampled()) {
        GTEST_SKIP() << "Physical device does not support sampled NV12 format.";
    }

    auto& api = *harness.api;
    auto& vkDriver = *harness.vkDriver;
    Cleanup cleanup(api);

    auto swapChain = cleanup.add(api.createSwapChainHeadless(kSize, kSize, 0));
    api.makeCurrent(swapChain, swapChain);

    TrianglePrimitive triangle(api);
    SamplerInterfaceBlock::SamplerInfo const externalSamplerInfo{
        "backend_test", "test_tex", 0,
        SamplerType::SAMPLER_EXTERNAL, SamplerFormat::FLOAT, Precision::HIGH, false
    };
    Shader externalShader(api, cleanup, ShaderConfig{
        .vertexShader = kFullscreenVertexShader,
        .fragmentShader = kSampleExternalFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_EXTERNAL, externalSamplerInfo }},
    });

    PipelineState ps = {};
    ps.rasterState.colorWrite = true;
    ps.rasterState.depthWrite = false;
    ps.rasterState.depthFunc = RasterState::DepthFunc::A;
    ps.rasterState.culling = CullingMode::NONE;
    externalShader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    auto colorTex = cleanup.add(api.createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, kSize, kSize, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
    auto rt = cleanup.add(api.createRenderTarget(TargetBufferFlags::COLOR0, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, {}));

    // A custom platform that sets isStagingRequired without populating stagingBufferSize or
    // stagingBuffer must fall back gracefully to a normal external texture instead of aborting.
    FakeYuvDesc noDimsDesc = {};
    noDimsDesc.isStagingRequired = true;
    noDimsDesc.omitStagingDimensions = true;
    auto nonStagingTex = cleanup.add(api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, noDimsDesc.width, noDimsDesc.height, TextureUsage::SAMPLEABLE,
            harness.platform.createExternalImageHandle(noDimsDesc)));
    harness.flushAndWait();
    EXPECT_FALSE(MetadataCacheTestPeer::isTextureYUVStaging(vkDriver, nonStagingTex));

    // Use a large (> 1 MiB) NV12 frame (1280x720 -> 1.38 MiB) to exercise VulkanStagePool's large
    // stage reuse and eviction.
    FakeYuvDesc largeDesc = {};
    largeDesc.width = 1280;
    largeDesc.height = 720;
    largeDesc.yValue = 235;
    largeDesc.uValue = 128;
    largeDesc.vValue = 128;
    largeDesc.isStagingRequired = true;

    Platform::ExternalImageHandle const largeHandle =
            harness.platform.createExternalImageHandle(largeDesc);
    auto const* mutableImage = static_cast<FakeYuvExternalImage const*>(largeHandle.get());

    auto yuvTex = cleanup.add(api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
            TextureFormat::RGBA8, largeDesc.width, largeDesc.height, TextureUsage::SAMPLEABLE,
            largeHandle));
    harness.flushAndWait();

    // Must be recognized as a SW-YUV staging texture even with null stagingBuffer/stagingMemory.
    EXPECT_TRUE(MetadataCacheTestPeer::isTextureYUVStaging(vkDriver, yuvTex));

    DescriptorSetHandle const ds = externalShader.createDescriptorSet(api);

    // Feed 3 consecutive distinct luma frames (bright -> dark -> bright) without stalling between
    // frames; each update acquires a distinct transient segment from VulkanStagePool so earlier
    // in-flight GPU copies are never overwritten.
    uint8_t const frameLuma[3] = { 235, 16, 235 };
    std::vector<uint8_t> framePixels[3];
    bool frameDone[3] = { false, false, false };

    for (int f = 0; f < 3; ++f) {
        FakeYuvDesc frameDesc = largeDesc;
        frameDesc.yValue = frameLuma[f];
        auto frameTex = cleanup.add(api.createTextureExternalImage2(SamplerType::SAMPLER_EXTERNAL,
                TextureFormat::RGBA8, frameDesc.width, frameDesc.height, TextureUsage::SAMPLEABLE,
                harness.platform.createExternalImageHandle(frameDesc)));

        RenderFrame frame(api);
        api.updateDescriptorSetTexture(ds, 0, frameTex, SamplerParams{});
        api.beginRenderPass(rt, makeClearPass(kSize, { 0.0, 0.0, 0.0, 1.0 }));
        api.bindDescriptorSet(ds, 0, {});
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(api, rt, kSize, framePixels[f], frameDone[f]);
        api.commit(swapChain);
    }
    harness.flushAndWait();

    EXPECT_FALSE(harness.platform.sawMisalignedDst.load());
    EXPECT_GE(harness.platform.copyCalls.load(), 3);
    for (int f = 0; f < 3; ++f) {
        ASSERT_TRUE(frameDone[f]);
        uint8_t const r = framePixels[f][(kSize / 2 * kSize + kSize / 2) * 4 + 0];
        if (frameLuma[f] > 128) {
            EXPECT_GT(r, 200u) << "frame " << f;
        } else {
            EXPECT_LT(r, 40u) << "frame " << f;
        }
    }

    // Re-updating the same texture across multiple steady-state frames must reuse the large stage
    // rather than growing unboundedly, and skipFrame(EVICT_CACHES) must evict mFreeLargeStages.
    for (int i = 0; i < 4; ++i) {
        mutableImage->desc.yValue = (i % 2 == 0) ? 235 : 16;
        RenderFrame frame(api);
        api.updateDescriptorSetTexture(ds, 0, yuvTex, SamplerParams{});
        api.commit(swapChain);
        harness.flushAndWait();
    }
    EXPECT_LE(MetadataCacheTestPeer::stagePoolFreeLargeStageCount(vkDriver), 3u);

    api.skipFrame(SkipFrameFlags::EVICT_CACHES);
    harness.execute();
    EXPECT_EQ(MetadataCacheTestPeer::stagePoolFreeLargeStageCount(vkDriver), 0u);
    EXPECT_EQ(MetadataCacheTestPeer::stagePoolStageCount(vkDriver), 0u);
}

// Part 5: Deterministic differential test for HandleRefTable covering handle == 0 rejection,
// growth/rehashing, hash collisions, wrap-around, backward-shift erase, and in-flight age gating.
TEST(VulkanMetadataEvictionTest, HandleRefTableBackwardShiftEraseAndCollisions) {
    fvkutils::CommandBufferAgeCounter ageCounter;
    fvkutils::HandleRefTable table;

    // Handle 0 (VK_NULL_HANDLE) must never match empty sentinel slots even on direct slow calls.
    table.registerHandle(0);
    table.acquire(0);
    table.release(0);
    EXPECT_FALSE(table.markInFlightSlow(0, ageCounter, 1));
    EXPECT_EQ(table.size(), 0u);

    struct RefEntry {
        uint32_t refCount = 0;
        uint64_t lastUsedFrame = 0;
        std::vector<uint64_t> activeAges;
    };

    for (uint64_t seed = 1; seed <= 16; ++seed) {
        fvkutils::HandleRefTable dut;
        fvkutils::CommandBufferAgeCounter counter;
        std::unordered_map<uint64_t, RefEntry> ref;
        std::vector<uint64_t> liveAges;
        uint64_t frame = 0;
        uint64_t rng = seed * 0x9e3779b97f4a7c15ULL;
        auto nextRand = [&rng]() noexcept -> uint64_t {
            rng ^= rng >> 12;
            rng ^= rng << 25;
            rng ^= rng >> 27;
            return rng * 0x2545f4914f6cdd1dULL;
        };

        auto isAgeInFlight = [&](std::vector<uint64_t> const& ages) {
            for (uint64_t a: ages) {
                for (uint64_t live: liveAges) {
                    if (a == live) {
                        return true;
                    }
                }
            }
            return false;
        };

        constexpr uint32_t kTtl = 3;
        for (int step = 0; step < 1500; ++step) {
            uint64_t const op = nextRand() % 100;
            // Pool of 96 distinct non-zero handle values forces multiple growths (16->32->64->128),
            // probe collisions, and wrap-around across table boundaries.
            uint64_t const h = (nextRand() % 96) + 1;

            if (op < 28) {
                // Register new or aliased handle.
                dut.registerHandle(h);
                auto [it, inserted] = ref.emplace(h, RefEntry{ 0, frame, {} });
                it->second.lastUsedFrame = frame;
            } else if (op < 44) {
                auto it = ref.find(h);
                if (it != ref.end()) {
                    dut.touch(h);
                    it->second.lastUsedFrame = frame;
                }
            } else if (op < 60) {
                dut.acquire(h);
                if (auto it = ref.find(h); it != ref.end()) {
                    ++it->second.refCount;
                    it->second.lastUsedFrame = frame;
                }
            } else if (op < 76) {
                auto it = ref.find(h);
                if (it != ref.end() && it->second.refCount > 0) {
                    dut.release(h);
                    --it->second.refCount;
                    it->second.lastUsedFrame = frame;
                }
            } else if (op < 84) {
                if (liveAges.size() < 8) {
                    uint64_t const age = counter.count();
                    liveAges.push_back(age);
                }
                if (!liveAges.empty()) {
                    uint64_t const age = liveAges[nextRand() % liveAges.size()];
                    dut.markInFlight(h, counter, age);
                    if (auto it = ref.find(h); it != ref.end()) {
                        it->second.activeAges.push_back(age);
                        it->second.lastUsedFrame = frame;
                    }
                }
            } else if (op < 90) {
                if (!liveAges.empty()) {
                    size_t const idx = nextRand() % liveAges.size();
                    counter.release(liveAges[idx]);
                    liveAges.erase(liveAges.begin() + idx);
                }
            } else {
                bool const checkFrameAge = (op < 97);
                if (checkFrameAge) {
                    ++frame;
                }
                std::vector<uint64_t> actual;
                dut.collectEvictable(kTtl, checkFrameAge, &counter, actual);

                std::vector<uint64_t> expected;
                if (!checkFrameAge || frame > kTtl) {
                    uint64_t const evictionTime = checkFrameAge ? (frame - kTtl) : 0;
                    for (auto it = ref.begin(); it != ref.end();) {
                        bool const expired = !checkFrameAge || it->second.lastUsedFrame < evictionTime;
                        if (it->second.refCount == 0 && expired &&
                                !isAgeInFlight(it->second.activeAges)) {
                            expected.push_back(it->first);
                            it = ref.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                ASSERT_EQ(actual.size(), expected.size()) << "seed=" << seed << " step=" << step;
                for (uint64_t e: expected) {
                    EXPECT_TRUE(fvkutils::HandleRefTable::contains(actual, e))
                            << "missing evicted handle " << e << " seed=" << seed << " step=" << step;
                }
            }
            ASSERT_EQ(dut.size(), ref.size()) << "seed=" << seed << " step=" << step;
        }

        // Release all remaining refs and ages, then verify evictAll drains every remaining entry.
        for (uint64_t age: liveAges) {
            counter.release(age);
        }
        liveAges.clear();
        for (auto& [h, entry]: ref) {
            while (entry.refCount > 0) {
                dut.release(h);
                --entry.refCount;
            }
        }
        std::vector<uint64_t> drained;
        dut.collectEvictable(kTtl, /*checkFrameAge=*/false, &counter, drained);
        ASSERT_EQ(drained.size(), ref.size()) << "seed=" << seed;
        EXPECT_EQ(dut.size(), 0u) << "seed=" << seed;
    }
}

} // namespace test
