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

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/VulkanDescriptorSetCache.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanExternalImageManager.h"
#include "vulkan/VulkanHandles.h"
#include "vulkan/VulkanStreamedImageManager.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/BufferDescriptor.h>
#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>

#include <bluevk/BlueVK.h>

#include <math/vec4.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;
using namespace filament::math;

static_assert(sizeof(VulkanDescriptorSet) <= 160,
        "VulkanDescriptorSet must fit in HandleAllocatorVK's 160-byte bucket");

struct VulkanDescriptorRetentionTestPeer {
    static fvkmemory::resource_ptr<VulkanDescriptorSet> getSet(
            VulkanDriver& driver, DescriptorSetHandle dsh) {
        return fvkmemory::resource_ptr<VulkanDescriptorSet>::cast(
                &driver.mResourceManager, dsh);
    }

    static fvkmemory::resource_ptr<VulkanBufferObject> getBuffer(
            VulkanDriver& driver, BufferObjectHandle boh) {
        return fvkmemory::resource_ptr<VulkanBufferObject>::cast(
                &driver.mResourceManager, boh);
    }

    static fvkmemory::resource_ptr<VulkanTexture> getTexture(
            VulkanDriver& driver, TextureHandle th) {
        return fvkmemory::resource_ptr<VulkanTexture>::cast(
                &driver.mResourceManager, th);
    }

    static fvkmemory::resource_ptr<VulkanStream> getStream(
            VulkanDriver& driver, Handle<HwStream> sh) {
        return fvkmemory::resource_ptr<VulkanStream>::cast(
                &driver.mResourceManager, sh);
    }

    static size_t resourceSlotCount(VulkanDescriptorSet const& set) noexcept {
        return set.mResources.size();
    }

    static utils::bitset64 uboMask(VulkanDescriptorSet const& set) noexcept {
        return set.mUboMask;
    }

    static utils::bitset64 boundMask(VulkanDescriptorSet const& set) noexcept {
        return set.mBoundMask;
    }

    static size_t internalSetCount(VulkanDescriptorSet const& set) noexcept {
        return set.mSets.size();
    }

    static size_t currentSetIndex(VulkanDescriptorSet const& set) noexcept {
        return set.mCurrentSetIndex;
    }

    static size_t totalRetainedResourceCount(VulkanDescriptorSet const& set) noexcept {
        size_t total = 0;
        for (auto const& entry: set.mSets) {
            total += entry.retainedResources.size();
        }
        return total;
    }

    static size_t nonNullInternalSetCount(VulkanDescriptorSet const& set) noexcept {
        size_t count = 0;
        for (auto const& entry: set.mSets) {
            if (entry.vkSet != VK_NULL_HANDLE) {
                ++count;
            }
        }
        return count;
    }

    static size_t streamedBindingCount(VulkanDriver const& driver) noexcept {
        return driver.mStreamedImageManager.mStreamedTexturesBindings.size();
    }

    static size_t streamedBindingCountForSet(
            VulkanDriver const& driver, fvkmemory::resource_ptr<VulkanDescriptorSet> const& set,
            uint8_t binding) noexcept {
        size_t count = 0;
        for (auto const& entry: driver.mStreamedImageManager.mStreamedTexturesBindings) {
            if (entry.set == set && entry.binding == binding) {
                ++count;
            }
        }
        return count;
    }

    static size_t streamedBindingCountForStream(
            VulkanDriver const& driver, fvkmemory::resource_ptr<VulkanStream> const& stream) noexcept {
        size_t count = 0;
        for (auto const& entry: driver.mStreamedImageManager.mStreamedTexturesBindings) {
            if (entry.image && entry.image->getStream() == stream) {
                ++count;
            }
        }
        return count;
    }

    static size_t streamedTextureCacheSize(VulkanDriver const& driver) noexcept {
        return driver.mStreamedImageManager.mStreamTextures.size();
    }

    static size_t streamedTextureCacheSizeForStream(
            VulkanDriver const& driver, fvkmemory::resource_ptr<VulkanStream> const& stream) noexcept {
        auto const id = stream.id();
        size_t count = 0;
        for (auto const& entry: driver.mStreamedImageManager.mStreamTextures) {
            if (entry.stream == id) {
                ++count;
            }
        }
        return count;
    }

    static bool isStreamTextureCached(
            VulkanDriver const& driver, fvkmemory::resource_ptr<VulkanStream> const& stream,
            void* ahb) noexcept {
        auto const id = stream.id();
        for (auto const& entry: driver.mStreamedImageManager.mStreamTextures) {
            if (entry.matches(id, ahb)) {
                return true;
            }
        }
        return false;
    }

    static void pushStreamImage(VulkanDriver& driver,
            fvkmemory::resource_ptr<VulkanStream> stream, void* ahb,
            fvkmemory::resource_ptr<VulkanTexture> tex) {
        driver.mStreamedImageManager.pushImage(std::move(stream), ahb, std::move(tex));
    }

    static fvkmemory::resource_ptr<VulkanTexture> getStreamImage(VulkanDriver& driver,
            fvkmemory::resource_ptr<VulkanStream> stream, void* ahb) {
        return driver.mStreamedImageManager.getTexture(std::move(stream), ahb);
    }

    static size_t externalBindingCount(VulkanDriver const& driver) noexcept {
        return driver.mExternalImageManager.mSetBindings.size();
    }

    static void seedEmptyRetiredSetsBeforeCurrent(VulkanDescriptorSet& set, size_t emptyCount) {
        std::vector<VulkanDescriptorSet::InternalVkSet> entries;
        entries.reserve(emptyCount + 1);
        for (size_t i = 0; i < emptyCount; ++i) {
            entries.push_back({
                .vkSet = VK_NULL_HANDLE,
                .onRecycleFn = [](VulkanDescriptorSet*) {},
            });
        }
        entries.push_back(std::move(set.mSets[set.mCurrentSetIndex]));
        set.mCurrentSetIndex = emptyCount;
        set.mSets = std::move(entries);
    }

