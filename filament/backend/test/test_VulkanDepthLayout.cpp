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

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanStagePool.h"
#include "vulkan/VulkanTexture.h"

#include <private/filament/SamplerInterfaceBlock.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <gtest/gtest.h>

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

struct RecordedImageBarrier {
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    VkAccessFlags srcAccessMask = 0;
    VkAccessFlags dstAccessMask = 0;
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VkImageSubresourceRange subresourceRange = {};
    uint32_t endRenderPassEpoch = 0;
};

struct RecordedImageViewCreate {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageSubresourceRange subresourceRange = {};
};

// RAII interceptor for bluevk::vkCmdPipelineBarrier and bluevk::vkCmdEndRenderPass.
// Safe on BackendTest because executeCommands() runs synchronously on the test thread.
class ScopedBarrierRecorder {
public:
    explicit ScopedBarrierRecorder(bool forwardToDriver = true)
        : mForwardToDriver(forwardToDriver),
          mOrigBarrier(bluevk::vkCmdPipelineBarrier),
          mOrigEndRenderPass(bluevk::vkCmdEndRenderPass) {
        assert(sInstance == nullptr);
        sInstance = this;
        bluevk::vkCmdPipelineBarrier = &onPipelineBarrier;
        if (mForwardToDriver) {
            bluevk::vkCmdEndRenderPass = &onEndRenderPass;
        }
    }

    ~ScopedBarrierRecorder() {
        bluevk::vkCmdPipelineBarrier = mOrigBarrier;
        bluevk::vkCmdEndRenderPass = mOrigEndRenderPass;
        sInstance = nullptr;
    }

    ScopedBarrierRecorder(ScopedBarrierRecorder const&) = delete;
    ScopedBarrierRecorder& operator=(ScopedBarrierRecorder const&) = delete;

    void clear() {
        mBarriers.clear();
        mEndRenderPassEpoch = 0;
    }

    std::vector<RecordedImageBarrier> const& barriers() const { return mBarriers; }
    uint32_t endRenderPassEpoch() const { return mEndRenderPassEpoch; }

private:
    static VKAPI_ATTR void VKAPI_CALL onPipelineBarrier(VkCommandBuffer commandBuffer,
            VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
            VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
            const VkMemoryBarrier* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
            const VkBufferMemoryBarrier* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
            const VkImageMemoryBarrier* pImageMemoryBarriers) {
        auto* self = sInstance;
        for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
            auto const& b = pImageMemoryBarriers[i];
            self->mBarriers.push_back(RecordedImageBarrier{
                .srcStageMask = srcStageMask,
                .dstStageMask = dstStageMask,
                .srcAccessMask = b.srcAccessMask,
                .dstAccessMask = b.dstAccessMask,
                .oldLayout = b.oldLayout,
                .newLayout = b.newLayout,
                .image = b.image,
                .subresourceRange = b.subresourceRange,
                .endRenderPassEpoch = self->mEndRenderPassEpoch,
            });
        }
        if (self->mForwardToDriver && self->mOrigBarrier) {
            self->mOrigBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                    memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount,
                    pBufferMemoryBarriers, imageMemoryBarrierCount, pImageMemoryBarriers);
        }
    }

    static VKAPI_ATTR void VKAPI_CALL onEndRenderPass(VkCommandBuffer commandBuffer) {
        auto* self = sInstance;
        if (self->mForwardToDriver && self->mOrigEndRenderPass) {
            self->mOrigEndRenderPass(commandBuffer);
        }
        self->mEndRenderPassEpoch++;
    }

    static inline ScopedBarrierRecorder* sInstance = nullptr;
    bool mForwardToDriver = true;
    PFN_vkCmdPipelineBarrier mOrigBarrier = nullptr;
    PFN_vkCmdEndRenderPass mOrigEndRenderPass = nullptr;
    std::vector<RecordedImageBarrier> mBarriers;
    uint32_t mEndRenderPassEpoch = 0;
};

class ScopedImageViewRecorder {
public:
    ScopedImageViewRecorder() : mOrigCreateImageView(bluevk::vkCreateImageView) {
        assert(sInstance == nullptr);
        sInstance = this;
        bluevk::vkCreateImageView = &onCreateImageView;
    }

    ~ScopedImageViewRecorder() {
        bluevk::vkCreateImageView = mOrigCreateImageView;
        sInstance = nullptr;
    }

    ScopedImageViewRecorder(ScopedImageViewRecorder const&) = delete;
    ScopedImageViewRecorder& operator=(ScopedImageViewRecorder const&) = delete;

    std::vector<RecordedImageViewCreate> const& views() const { return mViews; }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL onCreateImageView(VkDevice device,
            const VkImageViewCreateInfo* pCreateInfo, const VkAllocationCallbacks* pAllocator,
            VkImageView* pView) {
        auto* self = sInstance;
        if (pCreateInfo) {
            self->mViews.push_back(RecordedImageViewCreate{
                .image = pCreateInfo->image,
                .format = pCreateInfo->format,
                .subresourceRange = pCreateInfo->subresourceRange,
            });
        }
        return self->mOrigCreateImageView(device, pCreateInfo, pAllocator, pView);
    }

    static inline ScopedImageViewRecorder* sInstance = nullptr;
    PFN_vkCreateImageView mOrigCreateImageView = nullptr;
    std::vector<RecordedImageViewCreate> mViews;
};

bool isDepthOrStencilAspect(VkImageAspectFlags aspect) {
    return (aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0;
}

void expectSameLayoutDepthAttachmentBarrier(RecordedImageBarrier const& b) {
    constexpr VkPipelineStageFlags kDepthStages =
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    EXPECT_EQ(b.oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(b.srcStageMask, kDepthStages);
    EXPECT_EQ(b.dstStageMask, kDepthStages);
    EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    EXPECT_EQ(b.dstAccessMask,
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
}

// Covers the center pixel (32, 32) while leaving corner (0, 0) untouched.
std::string const kCenterNearVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.25, 1.0);
}
)");

// Covers the entire viewport at depth 0.75 (behind kCenterNearVertexShader at 0.25).
std::string const kFullscreenFarVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 2.0 + vec2(1.0, 1.0), 0.75, 1.0);
}
)");

std::string const kGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

std::string const kBlueFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 0.0, 1.0, 1.0);
}
)");

std::string const kSampleDepthAtFragCoordFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
layout(set = 0, binding = 0) uniform sampler2D test_tex;
void main() {
    float d = texelFetch(test_tex, ivec2(gl_FragCoord.xy), 0).r;
    fragColor = vec4(d, d, d, 1.0);
}
)");

