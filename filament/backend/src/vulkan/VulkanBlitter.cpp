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

#include "VulkanBlitter.h"

#include "VulkanCommands.h"
#include "VulkanContext.h"
#include "VulkanTexture.h"

#include "vulkan/utils/Image.h"

#include <utils/FixedCapacityVector.h>
#include <utils/Panic.h>

#include <smolv.h>

#include <algorithm>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

inline void blitFast(VulkanCommandBuffer* commands, VkImageAspectFlags aspect, VkFilter filter,
        VulkanAttachment src, VulkanAttachment dst,
        const VkOffset3D srcRect[2], const VkOffset3D dstRect[2]) {
    VkCommandBuffer const cmdbuf = commands->buffer();
    if constexpr (FVK_ENABLED(FVK_DEBUG_BLITTER)) {
        FVK_LOGE << "Fast blit from=" << src.texture->getVkImage() << ", level=" << (int) src.level
                      << ", layer=" << (int) src.layer
                      << ", layout=" << src.getLayout()
                      << ", src-rect=(" << srcRect[0].x << "," << srcRect[0].y << "," << srcRect[0].z << ")"
                      << "->(" << srcRect[1].x << "," << srcRect[1].y << "," << srcRect[1].z << ")"
                      << " to=" << dst.texture->getVkImage() << ", level=" << (int) dst.level
                      << ", layer=" << (int) dst.layer
                      << ", layout=" << dst.getLayout()
                      << ", dst-rect=(" << dstRect[0].x << "," << dstRect[0].y << "," << dstRect[0].z << ")"
                      << "->(" << dstRect[1].x << "," << dstRect[1].y << "," << dstRect[1].z << ")";
    }

    VkImageSubresourceRange const srcRange = src.getSubresourceRange();
    VkImageSubresourceRange const dstRange = dst.getSubresourceRange();

    VulkanLayout oldSrcLayout = src.getLayout();
    VulkanLayout oldDstLayout = dst.getLayout();

    src.texture->transitionLayout(commands, srcRange, VulkanLayout::TRANSFER_SRC);
    dst.texture->transitionLayout(commands, dstRange, VulkanLayout::TRANSFER_DST);

    const VkImageBlit blitRegions[1] = {{
            .srcSubresource = { aspect, src.level, src.layer, 1 },
            .srcOffsets = { srcRect[0], srcRect[1] },
            .dstSubresource = { aspect, dst.level, dst.layer, 1 },
            .dstOffsets = { dstRect[0], dstRect[1] },
    }};
    vkCmdBlitImage(cmdbuf,
            src.getImage(), fvkutils::getVkLayout(VulkanLayout::TRANSFER_SRC),
            dst.getImage(), fvkutils::getVkLayout(VulkanLayout::TRANSFER_DST),
            1, blitRegions, filter);

    if (oldSrcLayout == VulkanLayout::UNDEFINED) {
        oldSrcLayout = src.texture->getDefaultLayout();
    }
    if (oldDstLayout == VulkanLayout::UNDEFINED) {
        oldDstLayout = dst.texture->getDefaultLayout();
    }

    src.texture->transitionLayout(commands, srcRange, oldSrcLayout);
    dst.texture->transitionLayout(commands, dstRange, oldDstLayout);
}