    static void recycleCompletedRetiredSets(VulkanDriver const& driver, VulkanDescriptorSet& set) {
        set.recycleCompletedRetiredSets(driver.mCommands.getAgeCounter());
    }

    static void bindExternalTexture(VulkanDriver& driver,
            fvkmemory::resource_ptr<VulkanDescriptorSet> set, uint8_t binding,
            fvkmemory::resource_ptr<VulkanTexture> tex, SamplerParams params) {
        driver.mExternalImageManager.bindExternallySampledTexture(
                std::move(set), binding, std::move(tex), params);
        driver.mAppState.hasBoundExternalImages = true;
    }

    static std::pair<TextureHandle, fvkmemory::resource_ptr<VulkanTexture>>
    createYcbcrExternalTexture(VulkanDriver& driver) {
        VkFormat const format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        VulkanPlatform::ExternalImageMetadata metadata = {};
        metadata.format = format;
        metadata.ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
        metadata.ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
        metadata.xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
        metadata.yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
        VkSamplerYcbcrConversion const conversion =
                driver.mExternalImageManager.getVkSamplerYcbcrConversion(metadata);
        if (conversion == VK_NULL_HANDLE) {
            return {};
        }

        VkDevice const device = driver.mPlatform->getDevice();
        VkImageCreateInfo imageInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = { 2, 2, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkImage image = VK_NULL_HANDLE;
        if (bluevk::vkCreateImage(device, &imageInfo, nullptr, &image) != VK_SUCCESS) {
            return {};
        }
        VkMemoryRequirements memReqs = {};
        bluevk::vkGetImageMemoryRequirements(device, image, &memReqs);
        VkPhysicalDeviceMemoryProperties memProps = {};
        bluevk::vkGetPhysicalDeviceMemoryProperties(
                driver.mPlatform->getPhysicalDevice(), &memProps);
        uint32_t memType = UINT32_MAX;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((memReqs.memoryTypeBits & (1u << i)) != 0) {
                memType = i;
                break;
            }
        }
        if (memType == UINT32_MAX) {
            bluevk::vkDestroyImage(device, image, nullptr);
            return {};
        }
        VkMemoryAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = memReqs.size,
            .memoryTypeIndex = memType,
        };
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (bluevk::vkAllocateMemory(device, &allocInfo, nullptr, &memory) != VK_SUCCESS) {
            bluevk::vkDestroyImage(device, image, nullptr);
            return {};
        }
        bluevk::vkBindImageMemory(device, image, memory, 0);

        auto handle = driver.mResourceManager.allocHandle<VulkanTexture>();
        auto tex = fvkmemory::resource_ptr<VulkanTexture>::make(&driver.mResourceManager, handle,
                driver.mContext, device, driver.mAllocator, &driver.mResourceManager,
                &driver.mCommands, image, memory, format, conversion,
                VK_NULL_HANDLE, VK_NULL_HANDLE, Platform::ExternalImageHandle(),
                uint8_t(1), uint8_t(1), uint32_t(2), uint32_t(2), uint32_t(1),
                TextureUsage::SAMPLEABLE, driver.mStagePool);
        return { handle, std::move(tex) };
    }

    static void onStreamAcquireImage(VulkanDriver& driver,
            fvkmemory::resource_ptr<VulkanTexture> image,
            fvkmemory::resource_ptr<VulkanStream> stream) {
        driver.mStreamedImageManager.onStreamAcquireImage(std::move(image), std::move(stream));
    }

    static void updateSetAndLayout(VulkanDriver& driver,
            fvkmemory::resource_ptr<VulkanDescriptorSet> set) {
        driver.mExternalImageManager.updateSetAndLayout(std::move(set));
    }
};

namespace {

using Peer = VulkanDescriptorRetentionTestPeer;

constexpr uint32_t kSize = 16;

std::string const kFullscreenVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.0, 1.0);
}
)");

std::string const kColorUboAndSamplerFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 color;
} params;
layout(set = 0, binding = 1) uniform sampler2D test_tex;
void main() {
    fragColor = params.color * texelFetch(test_tex, ivec2(0, 0), 0);
}
)");

std::string const kSampleWrapFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = texture(test_tex, vec2(1.25, 0.5));
}
)");

std::string const kSampleOriginFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    fragColor = texelFetch(test_tex, ivec2(0, 0), 0);
}
)");

std::string const kColorUboOnlyFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0, std140) uniform Params {
    vec4 color;
} params;
void main() {
    fragColor = params.color;
}
)");

struct ColorParams {
    float4 color;
};

std::atomic<uint32_t> gEmptyUpdateDescriptorSetsCalls{ 0 };
std::atomic<uint32_t> gCopyDescriptorSetCalls{ 0 };
std::atomic<uint32_t> gWriteDescriptorSetCalls{ 0 };
uint32_t gLastCopiedBinding = UINT32_MAX;
uint64_t gCopiedBindingMask = 0;
VkDescriptorSet gLastWriteDstSet = VK_NULL_HANDLE;
PFN_vkUpdateDescriptorSets gOrigUpdateDescriptorSets = nullptr;

VKAPI_ATTR void VKAPI_CALL hookedUpdateDescriptorSets(VkDevice device,
        uint32_t descriptorWriteCount, VkWriteDescriptorSet const* pDescriptorWrites,
        uint32_t descriptorCopyCount, VkCopyDescriptorSet const* pDescriptorCopies) {
    if (descriptorWriteCount == 0 && descriptorCopyCount == 0) {
        gEmptyUpdateDescriptorSetsCalls.fetch_add(1, std::memory_order_relaxed);
    }
    gCopyDescriptorSetCalls.fetch_add(descriptorCopyCount, std::memory_order_relaxed);
    gWriteDescriptorSetCalls.fetch_add(descriptorWriteCount, std::memory_order_relaxed);
    for (uint32_t i = 0; i < descriptorCopyCount; ++i) {
        gLastCopiedBinding = pDescriptorCopies[i].dstBinding;
        if (pDescriptorCopies[i].dstBinding < 64) {
            gCopiedBindingMask |= (uint64_t(1) << pDescriptorCopies[i].dstBinding);
        }
    }
    for (uint32_t i = 0; i < descriptorWriteCount; ++i) {
        gLastWriteDstSet = pDescriptorWrites[i].dstSet;
    }
    gOrigUpdateDescriptorSets(device, descriptorWriteCount, pDescriptorWrites,
            descriptorCopyCount, pDescriptorCopies);
}