// Helper that constructs a lightweight non-owning VulkanTexture (no VkDevice calls on teardown)
// for pure unit tests of transitionLayout() and fallback barrier masks.
fvkmemory::resource_ptr<VulkanTexture> makeUnitTestTexture(VulkanContext const& context,
        fvkmemory::ResourceManager& resourceManager, VulkanStagePool& stagePool,
        VkImage fakeImage, VkFormat format, uint8_t levels, uint32_t depth, TextureUsage usage) {
    return fvkmemory::resource_ptr<VulkanTexture>::construct(&resourceManager, context,
            VK_NULL_HANDLE /* device */, VK_NULL_HANDLE /* allocator */, &resourceManager,
            nullptr /* commands */, fakeImage, VK_NULL_HANDLE /* memory */, format,
            VK_NULL_HANDLE /* ycbcr */, VK_NULL_HANDLE /* stagingMemory */,
            VK_NULL_HANDLE /* stagingBuffer */, Platform::ExternalImageHandle(), levels,
            uint8_t(1) /* samples */, 32u, 32u, depth, usage, stagePool);
}

} // anonymous namespace

// Verifies VulkanLayout::DEPTH_SAMPLER maps to VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
// and that getVkTransition() produces depth/stencil-aware stage and access masks.
TEST(VulkanDepthLayoutUnitTest, DepthSamplerLayoutAndTransitionMasks) {
    EXPECT_EQ(fvkutils::getVkLayout(VulkanLayout::DEPTH_SAMPLER),
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_NE(fvkutils::getVkLayout(VulkanLayout::DEPTH_SAMPLER), VK_IMAGE_LAYOUT_GENERAL);

    ScopedBarrierRecorder recorder(/* forwardToDriver */ false);
    VkImage const fakeImage = reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x1001));
    VkCommandBuffer const fakeCmdBuf =
            reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2001));
    VkImageSubresourceRange const range = {
        .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };

    ASSERT_TRUE(fvkutils::transitionLayout(fakeCmdBuf, {
        .image = fakeImage,
        .oldLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT,
        .newLayout = VulkanLayout::DEPTH_SAMPLER,
        .subresources = range,
    }));
    ASSERT_TRUE(fvkutils::transitionLayout(fakeCmdBuf, {
        .image = fakeImage,
        .oldLayout = VulkanLayout::DEPTH_SAMPLER,
        .newLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT,
        .subresources = range,
    }));

    ASSERT_EQ(recorder.barriers().size(), 2u);

    constexpr VkPipelineStageFlags kDepthSamplerStages =
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkPipelineStageFlags kDepthAttachStages =
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;

    auto const& toSampler = recorder.barriers()[0];
    EXPECT_EQ(toSampler.oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(toSampler.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(toSampler.srcStageMask, kDepthAttachStages);
    EXPECT_EQ(toSampler.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    EXPECT_EQ(toSampler.dstStageMask, kDepthSamplerStages);
    EXPECT_EQ(toSampler.dstAccessMask,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);

    auto const& toAttachment = recorder.barriers()[1];
    EXPECT_EQ(toAttachment.oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(toAttachment.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(toAttachment.srcStageMask, kDepthSamplerStages);
    EXPECT_EQ(toAttachment.srcAccessMask,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);
    EXPECT_EQ(toAttachment.dstStageMask, kDepthAttachStages);
    EXPECT_EQ(toAttachment.dstAccessMask,
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
}

// Verifies VulkanAttachment::isDepthStencil() classifies depth-only, stencil-only, and combined
// depth-stencil formats as depth/stencil, color formats (or null) as non-depth-stencil, and clamps
// layerCount == 0 to 1 in getSubresourceRange().
TEST(VulkanDepthLayoutUnitTest, AttachmentIsDepthStencilClassification) {
    VulkanContext const context;
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, true);
    VulkanStagePool stagePool(VK_NULL_HANDLE, &resourceManager, nullptr, VK_NULL_HANDLE, nullptr);

    {
        auto depthTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x101)), VK_FORMAT_D32_SFLOAT, 1,
                1, TextureUsage::DEPTH_ATTACHMENT);
        auto stencilTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x102)), VK_FORMAT_S8_UINT, 1, 1,
                TextureUsage::STENCIL_ATTACHMENT);
        auto combinedTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x103)),
                VK_FORMAT_D32_SFLOAT_S8_UINT, 1, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT);
        auto colorTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x104)), VK_FORMAT_R8G8B8A8_UNORM,
                1, 1, TextureUsage::COLOR_ATTACHMENT);

        VulkanAttachment nullAtt = {};
        VulkanAttachment depthAtt = { .texture = depthTex };
        VulkanAttachment stencilAtt = { .texture = stencilTex };
        VulkanAttachment combinedAtt = { .texture = combinedTex };
        VulkanAttachment colorAtt = { .texture = colorTex };

        EXPECT_FALSE(nullAtt.isDepthStencil());
        EXPECT_TRUE(depthAtt.isDepth());
        EXPECT_TRUE(depthAtt.isDepthStencil());
        EXPECT_FALSE(stencilAtt.isDepth());
        EXPECT_TRUE(stencilAtt.isDepthStencil());
        EXPECT_TRUE(combinedAtt.isDepth());
        EXPECT_TRUE(combinedAtt.isDepthStencil());
        EXPECT_FALSE(colorAtt.isDepth());
        EXPECT_FALSE(colorAtt.isDepthStencil());

        // DriverApi callers may pass layerCount == 0 for non-multiview targets; getSubresourceRange
        // must clamp layerCount to at least 1 so barriers and layout tracking remain valid.
        VulkanAttachment zeroLayerAtt = {
            .texture = depthTex,
            .level = 0,
            .layerCount = 0,
            .layer = 0,
        };
        EXPECT_EQ(zeroLayerAtt.getSubresourceRange().layerCount, 1u);
    }

    resourceManager.drain();
    resourceManager.terminate();
}