inline void resolveFast(VulkanCommandBuffer* commands, VkImageAspectFlags aspect,
        VulkanAttachment src, VulkanAttachment dst) {
    VkCommandBuffer const cmdbuffer = commands->buffer();
    if constexpr (FVK_ENABLED(FVK_DEBUG_BLITTER)) {
        FVK_LOGD << "Fast blit from=" << src.texture->getVkImage() << ",level=" << (int) src.level
                      << " layout=" << src.getLayout()
                      << " to=" << dst.texture->getVkImage() << ",level=" << (int) dst.level
                      << " layout=" << dst.getLayout();
    }

    VkImageSubresourceRange const srcRange = src.getSubresourceRange();
    VkImageSubresourceRange const dstRange = dst.getSubresourceRange();

    VulkanLayout oldSrcLayout = src.getLayout();
    VulkanLayout oldDstLayout = dst.getLayout();

    src.texture->transitionLayout(commands, srcRange, VulkanLayout::TRANSFER_SRC);
    dst.texture->transitionLayout(commands, dstRange, VulkanLayout::TRANSFER_DST);

    assert_invariant(
            aspect != VK_IMAGE_ASPECT_DEPTH_BIT && "Resolve with depth is not yet supported.");
    const VkImageResolve resolveRegions[1] = {{
            .srcSubresource = { aspect, src.level, src.layer, 1 },
            .srcOffset = { 0, 0 },
            .dstSubresource = { aspect, dst.level, dst.layer, 1 },
            .dstOffset = { 0, 0 },
            .extent = { src.getExtent2D().width, src.getExtent2D().height, 1 },
    }};
    vkCmdResolveImage(cmdbuffer,
            src.getImage(), fvkutils::getVkLayout(src.getLayout()),
            dst.getImage(), fvkutils::getVkLayout(VulkanLayout::TRANSFER_DST),
            1, resolveRegions);
    if (oldSrcLayout == VulkanLayout::UNDEFINED) {
        oldSrcLayout = src.texture->getDefaultLayout();
    }
    if (oldDstLayout == VulkanLayout::UNDEFINED) {
        oldDstLayout = dst.texture->getDefaultLayout();
    }
    src.texture->transitionLayout(commands, srcRange, oldSrcLayout);
    dst.texture->transitionLayout(commands, dstRange, oldDstLayout);
}

struct BlitterUniforms {
    int sampleCount;
    float inverseSampleCount;
};

}// anonymous namespace

VulkanBlitter::VulkanBlitter(VkPhysicalDevice physicalDevice, VulkanCommands* commands) noexcept
        : mPhysicalDevice(physicalDevice), mCommands(commands) {}

void VulkanBlitter::resolve(VulkanAttachment dst, VulkanAttachment src) {

    // src and dst should have the same aspect here
    VkImageAspectFlags const aspect = src.texture->getImageAspect();

    assert_invariant(!(aspect & VK_IMAGE_ASPECT_DEPTH_BIT));

#if FVK_ENABLED(FVK_DEBUG_BLIT_FORMAT)
    VkPhysicalDevice const gpu = mPhysicalDevice;
    VkFormatProperties info;
    vkGetPhysicalDeviceFormatProperties(gpu, src.getFormat(), &info);
    if (!ASSERT_POSTCONDITION_NON_FATAL(info.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT,
                "Depth src format is not blittable %d", src.getFormat())) {
        return;
    }
    vkGetPhysicalDeviceFormatProperties(gpu, dst.getFormat(), &info);
    if (!ASSERT_POSTCONDITION_NON_FATAL(info.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT,
                "Depth dst format is not blittable %d", dst.getFormat())) {
        return;
    }
#endif

    mCommands->flushPendingTextureUploads();

    VulkanCommandBuffer& commands = dst.texture->getIsProtected() ?
            mCommands->getProtected() : mCommands->get();
    commands.acquire(src.texture);
    commands.acquire(dst.texture);
    resolveFast(&commands, aspect, src, dst);
}

void VulkanBlitter::blit(VkFilter filter,
        VulkanAttachment dst, const VkOffset3D* dstRectPair,
        VulkanAttachment src, const VkOffset3D* srcRectPair) {
#if FVK_ENABLED(FVK_DEBUG_BLIT_FORMAT)
    VkPhysicalDevice const gpu = mPhysicalDevice;
    VkFormatProperties info;
    vkGetPhysicalDeviceFormatProperties(gpu, src.getFormat(), &info);
    if (!ASSERT_POSTCONDITION_NON_FATAL(info.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT,
                "Depth src format is not blittable %d", src.getFormat())) {
        return;
    }
    vkGetPhysicalDeviceFormatProperties(gpu, dst.getFormat(), &info);
    if (!ASSERT_POSTCONDITION_NON_FATAL(info.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT,
                "Depth dst format is not blittable %d", dst.getFormat())) {
        return;
    }
#endif
    mCommands->flushPendingTextureUploads();

    // src and dst should have the same aspect here
    VkImageAspectFlags const aspect = src.texture->getImageAspect();
    VulkanCommandBuffer& commands = dst.texture->getIsProtected() ?
            mCommands->getProtected() : mCommands->get();
    commands.acquire(src.texture);
    commands.acquire(dst.texture);
    blitFast(&commands, aspect, filter, src, dst, srcRectPair, dstRectPair);
}