void resetDescriptorHookCounters() {
    gEmptyUpdateDescriptorSetsCalls.store(0, std::memory_order_relaxed);
    gCopyDescriptorSetCalls.store(0, std::memory_order_relaxed);
    gWriteDescriptorSetCalls.store(0, std::memory_order_relaxed);
    gLastCopiedBinding = UINT32_MAX;
    gCopiedBindingMask = 0;
    gLastWriteDstSet = VK_NULL_HANDLE;
}

class VulkanDescriptorSetRetentionTest : public BackendTest {
protected:
    VulkanDriver& vkDriver() {
        return static_cast<VulkanDriver&>(getDriver());
    }

    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    Handle<HwTexture> createColorTexture(TextureUsage usage =
            TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE) {
        return addCleanup(getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, 4, 4, 1, usage));
    }

    Handle<HwTexture> createOwnedColorTexture() {
        return getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, 4, 4, 1, TextureUsage::SAMPLEABLE);
    }

    Handle<HwBufferObject> createOwnedUbo() {
        return getDriverApi().createBufferObject(
                sizeof(ColorParams), BufferObjectBinding::UNIFORM, BufferUsage::DYNAMIC);
    }

    void uploadUboColor(Handle<HwBufferObject> bo, float4 color) {
        auto* data = static_cast<ColorParams*>(std::malloc(sizeof(ColorParams)));
        ASSERT_NE(data, nullptr);
        data->color = color;
        BufferDescriptor desc(data, sizeof(ColorParams),
                [](void* buf, size_t, void*) { std::free(buf); }, nullptr);
        getDriverApi().updateBufferObject(bo, std::move(desc), 0);
    }

    void uploadSolidColor(Handle<HwTexture> tex, uint32_t width, uint32_t height,
            uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        size_t const size = width * height * 4;
        auto* data = static_cast<uint8_t*>(std::malloc(size));
        ASSERT_NE(data, nullptr);
        for (size_t i = 0; i < size; i += 4) {
            data[i + 0] = r;
            data[i + 1] = g;
            data[i + 2] = b;
            data[i + 3] = a;
        }
        PixelBufferDescriptor desc(data, size, PixelDataFormat::RGBA, PixelDataType::UBYTE,
                [](void* buf, size_t, void*) { std::free(buf); }, nullptr);
        getDriverApi().update3DImage(tex, 0, 0, 0, 0, width, height, 1, std::move(desc));
    }

    Handle<HwTexture> createUploadableColorTexture(uint32_t w = 4, uint32_t h = 4) {
        return getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1,
                w, h, 1, TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE);
    }

    Handle<HwRenderTarget> createOffscreenRt(Handle<HwTexture>& outColor) {
        outColor = addCleanup(getDriverApi().createTexture(SamplerType::SAMPLER_2D, 1,
                TextureFormat::RGBA8, 1, kSize, kSize, 1,
                TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC));
        return addCleanup(getDriverApi().createRenderTarget(
                TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ outColor }}, {}, {}));
    }

    static RenderPassParams makeClearPass() {
        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR0;
        params.flags.discardStart = TargetBufferFlags::COLOR0;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        params.clearColor = { 0.0, 0.0, 0.0, 1.0 };
        params.viewport = { 0, 0, kSize, kSize };
        return params;
    }

    void queueReadback(Handle<HwRenderTarget> rt, std::vector<uint8_t>& pixels, bool& readDone) {
        pixels.assign(kSize * kSize * 4, 0);
        readDone = false;
        PixelBufferDescriptor desc(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    *static_cast<bool*>(user) = true;
                },
                &readDone);
        getDriverApi().readPixels(rt, 0, 0, kSize, kSize, std::move(desc));
    }
};

// Updates the same UBO and sampler bindings more than 200 times (past the old 128-bit mUboMask
// limit) on one VulkanDescriptorSet and verifies slot-indexed storage, accurate bitmasks, and
// prompt destruction of replaced resources.
TEST_F(VulkanDescriptorSetRetentionTest, RepeatedIdleUpdatesAreSlotIndexedAndReleaseOld) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    DescriptorSetLayout layout;
    layout.descriptors.reserve(3);
    layout.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 0,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 1,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 63,
    });

    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    executeCommands();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);

    auto firstUbo = createOwnedUbo();
    auto firstTex = createOwnedColorTexture();
    executeCommands();
    auto firstUboPtr = Peer::getBuffer(driver, firstUbo);
    auto firstTexPtr = Peer::getTexture(driver, firstTex);

    api.updateDescriptorSetBuffer(ds, 0, firstUbo, 0, sizeof(ColorParams));
    api.updateDescriptorSetTexture(ds, 1, firstTex, {});
    api.destroyBufferObject(firstUbo);
    api.destroyTexture(firstTex);
    flushAndWait();

    // Still bound on the descriptor set plus our local test resource_ptr (after initial texture
    // layout-transition command buffer has completed).
    EXPECT_EQ(firstUboPtr->getCount(), 2u);
    EXPECT_EQ(firstTexPtr->getCount(), 2u);

    constexpr int kIterations = 210;
    for (int i = 0; i < kIterations; ++i) {
        auto ubo = createOwnedUbo();
        auto tex = createOwnedColorTexture();
        api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(ColorParams));
        api.updateDescriptorSetTexture(ds, 1, tex, {});
        api.destroyBufferObject(ubo);
        api.destroyTexture(tex);
        if ((i & 31) == 31) {
            executeCommands();
        }
    }
    auto highUbo = createOwnedUbo();
    api.updateDescriptorSetBuffer(ds, 63, highUbo, 0, sizeof(ColorParams));
    api.destroyBufferObject(highUbo);
    flushAndWait();

    // Slot-indexed at max binding + 1 == 64 instead of 423 append-only slots.
    EXPECT_EQ(Peer::resourceSlotCount(*setPtr.get()), 64u);

    utils::bitset64 expectedUbo;
    expectedUbo.set(0);
    expectedUbo.set(63);
    EXPECT_EQ(Peer::uboMask(*setPtr.get()), expectedUbo);

    utils::bitset64 expectedBound;
    expectedBound.set(0);
    expectedBound.set(1);
    expectedBound.set(63);
    EXPECT_EQ(Peer::boundMask(*setPtr.get()), expectedBound);

    // Only our local test resource_ptrs still hold the replaced first UBO and texture.
    EXPECT_EQ(firstUboPtr->getCount(), 1u);
    EXPECT_EQ(firstTexPtr->getCount(), 1u);
}