// Verifies samplerToAttachmentBarrier(), attachmentToSamplerBarrier(), and depthAttachmentBarrier()
// emit depth/stencil stage and access masks for depth/stencil aspects and color masks for color.
TEST(VulkanDepthLayoutUnitTest, FallbackBarriersAreAspectAware) {
    VulkanContext const context;
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, true);
    VulkanStagePool stagePool(VK_NULL_HANDLE, &resourceManager, nullptr, VK_NULL_HANDLE, nullptr);

    ScopedBarrierRecorder recorder(/* forwardToDriver */ false);
    VkCommandBuffer const fakeCmdBuf =
            reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2002));

    {
        auto depthTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x201)), VK_FORMAT_D32_SFLOAT, 1,
                1, TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);
        auto stencilTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x202)), VK_FORMAT_S8_UINT, 1, 1,
                TextureUsage::STENCIL_ATTACHMENT | TextureUsage::SAMPLEABLE);
        auto colorTex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x203)), VK_FORMAT_R8G8B8A8_UNORM,
                1, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::SAMPLEABLE);

        VkImageSubresourceRange const depthRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        VkImageSubresourceRange const stencilRange = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1 };
        VkImageSubresourceRange const colorRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

        depthTex->setLayout(depthRange, VulkanLayout::DEPTH_SAMPLER);
        stencilTex->setLayout(stencilRange, VulkanLayout::DEPTH_SAMPLER);
        colorTex->setLayout(colorRange, VulkanLayout::FRAG_READ);

        depthTex->samplerToAttachmentBarrier(fakeCmdBuf, depthRange);
        depthTex->attachmentToSamplerBarrier(fakeCmdBuf, depthRange);
        stencilTex->samplerToAttachmentBarrier(fakeCmdBuf, stencilRange);
        stencilTex->attachmentToSamplerBarrier(fakeCmdBuf, stencilRange);
        colorTex->samplerToAttachmentBarrier(fakeCmdBuf, colorRange);
        colorTex->attachmentToSamplerBarrier(fakeCmdBuf, colorRange);
        depthTex->depthAttachmentBarrier(fakeCmdBuf, depthRange);

        ASSERT_EQ(recorder.barriers().size(), 7u);

        constexpr VkPipelineStageFlags kDepthShaderStages =
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        constexpr VkPipelineStageFlags kDepthAttachStages =
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;

        // Depth: sampler -> attachment
        EXPECT_EQ(recorder.barriers()[0].srcStageMask, kDepthShaderStages);
        EXPECT_EQ(recorder.barriers()[0].dstStageMask, kDepthAttachStages);
        EXPECT_EQ(recorder.barriers()[0].srcAccessMask, VK_ACCESS_SHADER_READ_BIT);
        EXPECT_EQ(recorder.barriers()[0].dstAccessMask,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        // Depth: attachment -> sampler
        EXPECT_EQ(recorder.barriers()[1].srcStageMask, kDepthAttachStages);
        EXPECT_EQ(recorder.barriers()[1].dstStageMask, kDepthShaderStages);
        EXPECT_EQ(recorder.barriers()[1].srcAccessMask,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        EXPECT_EQ(recorder.barriers()[1].dstAccessMask, VK_ACCESS_SHADER_READ_BIT);

        // Stencil-only: sampler -> attachment and attachment -> sampler
        EXPECT_EQ(recorder.barriers()[2].srcStageMask, kDepthShaderStages);
        EXPECT_EQ(recorder.barriers()[2].dstStageMask, kDepthAttachStages);
        EXPECT_EQ(recorder.barriers()[2].dstAccessMask,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        EXPECT_EQ(recorder.barriers()[3].srcStageMask, kDepthAttachStages);
        EXPECT_EQ(recorder.barriers()[3].dstStageMask, kDepthShaderStages);
        EXPECT_EQ(recorder.barriers()[3].srcAccessMask,
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        // Color: sampler -> attachment and attachment -> sampler
        EXPECT_EQ(recorder.barriers()[4].srcStageMask, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        EXPECT_EQ(recorder.barriers()[4].dstStageMask,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        EXPECT_EQ(recorder.barriers()[4].dstAccessMask,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        EXPECT_EQ(recorder.barriers()[5].srcStageMask,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
        EXPECT_EQ(recorder.barriers()[5].dstStageMask, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
        EXPECT_EQ(recorder.barriers()[5].srcAccessMask, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

        // Depth: same-layout attachment -> attachment
        expectSameLayoutDepthAttachmentBarrier(recorder.barriers()[6]);
    }

    resourceManager.drain();
    resourceManager.terminate();
}

// Verifies VulkanTexture::transitionLayout() transitions every differing (layer, mip) slice when
// subresources have mixed layouts, catching the `||` short-circuit bug.
TEST(VulkanDepthLayoutUnitTest, SliceBySliceTransitionCoversAllDifferingSlices) {
    VulkanContext const context;
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, true);
    VulkanStagePool stagePool(VK_NULL_HANDLE, &resourceManager, nullptr, VK_NULL_HANDLE, nullptr);

    ScopedBarrierRecorder recorder(/* forwardToDriver */ false);
    VkCommandBuffer const fakeCmdBuf =
            reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x2003));

    {
        // 3 layers x 2 mips = 6 slices.
        auto tex = makeUnitTestTexture(context, resourceManager, stagePool,
                reinterpret_cast<VkImage>(static_cast<uintptr_t>(0x301)), VK_FORMAT_D32_SFLOAT,
                /* levels */ 2, /* depth */ 3,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);

        // Start all slices in DEPTH_STENCIL_ATTACHMENT, then put 2 slices already in DEPTH_SAMPLER
        // so 4 slices across multiple layers and mips still need transitioning.
        VkImageSubresourceRange const allRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 2, 0, 3 };
        tex->setLayout(allRange, VulkanLayout::DEPTH_STENCIL_ATTACHMENT);
        tex->setLayout({ VK_IMAGE_ASPECT_DEPTH_BIT, 1, 1, 0, 1 }, VulkanLayout::DEPTH_SAMPLER);
        tex->setLayout({ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 1, 1 }, VulkanLayout::DEPTH_SAMPLER);

        ASSERT_TRUE(tex->transitionLayout(fakeCmdBuf, allRange, VulkanLayout::DEPTH_SAMPLER));

        // Exactly the 4 slices that were in DEPTH_STENCIL_ATTACHMENT must transition:
        // (layer=0, mip=0), (layer=1, mip=1), (layer=2, mip=0), (layer=2, mip=1).
        ASSERT_EQ(recorder.barriers().size(), 4u);
        std::vector<std::pair<uint32_t, uint32_t>> transitioned;
        for (auto const& b: recorder.barriers()) {
            EXPECT_EQ(b.oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            EXPECT_EQ(b.subresourceRange.layerCount, 1u);
            EXPECT_EQ(b.subresourceRange.levelCount, 1u);
            transitioned.emplace_back(b.subresourceRange.baseArrayLayer,
                    b.subresourceRange.baseMipLevel);
        }
        std::vector<std::pair<uint32_t, uint32_t>> const expected = {
            { 0, 0 }, { 1, 1 }, { 2, 0 }, { 2, 1 }
        };
        EXPECT_EQ(transitioned, expected);

        for (uint32_t layer = 0; layer < 3; ++layer) {
            for (uint32_t level = 0; level < 2; ++level) {
                EXPECT_EQ(tex->getLayout(layer, level), VulkanLayout::DEPTH_SAMPLER);
            }
        }
    }

    resourceManager.drain();
    resourceManager.terminate();
}

class VulkanDepthLayoutTest : public BackendTest {
protected:
    VulkanDepthLayoutTest() = default;
    explicit VulkanDepthLayoutTest(Platform::DriverConfig const& config) : BackendTest(config) {}

    static constexpr uint32_t kSize = 64;

    bool supportsFormatFeatures(VkFormat format, VkFormatFeatureFlags required) {
        auto* vkPlatform = static_cast<VulkanPlatform*>(getPlatform());
        VkFormatProperties props = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(
                vkPlatform->getPhysicalDevice(), format, &props);
        return (props.optimalTilingFeatures & required) == required;
    }

    bool pickSampleableDepthStencilFormat(TextureFormat& outTexFormat, VkFormat& outVkFormat) {
        constexpr VkFormatFeatureFlags kRequired =
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if (supportsFormatFeatures(VK_FORMAT_D32_SFLOAT_S8_UINT, kRequired)) {
            outTexFormat = TextureFormat::DEPTH32F_STENCIL8;
            outVkFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
            return true;
        }
        if (supportsFormatFeatures(VK_FORMAT_D24_UNORM_S8_UINT, kRequired)) {
            outTexFormat = TextureFormat::DEPTH24_STENCIL8;
            outVkFormat = VK_FORMAT_D24_UNORM_S8_UINT;
            return true;
        }
        return false;
    }

    Handle<HwSwapChain> createHeadless() {
        DriverApi& api = getDriverApi();
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        api.makeCurrent(swapChain, swapChain);
        return swapChain;
    }

    Handle<HwTexture> createColorTexture(TextureUsage usage = TextureUsage::COLOR_ATTACHMENT |
            TextureUsage::SAMPLEABLE | TextureUsage::BLIT_SRC) {
        return addCleanup(getDriverApi().createTexture(
                SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8, 1, kSize, kSize, 1, usage));
    }

    Handle<HwTexture> createDepthTexture(TextureFormat format, TextureUsage usage,
            SamplerType target = SamplerType::SAMPLER_2D, uint32_t depth = 1, uint8_t levels = 1) {
        return addCleanup(getDriverApi().createTexture(
                target, levels, format, 1, kSize, kSize, depth, usage));
    }

    RenderPassParams makePass(TargetBufferFlags clear, TargetBufferFlags discardStart,
            TargetBufferFlags discardEnd, math::double4 clearColor = { 0.0, 0.0, 0.0, 1.0 },
            uint8_t readOnlyDepthStencil = 0) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = discardStart;
        params.flags.discardEnd = discardEnd;
        params.viewport = { 0, 0, kSize, kSize };
        params.clearColor = clearColor;
        params.clearDepth = 1.0;
        params.clearStencil = 0;
        params.readOnlyDepthStencil = readOnlyDepthStencil;
        return params;
    }

    PipelineState makePipeline(Shader const& shader, TrianglePrimitive const& triangle) const {
        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();
        return ps;
    }

    void drawTriangle(PipelineState const& ps, TrianglePrimitive const& triangle) {
        DriverApi& api = getDriverApi();
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
    }

    void queueReadback(Handle<HwRenderTarget> rt, std::vector<uint8_t>& out, bool& done) {
        out.assign(kSize * kSize * 4, 0);
        struct CallbackState {
            bool* done;
        };
        auto* state = new CallbackState{ &done };
        PixelBufferDescriptor pbd(out.data(), out.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) {
                    auto* s = static_cast<CallbackState*>(user);
                    *s->done = true;
                    delete s;
                },
                state);
        getDriverApi().readPixels(rt, 0, 0, kSize, kSize, std::move(pbd));
    }

    static void expectPixel(std::vector<uint8_t> const& pixels, uint32_t x, uint32_t y,
            uint8_t r, uint8_t g, uint8_t b, uint8_t tol = 2) {
        size_t const idx = (size_t(y) * kSize + x) * 4;
        ASSERT_LT(idx + 3, pixels.size());
        EXPECT_NEAR(pixels[idx + 0], r, tol) << "at (" << x << "," << y << ") red";
        EXPECT_NEAR(pixels[idx + 1], g, tol) << "at (" << x << "," << y << ") green";
        EXPECT_NEAR(pixels[idx + 2], b, tol) << "at (" << x << "," << y << ") blue";
    }
};

// Depth write -> depth sample -> depth reload must transition exclusively between
// DEPTH_STENCIL_ATTACHMENT_OPTIMAL and DEPTH_STENCIL_READ_ONLY_OPTIMAL (never GENERAL) and produce
// exact rendered and sampled pixels.
TEST_F(VulkanDepthLayoutTest, DepthWriteSampleReloadUsesReadOnlyOptimal) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader nearShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kCenterNearVertexShader,
        .fragmentShader = kGreenFragmentShader,
        .uniforms = {},
    });
    Shader farShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenFarVertexShader,
        .fragmentShader = kBlueFragmentShader,
        .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
        .name = utils::CString("test_tex"),
        .type = SamplerType::SAMPLER_2D,
        .format = SamplerFormat::FLOAT,
        .multisample = false,
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenFarVertexShader,
        .fragmentShader = kSampleDepthAtFragCoordFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    flushAndWait();

    ScopedBarrierRecorder recorder;

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ colorTex }}, { depthTex }, {}));

    auto scratchColor = createColorTexture();
    auto scratchRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ scratchColor }}, {}, {}));

    PipelineState nearPs = makePipeline(nearShader, triangle);
    nearPs.rasterState.depthWrite = true;
    nearPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState farPs = makePipeline(farShader, triangle);
    farPs.rasterState.depthWrite = false;
    farPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, depthTex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST,
    });

    auto const pass1 = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
            { 1.0, 0.0, 0.0, 1.0 });
    auto const pass2 = makePass(TargetBufferFlags::COLOR0, TargetBufferFlags::COLOR0,
            TargetBufferFlags::NONE);
    auto const pass3 = makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
            TargetBufferFlags::DEPTH);

    std::vector<uint8_t> rtPixels;
    std::vector<uint8_t> samplePixels;
    bool rtDone = false;
    bool sampleDone = false;

    {
        RenderFrame frame(api);

        // Pass 1: write near triangle (z=0.25) and keep depth for sampling.
        api.beginRenderPass(rt, pass1);
        drawTriangle(nearPs, triangle);
        api.endRenderPass();

        // Pass 2: sample depthTex into scratchRt.
        api.beginRenderPass(scratchRt, pass2);
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        // Pass 3: reload depth and draw far triangle (z=0.75). Even with discardEnd=DEPTH, a
        // sampleable depth texture returns to DEPTH_STENCIL_READ_ONLY_OPTIMAL at pass end to
        // preserve its descriptor layout invariant.
        api.beginRenderPass(rt, pass3);
        drawTriangle(farPs, triangle);
        api.endRenderPass();

        queueReadback(rt, rtPixels, rtDone);
        queueReadback(scratchRt, samplePixels, sampleDone);
        api.commit(swapChain);
    }
    flushAndWait();

    std::vector<RecordedImageBarrier> depthBarriers;
    for (auto const& b: recorder.barriers()) {
        if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
            EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_GENERAL);
            depthBarriers.push_back(b);
        }
    }

    // Expected depth transitions:
    // 0: creation (UNDEFINED -> DEPTH_STENCIL_READ_ONLY_OPTIMAL), epoch 0
    // 1: pass 1 begin (DEPTH_STENCIL_READ_ONLY_OPTIMAL -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL), epoch 0
    // 2: pass 1 end (DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> DEPTH_STENCIL_READ_ONLY_OPTIMAL), epoch 1
    // 3: pass 3 begin (DEPTH_STENCIL_READ_ONLY_OPTIMAL -> DEPTH_STENCIL_ATTACHMENT_OPTIMAL), epoch 2
    // 4: pass 3 end (DEPTH_STENCIL_ATTACHMENT_OPTIMAL -> DEPTH_STENCIL_READ_ONLY_OPTIMAL), epoch 3
    ASSERT_EQ(depthBarriers.size(), 5u);
    EXPECT_EQ(depthBarriers[0].oldLayout, VK_IMAGE_LAYOUT_UNDEFINED);
    EXPECT_EQ(depthBarriers[0].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(depthBarriers[1].oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(depthBarriers[1].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(depthBarriers[2].oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(depthBarriers[2].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(depthBarriers[2].endRenderPassEpoch, 1u);
    EXPECT_EQ(depthBarriers[3].oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(depthBarriers[3].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(depthBarriers[3].endRenderPassEpoch, 2u);
    EXPECT_EQ(depthBarriers[4].oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(depthBarriers[4].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(depthBarriers[4].endRenderPassEpoch, 3u);

    ASSERT_TRUE(rtDone);
    ASSERT_TRUE(sampleDone);
    expectPixel(rtPixels, 0, 0, 0, 0, 255);
    expectPixel(rtPixels, kSize / 2, kSize / 2, 0, 255, 0);

    // Center pixel in scratchRt sampled depth=0.25 -> ~64; corner sampled cleared depth=1.0 -> 255.
    uint8_t const expectedNear = static_cast<uint8_t>(std::lround(0.25 * 255.0));
    expectPixel(samplePixels, kSize / 2, kSize / 2, expectedNear, expectedNear, expectedNear, 3);
    expectPixel(samplePixels, 0, 0, 255, 255, 255, 2);
}

// Verifies back-to-back render passes on a non-sampleable depth attachment keep the image in
// DEPTH_STENCIL_ATTACHMENT_OPTIMAL (no end-of-pass transition) and emit a same-layout
// attachment-to-attachment depth barrier before the second pass to synchronize store -> load.
TEST_F(VulkanDepthLayoutTest, BackToBackNonSampleableDepthEmitsAttachmentBarrier) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader nearShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kCenterNearVertexShader,
        .fragmentShader = kGreenFragmentShader,
        .uniforms = {},
    });
    Shader farShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenFarVertexShader,
        .fragmentShader = kBlueFragmentShader,
        .uniforms = {},
    });

    auto colorTex = createColorTexture();
    auto depthTex = createDepthTexture(TextureFormat::DEPTH32F, TextureUsage::DEPTH_ATTACHMENT);
    auto rt = addCleanup(api.createRenderTarget(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
            kSize, kSize, 1, 1, {{ colorTex }}, { depthTex }, {}));
    flushAndWait();

    PipelineState nearPs = makePipeline(nearShader, triangle);
    nearPs.rasterState.depthWrite = true;
    nearPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState farPs = makePipeline(farShader, triangle);
    farPs.rasterState.depthWrite = false;
    farPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    std::vector<uint8_t> pixels;
    bool readDone = false;

    ScopedBarrierRecorder recorder;
    {
        RenderFrame frame(api);

        // Pass 1: write near triangle (z=0.25) and keep depth.
        api.beginRenderPass(rt, makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                { 1.0, 0.0, 0.0, 1.0 }));
        drawTriangle(nearPs, triangle);
        api.endRenderPass();

        // Pass 2: load depth and draw far triangle (z=0.75).
        api.beginRenderPass(rt, makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
                TargetBufferFlags::DEPTH));
        drawTriangle(farPs, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    std::vector<RecordedImageBarrier> depthBarriers;
    for (auto const& b: recorder.barriers()) {
        if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
            depthBarriers.push_back(b);
        }
    }

    // Pass 1 begin (epoch 0) and Pass 2 begin (epoch 1) each emit a same-layout depth attachment
    // barrier; Pass 1 end and Pass 2 end emit zero depth transitions (no epoch 2 barrier).
    ASSERT_EQ(depthBarriers.size(), 2u);
    EXPECT_EQ(depthBarriers[0].endRenderPassEpoch, 0u);
    expectSameLayoutDepthAttachmentBarrier(depthBarriers[0]);
    EXPECT_EQ(depthBarriers[1].endRenderPassEpoch, 1u);
    expectSameLayoutDepthAttachmentBarrier(depthBarriers[1]);

    ASSERT_TRUE(readDone);
    expectPixel(pixels, 0, 0, 0, 0, 255);
    expectPixel(pixels, kSize / 2, kSize / 2, 0, 255, 0);
}

// Verifies emitBarriersEndRenderPass() skips end-of-pass transitions for non-sampleable depth
// attachments while transitioning sampleable depth attachments to DEPTH_STENCIL_READ_ONLY_OPTIMAL
// regardless of discardEnd (preserving the descriptor layout invariant).
TEST_F(VulkanDepthLayoutTest, EndOfPassDepthTransitionsGuarded) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();

    auto nonSampleableDepth = createDepthTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT);
    auto sampleableDepth = createDepthTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);

    auto rtNonSampleable = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
            {{ colorTex }}, { nonSampleableDepth }, {}));
    auto rtSampleable = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, 1, 1,
            {{ colorTex }}, { sampleableDepth }, {}));

    flushAndWait();

    auto countEndOfPassDepthBarriers = [&](Handle<HwRenderTarget> rt,
            RenderPassParams const& params) -> uint32_t {
        ScopedBarrierRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rt, params);
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        uint32_t count = 0;
        for (auto const& b: recorder.barriers()) {
            if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
                EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
                EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_GENERAL);
                if (b.endRenderPassEpoch >= 1u) {
                    EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                    count++;
                }
            }
        }
        return count;
    };

    // 1. Non-sampleable depth with discardEnd = NONE -> no end-of-pass depth transition.
    EXPECT_EQ(countEndOfPassDepthBarriers(rtNonSampleable,
            makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH, TargetBufferFlags::NONE)),
            0u);

    // 2. Sampleable depth with discardEnd = NONE -> transitions to READ_ONLY_OPTIMAL.
    EXPECT_EQ(countEndOfPassDepthBarriers(rtSampleable,
            makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH, TargetBufferFlags::NONE)),
            1u);

    // 3. Sampleable depth with discardEnd = DEPTH -> still transitions to READ_ONLY_OPTIMAL so
    // the image stays consistent with its sampler descriptor layout.
    EXPECT_EQ(countEndOfPassDepthBarriers(rtSampleable,
            makePass(TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH, TargetBufferFlags::DEPTH)),
            1u);
}

