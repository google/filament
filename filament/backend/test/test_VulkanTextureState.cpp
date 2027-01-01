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
#include "Skip.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/VulkanTexture.h"

#include <backend/DriverEnums.h>
#include <backend/Platform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace test {

using namespace filament::backend;

namespace {

using TexturePtr = fvkmemory::resource_ptr<VulkanTexture>;
using StatePtr = fvkmemory::resource_ptr<VulkanTextureState>;

constexpr VkImageAspectFlags COLOR = VK_IMAGE_ASPECT_COLOR_BIT;

// What the code under test passed to Vulkan. None of these tests needs a device.
std::vector<VkImageMemoryBarrier> gBarriers;
std::vector<VkImageView> gLiveViews;
size_t gCreatedViewCount = 0;

VKAPI_ATTR void VKAPI_CALL recordPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags,
        VkPipelineStageFlags, VkDependencyFlags, uint32_t, VkMemoryBarrier const*, uint32_t,
        VkBufferMemoryBarrier const*, uint32_t count, VkImageMemoryBarrier const* barriers) {
    gBarriers.insert(gBarriers.end(), barriers, barriers + count);
}

VKAPI_ATTR VkResult VKAPI_CALL createImageView(VkDevice, VkImageViewCreateInfo const*,
        VkAllocationCallbacks const*, VkImageView* outView) {
    *outView = (VkImageView) uintptr_t(++gCreatedViewCount);
    gLiveViews.push_back(*outView);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroyImageView(VkDevice, VkImageView view,
        VkAllocationCallbacks const*) {
    auto const iter = std::find(gLiveViews.begin(), gLiveViews.end(), view);
    ASSERT_NE(iter, gLiveViews.end()) << "Destroying a view that does not exist";
    gLiveViews.erase(iter);
}

class VulkanTextureStateTest : public ::testing::Test {
protected:
    void SetUp() override {
        gBarriers.clear();
        gLiveViews.clear();
        gCreatedViewCount = 0;
        std::swap(bluevk::vkCmdPipelineBarrier, mCmdPipelineBarrier);
        std::swap(bluevk::vkCreateImageView, mCreateImageView);
        std::swap(bluevk::vkDestroyImageView, mDestroyImageView);
    }

    void TearDown() override {
        mResourceManager.terminate();
        EXPECT_TRUE(gLiveViews.empty());
        std::swap(bluevk::vkCmdPipelineBarrier, mCmdPipelineBarrier);
        std::swap(bluevk::vkCreateImageView, mCreateImageView);
        std::swap(bluevk::vkDestroyImageView, mDestroyImageView);
    }

    StatePtr createState(uint8_t levels, uint32_t layers,
            VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D) {
        return StatePtr::construct(&mResourceManager, mStagePool, nullptr, VmaAllocator{},
                VkDevice{}, mImage, VkDeviceMemory{}, VmaAllocation{}, VkDeviceMemory{}, VkBuffer{},
                Platform::ExternalImageHandle(), VK_FORMAT_R8G8B8A8_UNORM, viewType, levels,
                layers, VkSamplerYcbcrConversion{}, VK_IMAGE_USAGE_SAMPLED_BIT, false);
    }

    // Wraps an image that is owned elsewhere, as is done for the images of a swapchain.
    TexturePtr createTexture(uint8_t levels, uint32_t layers,
            Platform::ExternalImageHandle externalImage = {}) {
        return TexturePtr::construct(&mResourceManager, mContext, VkDevice{}, VmaAllocator{},
                &mResourceManager, nullptr, mImage, VkDeviceMemory{}, VK_FORMAT_R8G8B8A8_UNORM,
                VkSamplerYcbcrConversion{}, VkDeviceMemory{}, VkBuffer{}, std::move(externalImage),
                levels, uint8_t(1), 64u, 64u, layers, TextureUsage::SAMPLEABLE, mStagePool);
    }

    TexturePtr createSwizzledView(TexturePtr src, VkComponentMapping swizzle) {
        return TexturePtr::construct(&mResourceManager, VkDevice{}, VkPhysicalDevice{}, mContext,
                VmaAllocator{}, nullptr, src, swizzle);
    }

    TexturePtr createLevelView(TexturePtr src, uint8_t baseLevel, uint8_t levelCount) {
        return TexturePtr::construct(&mResourceManager, VkDevice{}, VkPhysicalDevice{}, mContext,
                VmaAllocator{}, nullptr, src, baseLevel, levelCount);
    }

    VkImage const mImage = (VkImage) uintptr_t(0x1234);
    VkPhysicalDeviceLimits mLimits = {};
    VulkanContext mContext;
    fvkmemory::ResourceManager mResourceManager{ 1024 * 1024, false, false };
    VulkanStagePool mStagePool{ VmaAllocator{}, &mResourceManager, nullptr, VkPhysicalDevice{},
        &mLimits };

private:
    PFN_vkCmdPipelineBarrier mCmdPipelineBarrier = recordPipelineBarrier;
    PFN_vkCreateImageView mCreateImageView = createImageView;
    PFN_vkDestroyImageView mDestroyImageView = destroyImageView;
};

PFN_vkCmdPipelineBarrier gRealCmdPipelineBarrier = nullptr;

VKAPI_ATTR void VKAPI_CALL recordAndForwardPipelineBarrier(VkCommandBuffer cmdbuf,
        VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, VkDependencyFlags flags,
        uint32_t memoryCount, VkMemoryBarrier const* memoryBarriers, uint32_t bufferCount,
        VkBufferMemoryBarrier const* bufferBarriers, uint32_t imageCount,
        VkImageMemoryBarrier const* imageBarriers) {
    gBarriers.insert(gBarriers.end(), imageBarriers, imageBarriers + imageCount);
    gRealCmdPipelineBarrier(cmdbuf, srcStage, dstStage, flags, memoryCount, memoryBarriers,
            bufferCount, bufferBarriers, imageCount, imageBarriers);
}

// Checks the barriers that the driver emits when it renders into the layers of a texture.
class VulkanLayerRenderingTest : public BackendTest {
protected:
    static constexpr uint32_t SIZE = 16;

    VulkanLayerRenderingTest() : BackendTest(getMultiviewDriverConfig()) {}

    static Platform::DriverConfig getMultiviewDriverConfig() {
        Platform::DriverConfig config = getDriverConfig();
        config.stereoscopicType = StereoscopicType::MULTIVIEW;
        return config;
    }

    void SetUp() override {
        if (!matchesEnvironment(Backend::VULKAN)) {
            GTEST_SKIP() << "Checks the barriers of the Vulkan backend";
        }
        gRealCmdPipelineBarrier = bluevk::vkCmdPipelineBarrier;
        bluevk::vkCmdPipelineBarrier = recordAndForwardPipelineBarrier;
        auto swapChain = addCleanup(getDriverApi().createSwapChainHeadless(SIZE, SIZE, 0));
        getDriverApi().makeCurrent(swapChain, swapChain);
    }

    void TearDown() override {
        if (gRealCmdPipelineBarrier) {
            flushAndWait();
            bluevk::vkCmdPipelineBarrier = gRealCmdPipelineBarrier;
            gRealCmdPipelineBarrier = nullptr;
        }
    }

    // Executes the pending commands, of which there must be at least one, and returns the image
    // barriers that they emitted.
    std::vector<VkImageMemoryBarrier> takeBarriers() {
        executeCommands();
        return std::exchange(gBarriers, {});
    }

    void clear(Handle<HwRenderTarget> rt, TargetBufferFlags attachments) {
        RenderPassParams params = {};
        params.flags.clear = attachments;
        params.flags.discardStart = attachments;
        params.clearDepth = 0.5;
        params.viewport = { 0, 0, SIZE, SIZE };
        getDriverApi().beginRenderPass(rt, params);
        getDriverApi().endRenderPass();
    }

    Handle<HwTexture> createDepthArray() {
        // Since the texture cannot be sampled, both of its layers start as attachments, but
        // a render pass leaves the layer that it rendered into in another layout.
        return addCleanup(getDriverApi().createTexture(SamplerType::SAMPLER_2D_ARRAY, 1,
                TextureFormat::DEPTH32F, 1, SIZE, SIZE, 2, TextureUsage::DEPTH_ATTACHMENT));
    }

    Handle<HwRenderTarget> createDepthTarget(Handle<HwTexture> depth, uint16_t layer,
            uint8_t layerCount = 1) {
        return addCleanup(getDriverApi().createRenderTarget(TargetBufferFlags::DEPTH, SIZE, SIZE, 1,
                layerCount, {}, { depth, 0, layer }, {}));
    }

    static std::vector<uint32_t> getLayersMadeDepthAttachment(
            std::vector<VkImageMemoryBarrier> const& barriers) {
        std::vector<uint32_t> layers;
        for (VkImageMemoryBarrier const& barrier: barriers) {
            if (barrier.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    barrier.oldLayout != barrier.newLayout) {
                EXPECT_NE(barrier.oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
                for (uint32_t i = 0; i < barrier.subresourceRange.layerCount; ++i) {
                    layers.push_back(barrier.subresourceRange.baseArrayLayer + i);
                }
            }
        }
        return layers;
    }
};

} // anonymous namespace

TEST_F(VulkanTextureStateTest, MixedLayoutsTransitionEverySubresource) {
    constexpr uint32_t LEVELS = 3;
    constexpr uint32_t LAYERS = 4;
    auto texture = createTexture(LEVELS, LAYERS);
    texture->setLayout({ COLOR, 0, LEVELS, 0, LAYERS }, VulkanLayout::TRANSFER_DST);
    texture->setLayout({ COLOR, 1, 1, 0, LAYERS }, VulkanLayout::TRANSFER_SRC);
    texture->setLayout({ COLOR, 2, 1, 3, 1 }, VulkanLayout::FRAG_READ);

    VkImageSubresourceRange const all = texture->getPrimaryViewRange();
    EXPECT_TRUE(texture->transitionLayout(VkCommandBuffer{}, all, VulkanLayout::FRAG_READ));

    // Every subresource needs a barrier, except for the one that was already in the right layout.
    std::vector<int> transitions(LEVELS * LAYERS, 0);
    for (VkImageMemoryBarrier const& barrier: gBarriers) {
        VkImageSubresourceRange const& range = barrier.subresourceRange;
        ASSERT_EQ(range.levelCount, 1u);
        ASSERT_EQ(range.layerCount, 1u);
        transitions[range.baseArrayLayer * LEVELS + range.baseMipLevel]++;
        EXPECT_EQ(barrier.oldLayout, range.baseMipLevel == 1
                                             ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                             : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        EXPECT_EQ(barrier.newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    for (uint32_t layer = 0; layer < LAYERS; ++layer) {
        for (uint32_t level = 0; level < LEVELS; ++level) {
            bool const wasTransitioned = !(layer == 3 && level == 2);
            EXPECT_EQ(transitions[layer * LEVELS + level], wasTransitioned ? 1 : 0)
                    << "layer=" << layer << " level=" << level;
            EXPECT_EQ(texture->getLayout(layer, level), VulkanLayout::FRAG_READ);
        }
    }
}

TEST_F(VulkanTextureStateTest, MixedLayoutsInAnotherRangeDoNotSplitTheBarrier) {
    auto texture = createTexture(4, 6);
    texture->setLayout({ COLOR, 0, 4, 0, 6 }, VulkanLayout::FRAG_READ);
    texture->setLayout({ COLOR, 0, 1, 0, 6 }, VulkanLayout::TRANSFER_SRC);

    EXPECT_TRUE(texture->transitionLayout(VkCommandBuffer{}, { COLOR, 1, 3, 0, 6 },
            VulkanLayout::TRANSFER_DST));
    ASSERT_EQ(gBarriers.size(), 1u);
    EXPECT_EQ(gBarriers[0].subresourceRange.baseMipLevel, 1u);
    EXPECT_EQ(gBarriers[0].subresourceRange.levelCount, 3u);
    EXPECT_EQ(gBarriers[0].subresourceRange.layerCount, 6u);
    EXPECT_EQ(texture->getLayout(5, 0), VulkanLayout::TRANSFER_SRC);
    EXPECT_EQ(texture->getLayout(5, 3), VulkanLayout::TRANSFER_DST);
}

TEST_F(VulkanTextureStateTest, UniformLayoutNeedsNoStorage) {
    constexpr uint8_t LEVELS = 7;
    constexpr uint8_t LAYERS = 64;
    VkImageSubresourceRange const all = { COLOR, 0, LEVELS, 0, LAYERS };
    auto state = createState(LEVELS, LAYERS);
    EXPECT_TRUE(state->hasUniformLayout());
    EXPECT_EQ(state->getLayout(63, 6), VulkanLayout::UNDEFINED);

    state->setLayout(all, VulkanLayout::FRAG_READ);
    EXPECT_TRUE(state->hasUniformLayout());
    EXPECT_EQ(state->getLayout(63, 6), VulkanLayout::FRAG_READ);

    // Setting a part of the image to the layout that it is already in changes nothing.
    state->setLayout({ COLOR, 2, 1, 0, LAYERS }, VulkanLayout::FRAG_READ);
    EXPECT_TRUE(state->hasUniformLayout());

    state->setLayout({ COLOR, 2, 1, 5, 2 }, VulkanLayout::TRANSFER_DST);
    EXPECT_FALSE(state->hasUniformLayout());
    for (uint32_t layer = 0; layer < LAYERS; ++layer) {
        for (uint32_t level = 0; level < LEVELS; ++level) {
            bool const isChanged = level == 2 && (layer == 5 || layer == 6);
            ASSERT_EQ(state->getLayout(layer, level),
                    isChanged ? VulkanLayout::TRANSFER_DST : VulkanLayout::FRAG_READ)
                    << "layer=" << layer << " level=" << level;
        }
    }

    // The layout is uniform again once the last subresource that differs is back.
    state->setLayout({ COLOR, 2, 1, 5, 1 }, VulkanLayout::FRAG_READ);
    EXPECT_FALSE(state->hasUniformLayout());
    state->setLayout({ COLOR, 2, 1, 6, 1 }, VulkanLayout::FRAG_READ);
    EXPECT_TRUE(state->hasUniformLayout());
    EXPECT_EQ(state->getLayout(6, 2), VulkanLayout::FRAG_READ);

    // And also when it is set for the whole image.
    state->setLayout({ COLOR, 0, 1, 0, 1 }, VulkanLayout::TRANSFER_SRC);
    EXPECT_FALSE(state->hasUniformLayout());
    state->setLayout(all, VulkanLayout::UNDEFINED);
    EXPECT_TRUE(state->hasUniformLayout());
    EXPECT_EQ(state->getLayout(0, 0), VulkanLayout::UNDEFINED);
}

TEST_F(VulkanTextureStateTest, ManyLayersAndRemainingCounts) {
    constexpr uint8_t LEVELS = 15;
    constexpr uint32_t LAYERS = 300;
    auto texture = createTexture(LEVELS, LAYERS);
    texture->setLayout({ COLOR, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
            VulkanLayout::FRAG_READ);
    EXPECT_EQ(texture->getLayout(LAYERS - 1, LEVELS - 1), VulkanLayout::FRAG_READ);

    VkImageSubresourceRange const tail = { COLOR, LEVELS - 2, VK_REMAINING_MIP_LEVELS, LAYERS - 2,
        VK_REMAINING_ARRAY_LAYERS };
    EXPECT_TRUE(texture->transitionLayout(VkCommandBuffer{}, tail, VulkanLayout::TRANSFER_DST));
    EXPECT_EQ(gBarriers.size(), 1u);
    EXPECT_EQ(texture->getLayout(LAYERS - 1, LEVELS - 1), VulkanLayout::TRANSFER_DST);
    EXPECT_EQ(texture->getLayout(LAYERS - 2, LEVELS - 2), VulkanLayout::TRANSFER_DST);
    EXPECT_EQ(texture->getLayout(LAYERS - 3, LEVELS - 1), VulkanLayout::FRAG_READ);
    EXPECT_EQ(texture->getLayout(LAYERS - 1, LEVELS - 3), VulkanLayout::FRAG_READ);

    // The four subresources above are now transitioned on their own.
    gBarriers.clear();
    texture->setLayout({ COLOR, LEVELS - 1, 1, LAYERS - 1, 1 }, VulkanLayout::TRANSFER_SRC);
    EXPECT_TRUE(texture->transitionLayout(VkCommandBuffer{}, tail, VulkanLayout::FRAG_READ));
    EXPECT_EQ(gBarriers.size(), 4u);
    EXPECT_EQ(gBarriers.back().subresourceRange.baseArrayLayer, LAYERS - 1);

    // These would be 0, 1 and 255 layers if the count was truncated to 8 bits.
    for (uint32_t const layers: { 256u, 257u, 511u }) {
        auto state = createState(/*levels=*/1, layers);
        EXPECT_EQ(state->getFullViewRange().layerCount, layers);
        state->setLayout({ COLOR, 0, 1, 0, layers }, VulkanLayout::FRAG_READ);
        state->setLayout({ COLOR, 0, 1, layers - 1, 1 }, VulkanLayout::TRANSFER_DST);
        EXPECT_EQ(state->getLayout(layers - 1, 0), VulkanLayout::TRANSFER_DST);
        EXPECT_EQ(state->getLayout(layers - 2, 0), VulkanLayout::FRAG_READ);
        EXPECT_EQ(state->getLayout(0, 0), VulkanLayout::FRAG_READ);
    }
}

TEST_F(VulkanTextureStateTest, EmptyRangeChangesNothing) {
    auto state = createState(/*levels=*/2, /*layers=*/2);
    state->setLayout({ COLOR, 0, 0, 0, 1 }, VulkanLayout::FRAG_READ);
    state->setLayout({ COLOR, 0, 1, 0, 0 }, VulkanLayout::FRAG_READ);
    EXPECT_TRUE(state->hasUniformLayout());
    EXPECT_EQ(state->getLayout(0, 0), VulkanLayout::UNDEFINED);
}

TEST_F(VulkanTextureStateTest, IsInLayoutChecksTheWholeRange) {
    auto state = createState(/*levels=*/3, /*layers=*/2);
    EXPECT_TRUE(state->isInLayout({ COLOR, 0, 3, 0, 2 }, VulkanLayout::UNDEFINED));
    state->setLayout({ COLOR, 2, 1, 1, 1 }, VulkanLayout::FRAG_READ);
    EXPECT_FALSE(state->isInLayout({ COLOR, 0, 3, 0, 2 }, VulkanLayout::UNDEFINED));
    EXPECT_TRUE(state->isInLayout({ COLOR, 0, 3, 0, 1 }, VulkanLayout::UNDEFINED));
    EXPECT_TRUE(state->isInLayout({ COLOR, 0, 2, 0, 2 }, VulkanLayout::UNDEFINED));
    EXPECT_TRUE(state->isInLayout({ COLOR, 2, 1, 1, 1 }, VulkanLayout::FRAG_READ));
}

// A slice of a 3D image is designated by its layer, although the image has only one.
TEST_F(VulkanTextureStateTest, SlicesOf3DImageShareTheLayoutOfItsOnlyLayer) {
    auto state = createState(/*levels=*/3, /*layers=*/1, VK_IMAGE_VIEW_TYPE_3D);
    state->setLayout({ COLOR, 0, 3, 0, 1 }, VulkanLayout::FRAG_READ);
    state->setLayout({ COLOR, 1, 1, 7, 1 }, VulkanLayout::COLOR_ATTACHMENT);
    EXPECT_EQ(state->getLayout(7, 1), VulkanLayout::COLOR_ATTACHMENT);
    EXPECT_EQ(state->getLayout(0, 1), VulkanLayout::COLOR_ATTACHMENT);
    EXPECT_EQ(state->getLayout(7, 0), VulkanLayout::FRAG_READ);

    auto singleLevel = createState(/*levels=*/1, /*layers=*/1, VK_IMAGE_VIEW_TYPE_3D);
    singleLevel->setLayout({ COLOR, 0, 1, 7, 1 }, VulkanLayout::COLOR_ATTACHMENT);
    EXPECT_EQ(singleLevel->getLayout(3, 0), VulkanLayout::COLOR_ATTACHMENT);
    EXPECT_TRUE(singleLevel->hasUniformLayout());
}

TEST_F(VulkanTextureStateTest, ViewsDoNotAlias) {
    constexpr VkComponentMapping SWIZZLE = { VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
    // This one reads the same channels as no swizzle at all.
    constexpr VkComponentMapping EXPLICIT_IDENTITY = { VK_COMPONENT_SWIZZLE_R,
        VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };

    auto texture = createTexture(/*levels=*/4, /*layers=*/1);
    auto swizzled = createSwizzledView(texture, SWIZZLE);
    auto identity = createSwizzledView(texture, EXPLICIT_IDENTITY);
    auto levels = createLevelView(texture, 1, 2);

    // Create the swizzled view first, to check that it is not mistaken for the primary one.
    VkImageView const swizzledView = swizzled->getView(swizzled->getPrimaryViewRange());
    VkImageView const view = texture->getView(texture->getPrimaryViewRange());
    VkImageView const levelsView = levels->getView(levels->getPrimaryViewRange());
    VkImageView const attachment =
            texture->getAttachmentView({ COLOR, 0, 1, 0, 1 }, VK_IMAGE_VIEW_TYPE_2D);
    VkImageView const arrayView =
            texture->getAttachmentView({ COLOR, 0, 4, 0, 1 }, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    EXPECT_EQ(gCreatedViewCount, 5u);
    EXPECT_EQ(gLiveViews.size(), 5u);
    std::vector<VkImageView> const views = { view, swizzledView, levelsView, attachment,
        arrayView };
    for (size_t i = 0; i < views.size(); ++i) {
        for (size_t j = i + 1; j < views.size(); ++j) {
            EXPECT_NE(views[i], views[j]) << i << " and " << j;
        }
    }

    // All of them are cached.
    EXPECT_EQ(texture->getView(texture->getPrimaryViewRange()), view);
    EXPECT_EQ(identity->getView(identity->getPrimaryViewRange()), view);
    EXPECT_EQ(swizzled->getView(swizzled->getPrimaryViewRange()), swizzledView);
    EXPECT_EQ(levels->getView(levels->getPrimaryViewRange()), levelsView);
    EXPECT_EQ(texture->getAttachmentView({ COLOR, 0, 1, 0, 1 }, VK_IMAGE_VIEW_TYPE_2D), attachment);
    EXPECT_EQ(gCreatedViewCount, 5u);
}

TEST_F(VulkanTextureStateTest, ChangingTheConversionInvalidatesEveryView) {
    auto texture = createTexture(/*levels=*/2, /*layers=*/1);
    auto levels = createLevelView(texture, 1, 1);
    VkImageView const view = texture->getView(texture->getPrimaryViewRange());
    VkImageView const levelsView = levels->getView(levels->getPrimaryViewRange());
    EXPECT_EQ(gLiveViews.size(), 2u);

    texture->setYcbcrConversion((VkSamplerYcbcrConversion) uintptr_t(0x5678));
    EXPECT_TRUE(gLiveViews.empty());
    EXPECT_NE(texture->getView(texture->getPrimaryViewRange()), view);
    EXPECT_NE(levels->getView(levels->getPrimaryViewRange()), levelsView);
    EXPECT_EQ(gLiveViews.size(), 2u);

    // Setting the same conversion again keeps the views.
    texture->setYcbcrConversion((VkSamplerYcbcrConversion) uintptr_t(0x5678));
    EXPECT_EQ(gLiveViews.size(), 2u);
}

TEST_F(VulkanTextureStateTest, ExternalImageIsRetainedWithoutStagingBuffer) {
    struct FakeImage : public Platform::ExternalImage {
        explicit FakeImage(bool* destroyed) : destroyed(destroyed) {}
        ~FakeImage() noexcept override { *destroyed = true; }
        bool* const destroyed;
    };

    bool isDestroyed = false;
    auto* const image = new FakeImage(&isDestroyed);
    auto texture = createTexture(1, 1, Platform::ExternalImageHandle(image));
    EXPECT_FALSE(isDestroyed);
    EXPECT_FALSE(texture->isYUVStaging());
    EXPECT_EQ(texture->getYUVStagingHandle().get(), image);

    auto other = createTexture(1, 1);
    EXPECT_FALSE(other->isYUVStaging());
    EXPECT_FALSE(other->getYUVStagingHandle());
    EXPECT_EQ(other->getYUVStagingBufferSize(), 0u);

    texture = other;
    mResourceManager.drain();
    EXPECT_TRUE(isDestroyed);
}

TEST_F(VulkanLayerRenderingTest, EachDepthLayerIsTransitionedOnItsOwn) {
    auto depth = createDepthArray();
    // A layer count of 0 also means a single layer.
    Handle<HwRenderTarget> const targets[] = { createDepthTarget(depth, 0, 0),
        createDepthTarget(depth, 1, 1) };
    takeBarriers();

    // The first pass into each layer finds it ready, whatever happened to the other layer.
    clear(targets[1], TargetBufferFlags::DEPTH);
    EXPECT_TRUE(getLayersMadeDepthAttachment(takeBarriers()).empty());
    // From now on, a pass needs to transition its own layer, and only that one.
    clear(targets[1], TargetBufferFlags::DEPTH);
    EXPECT_EQ(getLayersMadeDepthAttachment(takeBarriers()), std::vector<uint32_t>{ 1 });
    clear(targets[0], TargetBufferFlags::DEPTH);
    EXPECT_TRUE(getLayersMadeDepthAttachment(takeBarriers()).empty());
    clear(targets[1], TargetBufferFlags::DEPTH);
    EXPECT_EQ(getLayersMadeDepthAttachment(takeBarriers()), std::vector<uint32_t>{ 1 });
    clear(targets[0], TargetBufferFlags::DEPTH);
    EXPECT_EQ(getLayersMadeDepthAttachment(takeBarriers()), std::vector<uint32_t>{ 0 });
}

TEST_F(VulkanLayerRenderingTest, MultiviewPassTransitionsTheLayersThatNeedIt) {
    if (!getDriverApi().isStereoSupported()) {
        GTEST_SKIP() << "Multiview is not supported";
    }
    auto depth = createDepthArray();
    auto secondLayer = createDepthTarget(depth, 1);
    auto bothLayers = createDepthTarget(depth, 0, 2);
    clear(secondLayer, TargetBufferFlags::DEPTH);
    takeBarriers();

    // The first layer is ready, but not the second one.
    clear(bothLayers, TargetBufferFlags::DEPTH);
    EXPECT_EQ(getLayersMadeDepthAttachment(takeBarriers()), std::vector<uint32_t>{ 1 });
}

TEST_F(VulkanLayerRenderingTest, BarriersOf3DImagesUseItsOnlyLayer) {
    DriverApi& api = getDriverApi();
    auto texture = addCleanup(api.createTexture(SamplerType::SAMPLER_3D, 1, TextureFormat::RGBA8, 1,
            SIZE, SIZE, 4, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE));
    auto slice = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0, SIZE, SIZE, 1, 1,
            {{ texture, 0, 2 }}, {}, {}));
    auto slices = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1, SIZE, SIZE, 1, 1,
            {{ texture, 0, 1 }, { texture, 0, 3 }}, {}, {}));

    VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    auto const checkBarriers = [&layout](std::vector<VkImageMemoryBarrier> const& barriers) {
        // At least one to render into the image, and another one to sample it.
        EXPECT_GE(barriers.size(), 2u);
        for (VkImageMemoryBarrier const& barrier: barriers) {
            EXPECT_EQ(barrier.subresourceRange.baseArrayLayer, 0u);
            EXPECT_EQ(barrier.subresourceRange.layerCount, 1u);
            EXPECT_EQ(barrier.oldLayout, layout);
            layout = barrier.newLayout;
        }
        EXPECT_EQ(layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    };

    takeBarriers();
    clear(slice, TargetBufferFlags::COLOR0);
    checkBarriers(takeBarriers());

    // The slices share the same layout, so they must not be transitioned independently.
    clear(slices, TargetBufferFlags::COLOR0 | TargetBufferFlags::COLOR1);
    checkBarriers(takeBarriers());
}

TEST_F(VulkanLayerRenderingTest, EveryLayerOfALargeArrayIsInitialized) {
    DriverApi& api = getDriverApi();
    if (api.getMaxArrayTextureLayers() < 300) {
        GTEST_SKIP() << "The device does not support enough layers";
    }
    takeBarriers();
    auto const getTransitionedLayerCount = [&](SamplerType target, uint32_t depth) {
        addCleanup(api.createTexture(target, 1, TextureFormat::RGBA8, 1, 4, 4, depth,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE));
        auto const barriers = takeBarriers();
        EXPECT_EQ(barriers.size(), 1u);
        return barriers.empty() ? 0u : barriers[0].subresourceRange.layerCount;
    };
    EXPECT_EQ(getTransitionedLayerCount(SamplerType::SAMPLER_2D_ARRAY, 300), 300u);
    EXPECT_EQ(getTransitionedLayerCount(SamplerType::SAMPLER_CUBEMAP_ARRAY, 43), 258u);
}

} // namespace test