// Updates a descriptor set that is already in flight on the GPU: verifies it clones instead of
// mutating the active VkDescriptorSet, retains the old resources on the retired InternalVkSet
// while in flight, and releases them once the GPU completes and the set is referenced again.
TEST_F(VulkanDescriptorSetRetentionTest, InFlightUpdatesRetainUntilCompleteThenReclaim) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Handle<HwTexture> rtColor;
    auto rt = createOffscreenRt(rtColor);
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
            "backend_test", "test_tex", 1,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::MEDIUM, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kColorUboAndSamplerFragmentShader,
            .uniforms = {
                    { "Params", DescriptorType::UNIFORM_BUFFER, std::nullopt },
                    { "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo },
            },
    });
    auto ds = shader.createDescriptorSet(api);

    auto oldUbo = createOwnedUbo();
    auto oldTex = createUploadableColorTexture();
    uploadUboColor(oldUbo, { 1.0f, 0.0f, 0.0f, 1.0f });
    uploadSolidColor(oldTex, 4, 4, 255, 255, 255, 255);
    api.updateDescriptorSetBuffer(ds, 0, oldUbo, 0, sizeof(ColorParams));
    api.updateDescriptorSetTexture(ds, 1, oldTex, {});
    flushAndWait();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);
    auto oldUboPtr = Peer::getBuffer(driver, oldUbo);
    auto oldTexPtr = Peer::getTexture(driver, oldTex);

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    // Update both bindings WHILE the command buffer is still recording (guaranteed in-flight,
    // before endFrame/gc/updateFences can mark the fence completed).
    auto newUbo = createOwnedUbo();
    auto newTex = createUploadableColorTexture();
    uploadUboColor(newUbo, { 0.0f, 1.0f, 0.0f, 1.0f });
    uploadSolidColor(newTex, 4, 4, 255, 255, 255, 255);
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);

        api.updateDescriptorSetBuffer(ds, 0, newUbo, 0, sizeof(ColorParams));
        api.updateDescriptorSetTexture(ds, 1, newTex, {});
        api.destroyBufferObject(oldUbo);
        api.destroyTexture(oldTex);
        executeCommands();

        EXPECT_GT(Peer::internalSetCount(*setPtr.get()), 1u);
        EXPECT_GE(Peer::totalRetainedResourceCount(*setPtr.get()), 2u);
        // Still kept alive by the retired in-flight InternalVkSet (plus cmdbuf for UBO and our local).
        EXPECT_GE(oldUboPtr->getCount(), 2u);
        EXPECT_GE(oldTexPtr->getCount(), 2u);

        api.endRenderPass();
        api.commit(swapChain);
    }

    // Complete all GPU work, then draw once more with ds so referencedBy() triggers
    // recycleCompletedRetiredSets().
    flushAndWait();

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_EQ(Peer::totalRetainedResourceCount(*setPtr.get()), 0u);
    EXPECT_EQ(oldUboPtr->getCount(), 1u);
    EXPECT_EQ(oldTexPtr->getCount(), 1u);

    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 255);
    EXPECT_EQ(pixels[2], 0);

    api.destroyBufferObject(newUbo);
    api.destroyTexture(newTex);
    flushAndWait();
}

// Updates only the UBO and then only the sampler while the descriptor set is recording/in-flight,
// using a shader whose output multiplies both bindings. Verifies each clone copies the preserved
// sibling binding, writes to a new VkDescriptorSet, and renders the expected combined color.
TEST_F(VulkanDescriptorSetRetentionTest, InFlightSingleBindingUpdatesPreserveOtherBinding) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Handle<HwTexture> rtColor;
    auto rt = createOffscreenRt(rtColor);
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
            "backend_test", "test_tex", 1,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::MEDIUM, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kColorUboAndSamplerFragmentShader,
            .uniforms = {
                    { "Params", DescriptorType::UNIFORM_BUFFER, std::nullopt },
                    { "test_tex", DescriptorType::SAMPLER_2D_FLOAT, samplerInfo },
            },
    });
    auto ds = shader.createDescriptorSet(api);

    auto ubo1 = addCleanup(createOwnedUbo());
    auto ubo2 = addCleanup(createOwnedUbo());
    auto tex1 = addCleanup(createUploadableColorTexture());
    auto tex2 = addCleanup(createUploadableColorTexture());
    // ubo1=(1,0,1) * tex1=(1,1,0) -> red (1,0,0)
    // ubo2=(0,1,1) * tex1=(1,1,0) -> green (0,1,0) [proves tex1 survived UBO-only clone]
    // ubo2=(0,1,1) * tex2=(1,0,1) -> blue (0,0,1)  [proves ubo2 survived sampler-only clone]
    uploadUboColor(ubo1, { 1.0f, 0.0f, 1.0f, 1.0f });
    uploadUboColor(ubo2, { 0.0f, 1.0f, 1.0f, 1.0f });
    uploadSolidColor(tex1, 4, 4, 255, 255, 0, 255);
    uploadSolidColor(tex2, 4, 4, 255, 0, 255, 255);
    api.updateDescriptorSetBuffer(ds, 0, ubo1, 0, sizeof(ColorParams));
    api.updateDescriptorSetTexture(ds, 1, tex1, {});
    flushAndWait();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    ASSERT_NE(bluevk::vkUpdateDescriptorSets, nullptr);
    gOrigUpdateDescriptorSets = bluevk::vkUpdateDescriptorSets;
    bluevk::vkUpdateDescriptorSets = hookedUpdateDescriptorSets;

    // Step 1: UBO-only in-flight update (binding 0). Must copy binding 1 (tex1).
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        executeCommands();

        VkDescriptorSet const setBefore = setPtr->getVkSet();
        resetDescriptorHookCounters();
        api.updateDescriptorSetBuffer(ds, 0, ubo2, 0, sizeof(ColorParams));
        executeCommands();

        EXPECT_NE(setPtr->getVkSet(), setBefore);
        EXPECT_EQ(gLastWriteDstSet, setPtr->getVkSet());
        EXPECT_EQ(gCopyDescriptorSetCalls.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(gCopiedBindingMask, uint64_t(1) << 1);

        api.bindDescriptorSet(ds, 0, {});
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 255);
    EXPECT_EQ(pixels[2], 0);

    // Step 2: Sampler-only in-flight update (binding 1). Must copy binding 0 (ubo2).
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        executeCommands();

        VkDescriptorSet const setBefore = setPtr->getVkSet();
        resetDescriptorHookCounters();
        api.updateDescriptorSetTexture(ds, 1, tex2, {});
        executeCommands();

        EXPECT_NE(setPtr->getVkSet(), setBefore);
        EXPECT_EQ(gLastWriteDstSet, setPtr->getVkSet());
        EXPECT_EQ(gCopyDescriptorSetCalls.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(gCopiedBindingMask, uint64_t(1) << 0);

        api.bindDescriptorSet(ds, 0, {});
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    bluevk::vkUpdateDescriptorSets = gOrigUpdateDescriptorSets;
    gOrigUpdateDescriptorSets = nullptr;

    flushAndWait();
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 255);
}