// Verifies an MSAA render target with a 1x depth texture (which uses an internal 4x MSAA sidecar)
// never transitions the unattached 1x depth image during beginRenderPass or endRenderPass.
TEST_F(VulkanDepthLayoutTest, MsaaDepthPassDoesNotTransitionUnattached1xDepth) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    auto colorTex = createColorTexture();
    flushAndWait();

    // Capture the 1x depth texture's VkImage handle from its creation-time layout transition.
    VkImage unattached1xDepthImage = VK_NULL_HANDLE;
    Handle<HwTexture> depth1x;
    {
        ScopedBarrierRecorder creationRecorder;
        depth1x = createDepthTexture(TextureFormat::DEPTH32F,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE);
        flushAndWait();
        for (auto const& b: creationRecorder.barriers()) {
            if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
                unattached1xDepthImage = b.image;
                EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
            }
        }
    }
    ASSERT_NE(unattached1xDepthImage, VK_NULL_HANDLE);

    auto msaaRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, kSize, kSize, /* samples */ 4, 1,
            {{ colorTex }}, { depth1x }, {}));
    flushAndWait();

    // MSAA sidecar transitions to DEPTH_STENCIL_READ_ONLY_OPTIMAL (it is sampleable for manual
    // depth resolve), while the unattached 1x depth image receives ZERO barriers.
    ScopedBarrierRecorder recorder;
    {
        RenderFrame frame(api);
        api.beginRenderPass(msaaRt,
                makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                        TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                        TargetBufferFlags::NONE));
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    uint32_t sidecarEndTransitions = 0;
    for (auto const& b: recorder.barriers()) {
        EXPECT_NE(b.image, unattached1xDepthImage)
                << "Unattached 1x depth image must not be transitioned by an MSAA pass";
        if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
            EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_GENERAL);
            if (b.endRenderPassEpoch >= 1u) {
                EXPECT_EQ(b.newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
                sidecarEndTransitions++;
            }
        }
    }
    EXPECT_EQ(sidecarEndTransitions, 1u);
}