void VulkanBlitter::generateMipmaps(fvkmemory::resource_ptr<VulkanTexture> texture) {
    assert_invariant(texture);
    VkImageSubresourceRange const viewRange = texture->getPrimaryViewRange();
    if (texture->levels <= 1 || viewRange.levelCount <= 1) {
        return;
    }

    VkFormatProperties formatInfo;
    vkGetPhysicalDeviceFormatProperties(mPhysicalDevice, texture->getVkFormat(), &formatInfo);
#if FVK_ENABLED(FVK_DEBUG_BLIT_FORMAT)
    if (!ASSERT_POSTCONDITION_NON_FATAL(
                (formatInfo.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) &&
                (formatInfo.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT),
                "Texture format is not blittable %d", texture->getVkFormat())) {
        return;
    }
#endif
    VkFilter const filter =
            (formatInfo.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
                    ? VK_FILTER_LINEAR
                    : VK_FILTER_NEAREST;

    VulkanCommandBuffer& commands = texture->getIsProtected() ?
            mCommands->getProtected() : mCommands->get();
    VkCommandBuffer const cmdbuf = commands.buffer();
    commands.acquire(texture);

    // Consume any pending deferred uploads on this texture's viewRange so mip `baseLevel`
    // transitions directly from TRANSFER_DST to TRANSFER_SRC without bouncing through FRAG_READ.
    VkImage const vkImage = texture->getVkImage();
    commands.consumePendingTextureUploads(vkImage, viewRange);

    VkImageAspectFlags const aspect = viewRange.aspectMask;
    uint32_t const baseLevel = viewRange.baseMipLevel;
    uint32_t const levelCount = viewRange.levelCount;
    uint32_t const baseLayer = viewRange.baseArrayLayer;
    uint32_t const layerCount = viewRange.layerCount;
    bool const is3D = texture->target == SamplerType::SAMPLER_3D;
    assert_invariant(!is3D || (baseLayer == 0 && layerCount == 1));
    assert_invariant(baseLevel < 32);

    // Phase 1: Transition mip `baseLevel` from its current layout(s) to TRANSFER_SRC and
    // destination mips [baseLevel + 1, baseLevel + levelCount) from UNDEFINED to TRANSFER_DST.
    fvkutils::ImageBarrierBatch barriers;

    uint32_t runStart = baseLayer;
    VulkanLayout runLayout = texture->getLayout(baseLayer, baseLevel);
    for (uint32_t layer = baseLayer + 1; layer <= baseLayer + layerCount; ++layer) {
        VulkanLayout const curLayout = (layer < baseLayer + layerCount)
                ? texture->getLayout(layer, baseLevel)
                : VulkanLayout::UNDEFINED;
        if (layer == baseLayer + layerCount || curLayout != runLayout) {
            if (runLayout != VulkanLayout::TRANSFER_SRC) {
                barriers.addTransition({
                    .image = vkImage,
                    .oldLayout = runLayout,
                    .newLayout = VulkanLayout::TRANSFER_SRC,
                    .subresources = {
                        .aspectMask = aspect,
                        .baseMipLevel = baseLevel,
                        .levelCount = 1,
                        .baseArrayLayer = runStart,
                        .layerCount = layer - runStart,
                    },
                });
            }
            runStart = layer;
            runLayout = curLayout;
        }
    }

    VkPipelineStageFlags dstMipSrcStages = 0;
    VkAccessFlags dstMipSrcAccess = 0;
    for (uint32_t layer = baseLayer; layer < baseLayer + layerCount; ++layer) {
        for (uint32_t level = baseLevel + 1; level < baseLevel + levelCount; ++level) {
            switch (texture->getLayout(layer, level)) {
                case VulkanLayout::UNDEFINED:
                    break;
                case VulkanLayout::FRAG_READ:
                case VulkanLayout::DEPTH_SAMPLER:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                    break;
                case VulkanLayout::VERT_READ:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
                    break;
                case VulkanLayout::STAGING:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                    dstMipSrcAccess |= VK_ACCESS_SHADER_WRITE_BIT;
                    break;
                case VulkanLayout::TRANSFER_SRC:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                    break;
                case VulkanLayout::TRANSFER_DST:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                    dstMipSrcAccess |= VK_ACCESS_TRANSFER_WRITE_BIT;
                    break;
                case VulkanLayout::COLOR_ATTACHMENT:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                    dstMipSrcAccess |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                    break;
                case VulkanLayout::COLOR_ATTACHMENT_RESOLVE:
                case VulkanLayout::PRESENT:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                    break;
                case VulkanLayout::DEPTH_STENCIL_ATTACHMENT:
                    dstMipSrcStages |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    dstMipSrcAccess |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    break;
            }
        }
    }
    if (dstMipSrcStages == 0) {
        dstMipSrcStages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    }
    barriers.addBarrier(dstMipSrcStages, VK_PIPELINE_STAGE_TRANSFER_BIT, {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = dstMipSrcAccess,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vkImage,
        .subresourceRange = {
            .aspectMask = aspect,
            .baseMipLevel = baseLevel + 1,
            .levelCount = levelCount - 1,
            .baseArrayLayer = baseLayer,
            .layerCount = layerCount,
        },
    });
    barriers.flush(cmdbuf);

    // Phase 2: Multi-layer / 3D mip chain blits with transfer-only intermediate barriers.
    int32_t srcw = std::max(int32_t(texture->width >> baseLevel), 1);
    int32_t srch = std::max(int32_t(texture->height >> baseLevel), 1);
    int32_t srcd = is3D ? std::max(int32_t(texture->depth >> baseLevel), 1) : 1;

    for (uint32_t i = 1; i < levelCount; ++i) {
        int32_t const dstw = std::max(srcw >> 1, 1);
        int32_t const dsth = std::max(srch >> 1, 1);
        int32_t const dstd = is3D ? std::max(srcd >> 1, 1) : 1;
        VkImageBlit const region = {
            .srcSubresource = { aspect, baseLevel + i - 1, baseLayer, layerCount },
            .srcOffsets = { { 0, 0, 0 }, { srcw, srch, srcd } },
            .dstSubresource = { aspect, baseLevel + i, baseLayer, layerCount },
            .dstOffsets = { { 0, 0, 0 }, { dstw, dsth, dstd } },
        };
        vkCmdBlitImage(cmdbuf,
                vkImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                vkImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                1, &region, filter);

        if (i + 1 < levelCount) {
            VkImageMemoryBarrier const step = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = vkImage,
                .subresourceRange = { aspect, baseLevel + i, 1, baseLayer, layerCount },
            };
            vkCmdPipelineBarrier(cmdbuf, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &step);
        }

        srcw = dstw;
        srch = dsth;
        srcd = dstd;
    }

    // Phase 3: Transition the full mip chain to the texture's default layout in one barrier.
    VulkanLayout const defaultLayout = texture->getDefaultLayout();

    if (defaultLayout != VulkanLayout::TRANSFER_SRC) {
        VkPipelineStageFlags dstStage = 0;
        VkAccessFlags dstAccess = 0;
        VkImageLayout dstVkLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        fvkutils::getDestinationBarrierInfo(defaultLayout, dstStage, dstAccess, dstVkLayout);
        barriers.addBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, dstStage, {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = dstAccess,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = dstVkLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = vkImage,
            .subresourceRange = { aspect, baseLevel, levelCount - 1, baseLayer, layerCount },
        });
    }

    if (defaultLayout != VulkanLayout::TRANSFER_DST) {
        barriers.addTransition({
            .image = vkImage,
            .oldLayout = VulkanLayout::TRANSFER_DST,
            .newLayout = defaultLayout,
            .subresources = { aspect, baseLevel + levelCount - 1, 1, baseLayer, layerCount },
        });
    }

    barriers.flush(cmdbuf);
    texture->setLayout(viewRange, defaultLayout);
}

void VulkanBlitter::terminate() noexcept {
}

} // namespace filament::backend