// Performs more than DESCRIPTOR_SET_GC_LIMIT in-flight descriptor set clones so compaction runs
// inside recycleCompletedRetiredSets(), verifying mCurrentSetIndex remains valid and the latest
// UBO color renders accurately.
TEST_F(VulkanDescriptorSetRetentionTest, CompactionPreservesCurrentSetIndex) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Handle<HwTexture> rtColor;
    auto rt = createOffscreenRt(rtColor);
    TrianglePrimitive triangle(api);

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kColorUboOnlyFragmentShader,
            .uniforms = {
                    { "Params", DescriptorType::UNIFORM_BUFFER, std::nullopt },
            },
    });
    auto ds = shader.createDescriptorSet(api);
    auto ubo = addCleanup(createOwnedUbo());
    uploadUboColor(ubo, { 0.0f, 0.0f, 1.0f, 1.0f });
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(ColorParams));

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    // Generate > 10 retired sets across consecutive frames without recycling via addNewSet after
    // completion.
    constexpr int kFrames = 14;
    for (int i = 0; i < kFrames; ++i) {
        auto frameUbo = createOwnedUbo();
        float const isLast = (i == kFrames - 1) ? 1.0f : 0.0f;
        uploadUboColor(frameUbo, { isLast, 0.0f, 1.0f - isLast, 1.0f });
        api.updateDescriptorSetBuffer(ds, 0, frameUbo, 0, sizeof(ColorParams));
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, makeClearPass());
            api.bindPipeline(ps);
            api.bindDescriptorSet(ds, 0, {});
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();
            api.commit(swapChain);
        }
        api.destroyBufferObject(frameUbo);
    }
    flushAndWait();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);

    // Draw once more after GPU completion so recycleCompletedRetiredSets() recycles & compacts.
    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    EXPECT_LT(Peer::currentSetIndex(*setPtr.get()), Peer::internalSetCount(*setPtr.get()));
    EXPECT_EQ(Peer::nonNullInternalSetCount(*setPtr.get()), 1u);
    EXPECT_EQ(Peer::totalRetainedResourceCount(*setPtr.get()), 0u);
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 255);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 0);

    // Deterministically verify recycleCompletedRetiredSets() compacts mSets when empty slots
    // exceed DESCRIPTOR_SET_GC_LIMIT and updates mCurrentSetIndex to match.
    VkDescriptorSet const activeVkSet = setPtr->getVkSet();
    Peer::seedEmptyRetiredSetsBeforeCurrent(*setPtr.get(), 12);
    ASSERT_EQ(Peer::internalSetCount(*setPtr.get()), 13u);
    ASSERT_EQ(Peer::currentSetIndex(*setPtr.get()), 12u);
    Peer::recycleCompletedRetiredSets(driver, *setPtr.get());
    EXPECT_EQ(Peer::internalSetCount(*setPtr.get()), 1u);
    EXPECT_EQ(Peer::currentSetIndex(*setPtr.get()), 0u);
    EXPECT_EQ(setPtr->getVkSet(), activeVkSet);
}