// Verifies a stencil-only STENCIL8 attachment is handled as depth/stencil rather than color, never
// gets its tracked layout overwritten with COLOR_ATTACHMENT, emits a same-layout attachment barrier
// between consecutive passes, and renders exact stencil results.
TEST_F(VulkanDepthLayoutTest, StencilOnlyAttachmentNotTreatedAsColor) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");
    if (!supportsFormatFeatures(VK_FORMAT_S8_UINT,
                VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
        GTEST_SKIP() << "Standalone VK_FORMAT_S8_UINT attachment is not supported on this device";
    }

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader centerShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kCenterNearVertexShader,
        .fragmentShader = kGreenFragmentShader,
        .uniforms = {},
    });
    Shader fullShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenFarVertexShader,
        .fragmentShader = kBlueFragmentShader,
        .uniforms = {},
    });

    auto colorTex = createColorTexture();
    auto stencilTex = createDepthTexture(TextureFormat::STENCIL8, TextureUsage::STENCIL_ATTACHMENT);
    auto rt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0 | TargetBufferFlags::STENCIL, kSize, kSize, 1, 1,
            {{ colorTex }}, {}, { stencilTex }));
    flushAndWait();

    PipelineState writeStencilPs = makePipeline(centerShader, triangle);
    writeStencilPs.rasterState.colorWrite = false;
    writeStencilPs.stencilState.stencilWrite = true;
    writeStencilPs.stencilState.front.stencilOpDepthStencilPass = StencilOperation::INCR;
    writeStencilPs.stencilState.back.stencilOpDepthStencilPass = StencilOperation::INCR;

    PipelineState testStencilPs = makePipeline(fullShader, triangle);
    testStencilPs.rasterState.colorWrite = true;
    testStencilPs.stencilState.stencilWrite = false;
    testStencilPs.stencilState.front.stencilFunc = StencilState::StencilFunction::E;
    testStencilPs.stencilState.front.ref = 0u;
    testStencilPs.stencilState.back.stencilFunc = StencilState::StencilFunction::E;
    testStencilPs.stencilState.back.ref = 0u;

    std::vector<uint8_t> pixels;
    bool readDone = false;

    ScopedBarrierRecorder recorder;
    {
        RenderFrame frame(api);

        // Pass 1: clear color (red) and stencil (0), write stencil=1 in center.
        api.beginRenderPass(rt, makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::STENCIL,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::STENCIL, TargetBufferFlags::NONE,
                { 1.0, 0.0, 0.0, 1.0 }));
        drawTriangle(writeStencilPs, triangle);
        api.endRenderPass();

        // Pass 2: load color & stencil, draw blue everywhere stencil == 0.
        api.beginRenderPass(rt, makePass(TargetBufferFlags::NONE, TargetBufferFlags::NONE,
                TargetBufferFlags::STENCIL));
        drawTriangle(testStencilPs, triangle);
        api.endRenderPass();

        queueReadback(rt, pixels, readDone);
        api.commit(swapChain);
    }
    flushAndWait();

    std::vector<RecordedImageBarrier> stencilBarriers;
    for (auto const& b: recorder.barriers()) {
        if ((b.subresourceRange.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0) {
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
            EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_GENERAL);
            stencilBarriers.push_back(b);
        }
    }

    // Non-sampleable STENCIL8 remains in DEPTH_STENCIL_ATTACHMENT_OPTIMAL with a same-layout
    // attachment-to-attachment barrier before Pass 1 (epoch 0) and before Pass 2 (epoch 1), and
    // zero end-of-pass transitions (no epoch 2 barrier).
    ASSERT_EQ(stencilBarriers.size(), 2u);
    EXPECT_EQ(stencilBarriers[0].endRenderPassEpoch, 0u);
    expectSameLayoutDepthAttachmentBarrier(stencilBarriers[0]);
    EXPECT_EQ(stencilBarriers[1].endRenderPassEpoch, 1u);
    expectSameLayoutDepthAttachmentBarrier(stencilBarriers[1]);

    ASSERT_TRUE(readDone);
    // Corner had stencil==0 -> overwritten with blue; center had stencil==1 -> stayed red.
    expectPixel(pixels, 0, 0, 0, 0, 255);
    expectPixel(pixels, kSize / 2, kSize / 2, 255, 0, 0);
}

class VulkanDepthLayoutMultiviewTest : public VulkanDepthLayoutTest {
protected:
    static Platform::DriverConfig makeMultiviewConfig() {
        Platform::DriverConfig config = BackendTest::getDriverConfig();
        config.stereoscopicType = StereoscopicType::MULTIVIEW;
        config.stereoscopicEyeCount = 3;
        return config;
    }

    VulkanDepthLayoutMultiviewTest() : VulkanDepthLayoutTest(makeMultiviewConfig()) {}
};

// Verifies multiview render passes on 3-layer SAMPLER_2D_ARRAY depth textures emit full-range
// barriers (same-layout attachment barriers for non-sampleable arrays; READ_ONLY_OPTIMAL <->
// ATTACHMENT_OPTIMAL transitions for sampleable arrays, never GENERAL).
TEST_F(VulkanDepthLayoutMultiviewTest, MultiLayerDepthBarriersCoverAllLayers) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");
    if (!getDriver().isStereoSupported()) {
        GTEST_SKIP() << "Multiview is not supported on this device";
    }

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();

    auto nonSampleableArray = createDepthTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT, SamplerType::SAMPLER_2D_ARRAY, /* depth */ 3,
            /* levels */ 1);
    auto sampleableArray = createDepthTexture(TextureFormat::DEPTH32F,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::SAMPLEABLE,
            SamplerType::SAMPLER_2D_ARRAY, /* depth */ 3, /* levels */ 1);

    auto rtNonSampleable = addCleanup(api.createRenderTarget(TargetBufferFlags::DEPTH, kSize, kSize,
            1, /* layerCount */ 3, {{}}, { nonSampleableArray, 0, 0 }, {}));
    auto rtSampleable = addCleanup(api.createRenderTarget(TargetBufferFlags::DEPTH, kSize, kSize, 1,
            /* layerCount */ 3, {{}}, { sampleableArray, 0, 0 }, {}));
    flushAndWait();

    // Non-sampleable 3-layer array: two back-to-back multiview passes emit two same-layout
    // attachment barriers covering all 3 layers, and zero end-of-pass transitions.
    {
        ScopedBarrierRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rtNonSampleable, makePass(TargetBufferFlags::DEPTH,
                    TargetBufferFlags::DEPTH, TargetBufferFlags::NONE));
            api.endRenderPass();
            api.beginRenderPass(rtNonSampleable, makePass(TargetBufferFlags::NONE,
                    TargetBufferFlags::NONE, TargetBufferFlags::DEPTH));
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        std::vector<RecordedImageBarrier> depthBarriers;
        for (auto const& b: recorder.barriers()) {
            if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
                depthBarriers.push_back(b);
            }
        }
        ASSERT_EQ(depthBarriers.size(), 2u);
        for (uint32_t i = 0; i < 2; ++i) {
            EXPECT_EQ(depthBarriers[i].endRenderPassEpoch, i);
            EXPECT_EQ(depthBarriers[i].subresourceRange.baseArrayLayer, 0u);
            EXPECT_EQ(depthBarriers[i].subresourceRange.layerCount, 3u);
            expectSameLayoutDepthAttachmentBarrier(depthBarriers[i]);
        }
    }

    // Sampleable 3-layer array: transitions all 3 layers cleanly between READ_ONLY_OPTIMAL and
    // ATTACHMENT_OPTIMAL across passes.
    {
        ScopedBarrierRecorder recorder;
        {
            RenderFrame frame(api);
            api.beginRenderPass(rtSampleable, makePass(TargetBufferFlags::DEPTH,
                    TargetBufferFlags::DEPTH, TargetBufferFlags::NONE));
            api.endRenderPass();
            api.beginRenderPass(rtSampleable, makePass(TargetBufferFlags::NONE,
                    TargetBufferFlags::NONE, TargetBufferFlags::NONE));
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();

        std::vector<RecordedImageBarrier> depthBarriers;
        for (auto const& b: recorder.barriers()) {
            if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
                EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
                EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_GENERAL);
                EXPECT_EQ(b.subresourceRange.baseArrayLayer, 0u);
                EXPECT_EQ(b.subresourceRange.layerCount, 3u);
                depthBarriers.push_back(b);
            }
        }
        ASSERT_EQ(depthBarriers.size(), 4u);
        EXPECT_EQ(depthBarriers[0].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        EXPECT_EQ(depthBarriers[1].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        EXPECT_EQ(depthBarriers[2].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        EXPECT_EQ(depthBarriers[3].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    }
}

// Verifies sampling a combined depth-stencil texture creates a depth-only VkImageView (required by
// VUID-VkDescriptorImageInfo-imageView-01976), keeps DEPTH | STENCIL for framebuffer attachment
// views and layout barriers, and samples the exact written depth value.
TEST_F(VulkanDepthLayoutTest, CombinedDepthStencilSampleableViewUsesDepthAspectOnly) {
    SKIP_IF_NOT(Backend::VULKAN, "Vulkan-specific depth layout test");

    TextureFormat dsFormat = TextureFormat::DEPTH32F_STENCIL8;
    VkFormat dsVkFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
    if (!pickSampleableDepthStencilFormat(dsFormat, dsVkFormat)) {
        GTEST_SKIP() << "No combined depth-stencil format supports attachment + sampling";
    }

    DriverApi& api = getDriverApi();
    auto swapChain = createHeadless();
    TrianglePrimitive triangle(api);

    Shader nearShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kCenterNearVertexShader,
        .fragmentShader = kGreenFragmentShader,
        .uniforms = {},
    });
    SamplerInterfaceBlock::SamplerInfo const depthSamplerInfo{
        .name = utils::CString("test_tex"),
        .type = SamplerType::SAMPLER_2D,
        .format = SamplerFormat::FLOAT,
        .multisample = false,
    };
    Shader sampleDepthShader(api, *mCleanup, ShaderConfig{
        .vertexShader = kFullscreenFarVertexShader,
        .fragmentShader = kSampleDepthAtFragCoordFragmentShader,
        .uniforms = {{ "test_tex", DescriptorType::SAMPLER_2D_FLOAT, depthSamplerInfo }},
    });

    flushAndWait();

    ScopedBarrierRecorder barrierRecorder;
    ScopedImageViewRecorder viewRecorder;

    auto dsTex = createDepthTexture(dsFormat,
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT |
                    TextureUsage::SAMPLEABLE);
    auto depthRt = addCleanup(api.createRenderTarget(TargetBufferFlags::DEPTH_AND_STENCIL, kSize,
            kSize, 1, 1, {{}}, { dsTex }, { dsTex }));

    auto scratchColor = createColorTexture();
    auto scratchRt = addCleanup(api.createRenderTarget(
            TargetBufferFlags::COLOR0, kSize, kSize, 1, 1, {{ scratchColor }}, {}, {}));

    PipelineState writeDepthPs = makePipeline(nearShader, triangle);
    writeDepthPs.rasterState.colorWrite = false;
    writeDepthPs.rasterState.depthWrite = true;
    writeDepthPs.rasterState.depthFunc = RasterState::DepthFunc::L;

    PipelineState const samplePs = makePipeline(sampleDepthShader, triangle);
    DescriptorSetHandle const ds = sampleDepthShader.createDescriptorSet(api);
    api.updateDescriptorSetTexture(ds, 0, dsTex, SamplerParams{
        .filterMag = SamplerMagFilter::NEAREST,
        .filterMin = SamplerMinFilter::NEAREST,
    });

    std::vector<uint8_t> samplePixels;
    bool sampleDone = false;
    {
        RenderFrame frame(api);

        api.beginRenderPass(depthRt, makePass(TargetBufferFlags::DEPTH_AND_STENCIL,
                TargetBufferFlags::DEPTH_AND_STENCIL, TargetBufferFlags::NONE));
        drawTriangle(writeDepthPs, triangle);
        api.endRenderPass();

        api.beginRenderPass(scratchRt, makePass(TargetBufferFlags::COLOR0,
                TargetBufferFlags::COLOR0, TargetBufferFlags::NONE));
        api.bindDescriptorSet(ds, 0, {});
        drawTriangle(samplePs, triangle);
        api.endRenderPass();

        queueReadback(scratchRt, samplePixels, sampleDone);
        api.commit(swapChain);
    }
    flushAndWait();

    constexpr VkImageAspectFlags DEPTH_AND_STENCIL =
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;

    bool sawAttachmentView = false;
    bool sawSampledDepthOnlyView = false;
    for (auto const& v: viewRecorder.views()) {
        if (v.format == dsVkFormat) {
            if (v.subresourceRange.aspectMask == DEPTH_AND_STENCIL) {
                sawAttachmentView = true;
            } else if (v.subresourceRange.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT) {
                sawSampledDepthOnlyView = true;
            }
        }
    }
    EXPECT_TRUE(sawAttachmentView);
    EXPECT_TRUE(sawSampledDepthOnlyView);

    bool sawReadOnlyTransition = false;
    for (auto const& b: barrierRecorder.barriers()) {
        if (isDepthOrStencilAspect(b.subresourceRange.aspectMask)) {
            EXPECT_EQ(b.subresourceRange.aspectMask, DEPTH_AND_STENCIL);
            EXPECT_NE(b.oldLayout, VK_IMAGE_LAYOUT_GENERAL);
            EXPECT_NE(b.newLayout, VK_IMAGE_LAYOUT_GENERAL);
            if (b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL &&
                    b.endRenderPassEpoch >= 1u) {
                sawReadOnlyTransition = true;
            }
        }
    }
    EXPECT_TRUE(sawReadOnlyTransition);

    ASSERT_TRUE(sampleDone);
    uint8_t const expectedNear = static_cast<uint8_t>(std::lround(0.25 * 255.0));
    expectPixel(samplePixels, kSize / 2, kSize / 2, expectedNear, expectedNear, expectedNear, 3);
    expectPixel(samplePixels, 0, 0, 255, 255, 255, 2);
}