// Verifies copySet() skips vkUpdateDescriptorSets when all bound descriptors are excluded from
// the clone copy mask (no unbound descriptors copied, no empty vkUpdateDescriptorSets call).
TEST_F(VulkanDescriptorSetRetentionTest, CloneSkipsUnboundAndEmptyCopy) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Handle<HwTexture> rtColor;
    auto rt = createOffscreenRt(rtColor);
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
            "backend_test", "test_tex", 1,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::MEDIUM, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kColorUboOnlyFragmentShader,
            .uniforms = {
                    { "Params", DescriptorType::UNIFORM_BUFFER, std::nullopt },
            },
    });

    // Layout has binding 0 (UBO) and binding 1 (sampler), but only binding 0 will be bound.
    DescriptorSetLayout layout;
    layout.descriptors.reserve(2);
    layout.descriptors.push_back({
        .type = DescriptorType::UNIFORM_BUFFER,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 0,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 1,
    });
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = addCleanup(api.createDescriptorSet(dsl));
    auto ubo = addCleanup(createOwnedUbo());
    uploadUboColor(ubo, { 0.0f, 1.0f, 1.0f, 1.0f });
    api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(ColorParams));
    executeCommands();

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();
    ps.pipelineLayout.setLayout[0] = { dsl };

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);

    ASSERT_NE(bluevk::vkUpdateDescriptorSets, nullptr);
    gOrigUpdateDescriptorSets = bluevk::vkUpdateDescriptorSets;
    bluevk::vkUpdateDescriptorSets = hookedUpdateDescriptorSets;

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        executeCommands();

        // Updating binding 0 (the only bound slot) while recording must clone to a new
        // VkDescriptorSet with copyBindings == 0 and skip issuing an empty copy call.
        VkDescriptorSet const setBefore = setPtr->getVkSet();
        resetDescriptorHookCounters();
        api.updateDescriptorSetBuffer(ds, 0, ubo, 0, sizeof(ColorParams));
        executeCommands();

        EXPECT_NE(setPtr->getVkSet(), setBefore);
        EXPECT_EQ(gLastWriteDstSet, setPtr->getVkSet());
        EXPECT_EQ(gWriteDescriptorSetCalls.load(std::memory_order_relaxed), 1u);
        EXPECT_EQ(gCopyDescriptorSetCalls.load(std::memory_order_relaxed), 0u);
        EXPECT_EQ(gEmptyUpdateDescriptorSetsCalls.load(std::memory_order_relaxed), 0u);

        api.endRenderPass();
        api.commit(swapChain);
    }

    bluevk::vkUpdateDescriptorSets = gOrigUpdateDescriptorSets;
    gOrigUpdateDescriptorSets = nullptr;

    flushAndWait();
}

// Verifies VulkanStreamedImageManager deduplicates repeated (set, binding) registrations,
// cleans up on overwrite with a regular texture (marking external layout dirty), cleans up on
// destroyDescriptorSet() so the set refcount drops to 0, and purges bindings on removeStream().
TEST_F(VulkanDescriptorSetRetentionTest, StreamedBindingsDeduplicateAndCleanUp) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    DescriptorSetLayout layout;
    layout.descriptors.reserve(2);
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 0,
    });
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_2D_FLOAT,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 1,
    });
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds1 = api.createDescriptorSet(dsl);
    auto ds2 = addCleanup(api.createDescriptorSet(dsl));
    auto stream1 = api.createStreamAcquired({});
    auto stream2 = api.createStreamAcquired({});
    auto streamTex1 = createColorTexture();
    auto streamTex2 = createColorTexture();
    auto regularTex = createColorTexture();
    api.setExternalStream(streamTex1, stream1);
    api.setExternalStream(streamTex2, stream2);

    // Register (ds1, 0) three times; must stay deduplicated at count 1.
    api.updateDescriptorSetTexture(ds1, 0, streamTex1, {});
    api.updateDescriptorSetTexture(ds1, 0, streamTex1, {});
    api.updateDescriptorSetTexture(ds1, 0, streamTex2, {});
    executeCommands();

    auto& driver = vkDriver();
    auto set1Ptr = Peer::getSet(driver, ds1);
    auto set2Ptr = Peer::getSet(driver, ds2);
    auto s1Ptr = Peer::getStream(driver, stream1);
    auto s2Ptr = Peer::getStream(driver, stream2);
    auto regTexPtr = Peer::getTexture(driver, regularTex);

    EXPECT_TRUE(set1Ptr->isStreamedTextureBound);
    EXPECT_EQ(Peer::streamedBindingCountForSet(driver, set1Ptr, 0), 1u);

    // Simulate an active external sampler binding on (ds1, 0), then overwrite with a regular
    // texture: both streamed and external bindings must be cleared and isLayoutDirty set.
    Peer::bindExternalTexture(driver, set1Ptr, 0, regTexPtr, {});
    set1Ptr->isAnExternalSamplerBound = true;
    set1Ptr->isLayoutDirty = false;
    ASSERT_EQ(Peer::externalBindingCount(driver), 1u);

    api.updateDescriptorSetTexture(ds1, 0, regularTex, {});
    executeCommands();

    EXPECT_EQ(Peer::streamedBindingCountForSet(driver, set1Ptr, 0), 0u);
    EXPECT_EQ(Peer::externalBindingCount(driver), 0u);
    EXPECT_FALSE(set1Ptr->isLayoutDirty);
    EXPECT_EQ(set1Ptr->boundLayout, set1Ptr->getLayout()->getVkLayout());

    // Re-bind streamed textures on ds1 (stream1) and ds2 (stream2), then destroy stream1:
    // only stream1's binding must be purged.
    api.updateDescriptorSetTexture(ds1, 0, streamTex1, {});
    api.updateDescriptorSetTexture(ds2, 0, streamTex2, {});
    executeCommands();
    EXPECT_EQ(Peer::streamedBindingCountForStream(driver, s1Ptr), 1u);
    EXPECT_EQ(Peer::streamedBindingCountForStream(driver, s2Ptr), 1u);

    api.destroyStream(stream1);
    executeCommands();
    EXPECT_EQ(Peer::streamedBindingCountForStream(driver, s1Ptr), 0u);
    EXPECT_EQ(Peer::streamedBindingCountForStream(driver, s2Ptr), 1u);

    // Bind streamTex2 on ds1 as well, then destroy ds1: ds1's binding must be removed and ds1's
    // refcount must drop to 1 (only our local set1Ptr remains).
    api.updateDescriptorSetTexture(ds1, 1, streamTex2, {});
    executeCommands();
    EXPECT_EQ(Peer::streamedBindingCountForSet(driver, set1Ptr, 1), 1u);

    api.destroyDescriptorSet(ds1);
    executeCommands();
    EXPECT_EQ(Peer::streamedBindingCountForSet(driver, set1Ptr, 1), 0u);
    EXPECT_EQ(set1Ptr->getCount(), 1u);

    api.destroyStream(stream2);
    flushAndWait();
}