// Verifies Vulkan 1.1 partial read-only depth/stencil layouts map to exact VkImageLayout values
// and emit valid stage/access masks for layout transitions and same-layout barriers.
TEST(VulkanDepthLayoutUnitTest, PartialReadOnlyLayoutsAndBarriers) {
    auto makeFakeVkHandle = []<typename VkHandle>(uint64_t value) -> VkHandle {
        if constexpr (std::is_pointer_v<VkHandle>) {
            return reinterpret_cast<VkHandle>(static_cast<uintptr_t>(value));
        } else {
            return static_cast<VkHandle>(value);
        }
    };

    EXPECT_EQ(fvkutils::getVkLayout(VulkanLayout::DEPTH_READ_ONLY_STENCIL_ATTACHMENT),
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(fvkutils::getVkLayout(VulkanLayout::DEPTH_ATTACHMENT_STENCIL_READ_ONLY),
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);

    VulkanContext const context;
    fvkmemory::ResourceManager resourceManager(1024 * 1024, false, true);
    VulkanStagePool stagePool(VK_NULL_HANDLE, &resourceManager, nullptr, VK_NULL_HANDLE, nullptr);

    ScopedBarrierRecorder recorder(/* forwardToDriver */ false);
    VkCommandBuffer const fakeCmdBuf =
            reinterpret_cast<VkCommandBuffer>(static_cast<uintptr_t>(0x3003));
    VkImage const fakeImage = makeFakeVkHandle.template operator()<VkImage>(0x301);
    VkImageSubresourceRange const range = {
        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1
    };

    constexpr VkPipelineStageFlags kDepthAttachStages =
            VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkPipelineStageFlags kPartialRoStages =
            kDepthAttachStages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    constexpr VkAccessFlags kPartialRoAccess =
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_SHADER_READ_BIT;

    EXPECT_TRUE(fvkutils::transitionLayout(fakeCmdBuf, {
        .image = fakeImage,
        .oldLayout = VulkanLayout::DEPTH_SAMPLER,
        .newLayout = VulkanLayout::DEPTH_READ_ONLY_STENCIL_ATTACHMENT,
        .subresources = range,
    }));
    EXPECT_TRUE(fvkutils::transitionLayout(fakeCmdBuf, {
        .image = fakeImage,
        .oldLayout = VulkanLayout::DEPTH_READ_ONLY_STENCIL_ATTACHMENT,
        .newLayout = VulkanLayout::DEPTH_ATTACHMENT_STENCIL_READ_ONLY,
        .subresources = range,
    }));
    EXPECT_TRUE(fvkutils::transitionLayout(fakeCmdBuf, {
        .image = fakeImage,
        .oldLayout = VulkanLayout::DEPTH_ATTACHMENT_STENCIL_READ_ONLY,
        .newLayout = VulkanLayout::DEPTH_SAMPLER,
        .subresources = range,
    }));

    {
        auto dsTex = makeUnitTestTexture(context, resourceManager, stagePool, fakeImage,
                VK_FORMAT_D32_SFLOAT_S8_UINT, 1, 1,
                TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT);
        dsTex->depthAttachmentBarrier(fakeCmdBuf, range,
                VulkanLayout::DEPTH_READ_ONLY_STENCIL_ATTACHMENT);
        dsTex->depthAttachmentBarrier(fakeCmdBuf, range, VulkanLayout::DEPTH_SAMPLER);
    }

    ASSERT_EQ(recorder.barriers().size(), 5u);

    // 0: DEPTH_SAMPLER -> DEPTH_READ_ONLY_STENCIL_ATTACHMENT
    EXPECT_EQ(recorder.barriers()[0].oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[0].newLayout,
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[0].srcStageMask, kPartialRoStages);
    EXPECT_EQ(recorder.barriers()[0].dstStageMask, kPartialRoStages);
    EXPECT_EQ(recorder.barriers()[0].dstAccessMask, kPartialRoAccess);

    // 1: DEPTH_READ_ONLY_STENCIL_ATTACHMENT -> DEPTH_ATTACHMENT_STENCIL_READ_ONLY
    EXPECT_EQ(recorder.barriers()[1].oldLayout,
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[1].newLayout,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[1].srcAccessMask, kPartialRoAccess);
    EXPECT_EQ(recorder.barriers()[1].dstAccessMask, kPartialRoAccess);

    // 2: DEPTH_ATTACHMENT_STENCIL_READ_ONLY -> DEPTH_SAMPLER
    EXPECT_EQ(recorder.barriers()[2].oldLayout,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[2].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[2].srcAccessMask, kPartialRoAccess);
    EXPECT_EQ(recorder.barriers()[2].dstAccessMask,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT);

    // 3: Same-layout barrier in DEPTH_READ_ONLY_STENCIL_ATTACHMENT
    EXPECT_EQ(recorder.barriers()[3].oldLayout,
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[3].newLayout,
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[3].srcStageMask, kDepthAttachStages);
    EXPECT_EQ(recorder.barriers()[3].dstStageMask, kDepthAttachStages);
    EXPECT_EQ(recorder.barriers()[3].srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    EXPECT_EQ(recorder.barriers()[3].dstAccessMask,
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    // 4: Same-layout barrier in DEPTH_SAMPLER (fallback when STORE_OP_NONE is unavailable)
    EXPECT_EQ(recorder.barriers()[4].oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[4].newLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    EXPECT_EQ(recorder.barriers()[4].srcStageMask, kDepthAttachStages);
    EXPECT_EQ(recorder.barriers()[4].dstStageMask, kPartialRoStages);
    EXPECT_EQ(recorder.barriers()[4].srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    EXPECT_EQ(recorder.barriers()[4].dstAccessMask,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    resourceManager.drain();
    resourceManager.terminate();
}

} // namespace test