// Verifies VulkanStreamedImageManager::mStreamTextures caps cached entries per stream at
// MAX_CACHED_TEXTURES_PER_STREAM (8) and evicts the least recently used entry while preserving
// recently accessed entries and other streams' entries.
TEST_F(VulkanDescriptorSetRetentionTest, StreamedImageCacheEnforcesPerStreamLruCap) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto stream1 = api.createStreamAcquired({});
    auto stream2 = api.createStreamAcquired({});
    auto tex = createColorTexture();
    executeCommands();

    auto& driver = vkDriver();
    auto s1Ptr = Peer::getStream(driver, stream1);
    auto s2Ptr = Peer::getStream(driver, stream2);
    auto texPtr = Peer::getTexture(driver, tex);

    constexpr size_t kCap = VulkanStreamedImageManager::MAX_CACHED_TEXTURES_PER_STREAM;
    ASSERT_EQ(kCap, 8u);

    auto makeKey = [](uintptr_t n) -> void* { return reinterpret_cast<void*>(n); };

    // Fill stream1 to capacity with keys 0x1000..0x1007.
    for (size_t i = 0; i < kCap; ++i) {
        Peer::pushStreamImage(driver, s1Ptr, makeKey(0x1000 + i), texPtr);
    }
    EXPECT_EQ(Peer::streamedTextureCacheSizeForStream(driver, s1Ptr), kCap);

    // Refresh key 0x1000 (originally oldest) so 0x1001 becomes the least recently used entry.
    ASSERT_TRUE(Peer::getStreamImage(driver, s1Ptr, makeKey(0x1000)));

    // Push a 9th distinct key; 0x1001 must be evicted while 0x1000 and 0x1008 remain cached.
    Peer::pushStreamImage(driver, s1Ptr, makeKey(0x1008), texPtr);
    EXPECT_EQ(Peer::streamedTextureCacheSizeForStream(driver, s1Ptr), kCap);
    EXPECT_TRUE(Peer::isStreamTextureCached(driver, s1Ptr, makeKey(0x1000)));
    EXPECT_FALSE(Peer::isStreamTextureCached(driver, s1Ptr, makeKey(0x1001)));
    EXPECT_TRUE(Peer::isStreamTextureCached(driver, s1Ptr, makeKey(0x1008)));

    // Fill stream2 independently; stream1's entries must remain untouched.
    for (size_t i = 0; i < kCap; ++i) {
        Peer::pushStreamImage(driver, s2Ptr, makeKey(0x2000 + i), texPtr);
    }
    EXPECT_EQ(Peer::streamedTextureCacheSizeForStream(driver, s1Ptr), kCap);
    EXPECT_EQ(Peer::streamedTextureCacheSizeForStream(driver, s2Ptr), kCap);
    EXPECT_EQ(Peer::streamedTextureCacheSize(driver), 2 * kCap);

    api.destroyStream(stream1);
    api.destroyStream(stream2);
    flushAndWait();
}

// Replaces an active immutable CLAMP_TO_EDGE sampler binding with a regular REPEAT texture.
// Verifies the layout is rebuilt BEFORE writing the regular descriptor, the removed immutable
// binding is excluded from copySet(), the write targets the new mutable VkDescriptorSet, and
// REPEAT sampling takes effect immediately on the next draw.
TEST_F(VulkanDescriptorSetRetentionTest, ReplacingImmutableSamplerWithRegularTextureUsesNewSampler) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Handle<HwTexture> rtColor;
    auto rt = createOffscreenRt(rtColor);
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::MEDIUM, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleWrapFragmentShader,
            .uniforms = {
                    { "test_tex", DescriptorType::SAMPLER_EXTERNAL, samplerInfo },
            },
    });
    auto ds = shader.createDescriptorSet(api);

    // 2x1 texture: texel (0,0) = red, texel (1,0) = green.
    // Sampling at UV (1.25, 0.5): CLAMP_TO_EDGE -> green, REPEAT -> red.
    auto tex = addCleanup(createUploadableColorTexture(2, 1));
    auto* texData = static_cast<uint8_t*>(std::malloc(2 * 4));
    ASSERT_NE(texData, nullptr);
    texData[0] = 255; texData[1] = 0;   texData[2] = 0; texData[3] = 255;
    texData[4] = 0;   texData[5] = 255; texData[6] = 0; texData[7] = 255;
    PixelBufferDescriptor texDesc(texData, 2 * 4, PixelDataFormat::RGBA, PixelDataType::UBYTE,
            [](void* buf, size_t, void*) { std::free(buf); }, nullptr);
    api.update3DImage(tex, 0, 0, 0, 0, 2, 1, 1, std::move(texDesc));
    executeCommands();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);
    auto texPtr = Peer::getTexture(driver, tex);

    // Bind as an external immutable CLAMP_TO_EDGE sampler and draw to confirm green.
    Peer::bindExternalTexture(driver, setPtr, 0, texPtr, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
            .wrapS = SamplerWrapMode::CLAMP_TO_EDGE,
            .wrapT = SamplerWrapMode::CLAMP_TO_EDGE,
    });
    setPtr->isAnExternalSamplerBound = true;
    setPtr->isLayoutDirty = true;

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 255);
    EXPECT_EQ(pixels[2], 0);

    VkDescriptorSet const immutableVkSet = setPtr->getVkSet();

    // Replace binding 0 with a regular REPEAT texture.
    ASSERT_NE(bluevk::vkUpdateDescriptorSets, nullptr);
    gOrigUpdateDescriptorSets = bluevk::vkUpdateDescriptorSets;
    bluevk::vkUpdateDescriptorSets = hookedUpdateDescriptorSets;
    resetDescriptorHookCounters();

    api.updateDescriptorSetTexture(ds, 0, tex, SamplerParams{
            .filterMag = SamplerMagFilter::NEAREST,
            .filterMin = SamplerMinFilter::NEAREST,
            .wrapS = SamplerWrapMode::REPEAT,
            .wrapT = SamplerWrapMode::REPEAT,
    });
    executeCommands();

    bluevk::vkUpdateDescriptorSets = gOrigUpdateDescriptorSets;
    gOrigUpdateDescriptorSets = nullptr;

    EXPECT_FALSE(setPtr->isLayoutDirty);
    EXPECT_EQ(Peer::externalBindingCount(driver), 0u);
    EXPECT_NE(setPtr->getVkSet(), immutableVkSet);
    EXPECT_EQ(gLastWriteDstSet, setPtr->getVkSet());
    EXPECT_EQ(gCopiedBindingMask & uint64_t(1), 0u);
    EXPECT_EQ(setPtr->boundLayout, setPtr->getLayout()->getVkLayout());

    // Next draw must immediately sample REPEAT -> red (255, 0, 0).
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 255);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 0);
}

// Re-registering the same stream on the same (set, binding) must preserve the live acquired
// external frame, whereas switching to a different stream must clear the old stream's binding,
// rebuild away from the old immutable layout, and bind the valid 1x1 black fallback.
TEST_F(VulkanDescriptorSetRetentionTest, SameStreamPreservesLiveFrameAndSwitchUsesFallback) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    Handle<HwTexture> rtColor;
    auto rt = createOffscreenRt(rtColor);
    TrianglePrimitive triangle(api);

    SamplerInterfaceBlock::SamplerInfo const samplerInfo{
            "backend_test", "test_tex", 0,
            SamplerType::SAMPLER_2D, SamplerFormat::FLOAT, Precision::MEDIUM, false
    };
    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kFullscreenVertexShader,
            .fragmentShader = kSampleOriginFragmentShader,
            .uniforms = {
                    { "test_tex", DescriptorType::SAMPLER_EXTERNAL, samplerInfo },
            },
    });
    auto ds = shader.createDescriptorSet(api);
    auto stream1 = api.createStreamAcquired({});
    auto stream2 = api.createStreamAcquired({});
    auto streamTex1 = createColorTexture();
    auto streamTex2 = createColorTexture();
    auto liveFrame1 = addCleanup(createUploadableColorTexture(2, 2));
    uploadSolidColor(liveFrame1, 2, 2, 255, 0, 0, 255);
    api.setExternalStream(streamTex1, stream1);
    api.setExternalStream(streamTex2, stream2);

    api.updateDescriptorSetTexture(ds, 0, streamTex1, {});
    executeCommands();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);
    auto s1Ptr = Peer::getStream(driver, stream1);
    auto liveFrame1Ptr = Peer::getTexture(driver, liveFrame1);

    // Simulate frame acquisition for stream1 -> populates external binding with red liveFrame1.
    Peer::onStreamAcquireImage(driver, liveFrame1Ptr, s1Ptr);
    ASSERT_EQ(Peer::externalBindingCount(driver), 1u);
    ASSERT_TRUE(setPtr->isLayoutDirty);

    // Re-registering the SAME stream before binding must keep the live external frame intact.
    api.updateDescriptorSetTexture(ds, 0, streamTex1, {});
    executeCommands();
    EXPECT_EQ(Peer::externalBindingCount(driver), 1u);
    EXPECT_TRUE(setPtr->isLayoutDirty);

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    std::vector<uint8_t> pixels;
    bool readDone = false;
    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 255);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 0);

    // Switching to stream2 must drop stream1's external binding, rebuild away from the old
    // immutable layout without copying binding 0, and render the 1x1 black fallback.
    api.updateDescriptorSetTexture(ds, 0, streamTex2, {});
    executeCommands();
    EXPECT_EQ(Peer::externalBindingCount(driver), 0u);
    EXPECT_FALSE(setPtr->isLayoutDirty);
    EXPECT_EQ(setPtr->boundLayout, setPtr->getLayout()->getVkLayout());

    {
        RenderFrame frame(api);
        api.beginRenderPass(rt, makeClearPass());
        api.bindPipeline(ps);
        api.bindDescriptorSet(ds, 0, {});
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();
        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();
    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 0);
    EXPECT_EQ(pixels[1], 0);
    EXPECT_EQ(pixels[2], 0);

    api.destroyStream(stream1);
    api.destroyStream(stream2);
    flushAndWait();
}

// Verifies overwriting a streamed binding slot with an externally sampled (YCbCr) texture
// unbinds the stale entry from VulkanStreamedImageManager so subsequent stream frames cannot
// overwrite the static external image.
TEST_F(VulkanDescriptorSetRetentionTest, OverwritingStreamedBindingWithExternalTextureUnbindsStream) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanDescriptorSet retention test");

    DriverApi& api = getDriverApi();
    DescriptorSetLayout layout;
    layout.descriptors.reserve(1);
    layout.descriptors.push_back({
        .type = DescriptorType::SAMPLER_EXTERNAL,
        .stageFlags = ShaderStageFlags::FRAGMENT,
        .binding = 0,
    });
    auto dsl = addCleanup(api.createDescriptorSetLayout(std::move(layout)));
    auto ds = api.createDescriptorSet(dsl);
    auto stream = api.createStreamAcquired({});
    auto streamTex = createColorTexture();
    api.setExternalStream(streamTex, stream);

    api.updateDescriptorSetTexture(ds, 0, streamTex, {});
    executeCommands();

    auto& driver = vkDriver();
    auto setPtr = Peer::getSet(driver, ds);
    ASSERT_TRUE(setPtr->isStreamedTextureBound);
    ASSERT_EQ(Peer::streamedBindingCountForSet(driver, setPtr, 0), 1u);

    auto [extTex, extTexPtr] = Peer::createYcbcrExternalTexture(driver);
    if (!extTex) {
        api.destroyDescriptorSet(ds);
        api.destroyStream(stream);
        flushAndWait();
        GTEST_SKIP() << "YCbCr conversion unavailable on this Vulkan device";
    }

    api.updateDescriptorSetTexture(ds, 0, extTex, {});
    executeCommands();

    EXPECT_EQ(Peer::streamedBindingCountForSet(driver, setPtr, 0), 0u);
    EXPECT_EQ(Peer::externalBindingCount(driver), 1u);
    EXPECT_TRUE(setPtr->isAnExternalSamplerBound);
    EXPECT_TRUE(setPtr->isLayoutDirty);

    // Clear external binding before dropping extTexPtr so the YCbCr texture is reclaimed cleanly.
    api.destroyDescriptorSet(ds);
    api.destroyStream(stream);
    extTexPtr = {};
    flushAndWait();
}

} // namespace

} // namespace test
