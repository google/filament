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

#include <utils/Panic.h>

#include <algorithm>

using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

constexpr VkAccessFlags kWriteAccessMask =
        VK_ACCESS_SHADER_WRITE_BIT |
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_TRANSFER_WRITE_BIT |
        VK_ACCESS_HOST_WRITE_BIT |
        VK_ACCESS_MEMORY_WRITE_BIT;

inline bool is3D(VulkanAttachment const& attachment) noexcept {
    return attachment.texture->target == SamplerType::SAMPLER_3D;
}

inline uint32_t getSubresourceLayer(VulkanAttachment const& attachment) noexcept {
    return is3D(attachment) ? 0u : uint32_t(attachment.layer);
}

inline VkImageSubresourceRange getBarrierRange(VulkanAttachment const& attachment) noexcept {
    return {
        .aspectMask = attachment.texture->getImageAspect(),
        .baseMipLevel = uint32_t(attachment.level),
        .levelCount = 1,
        .baseArrayLayer = getSubresourceLayer(attachment),
        .layerCount = 1,
    };
}

inline bool rangesOverlap(int64_t a0, int64_t a1, int64_t b0, int64_t b1) noexcept {
    return a0 < b1 && b0 < a1;
}

inline bool isSameSubresource(VulkanAttachment const& src, VulkanAttachment const& dst) noexcept {
    return src.getImage() == dst.getImage() &&
            src.level == dst.level &&
            getSubresourceLayer(src) == getSubresourceLayer(dst);
}

inline VkOffset3D getEffectiveOffset(VulkanAttachment const& attachment,
        VkOffset3D offset) noexcept {
    if (is3D(attachment)) {
        return { offset.x, offset.y, offset.z + int32_t(attachment.layer) };
    }
    return offset;
}

inline bool isFullSubresourceOverwrite(VulkanAttachment const& dst,
        VkOffset3D dstOffset, VkExtent3D extent) noexcept {
    if (dst.layerCount != 1) {
        return false;
    }
    if (is3D(dst)) {
        uint32_t const mipDepth = std::max(1u, dst.texture->depth >> dst.level);
        if (mipDepth != 1 || dstOffset.z != 0 || extent.depth != 1) {
            return false;
        }
    }
    VkExtent2D const dstExtent = dst.getExtent2D();
    return dstOffset.x == 0 && dstOffset.y == 0 &&
            extent.width == dstExtent.width && extent.height == dstExtent.height;
}

struct BlitterBarrierBatch {
    VkImageMemoryBarrier barriers[2];
    uint32_t count = 0;
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;

    void add(VkImageMemoryBarrier const& barrier, VkPipelineStageFlags srcStage,
            VkPipelineStageFlags dstStage) noexcept {
        assert_invariant(count < 2);
        barriers[count++] = barrier;
        srcStageMask |= srcStage;
        dstStageMask |= dstStage;
    }

    void flush(VkCommandBuffer cmdbuf) noexcept {
        if (count == 0) {
            return;
        }
        vkCmdPipelineBarrier(cmdbuf, srcStageMask, dstStageMask, 0,
                0, nullptr, 0, nullptr, count, barriers);
        count = 0;
        srcStageMask = 0;
        dstStageMask = 0;
    }
};

struct TransferLayouts {
    VkImageSubresourceRange srcRange;
    VkImageSubresourceRange dstRange;
    VulkanLayout oldSrcLayout;
    VulkanLayout oldDstLayout;
    VkImageLayout srcVkLayout;
    VkImageLayout dstVkLayout;
    bool sameSubresource;
};

inline TransferLayouts beginTransfer(VkCommandBuffer cmdbuf,
        VulkanAttachment& src, VulkanAttachment& dst,
        bool fullDstOverwrite) noexcept {
    VkImageSubresourceRange const srcRange = getBarrierRange(src);
    VkImageSubresourceRange const dstRange = getBarrierRange(dst);
    bool const sameSubresource =
            src.getImage() == dst.getImage() &&
            srcRange.baseMipLevel == dstRange.baseMipLevel &&
            srcRange.baseArrayLayer == dstRange.baseArrayLayer;

    VulkanLayout const oldSrcLayout =
            src.texture->getLayout(srcRange.baseArrayLayer, srcRange.baseMipLevel);
    VulkanLayout const oldDstLayout =
            dst.texture->getLayout(dstRange.baseArrayLayer, dstRange.baseMipLevel);

    BlitterBarrierBatch batch;
    if (sameSubresource) {
        // Non-overlapping self-copy/blit within one subresource requires VK_IMAGE_LAYOUT_GENERAL
        // and an explicit transfer barrier even if the image is already in GENERAL.
        fvkutils::ImageBarrierTransition t;
        fvkutils::prepareTransition({
            .image = src.getImage(),
            .oldLayout = oldSrcLayout,
            .newLayout = VulkanLayout::STAGING,
            .subresources = srcRange,
        }, t, /* forceBarrier = */ true);
        t.barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        t.dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        batch.add(t.barrier, t.srcStage, t.dstStage);
        batch.flush(cmdbuf);
        src.texture->setLayout(srcRange, VulkanLayout::STAGING);

        VkImageLayout const generalLayout = fvkutils::getVkLayout(VulkanLayout::STAGING);
        return {
            srcRange, dstRange, oldSrcLayout, oldDstLayout,
            generalLayout, generalLayout, true,
        };
    }

    fvkutils::ImageBarrierTransition t;
    if (fvkutils::prepareTransition({
                .image = src.getImage(),
                .oldLayout = oldSrcLayout,
                .newLayout = VulkanLayout::TRANSFER_SRC,
                .subresources = srcRange,
            }, t)) {
        batch.add(t.barrier, t.srcStage, t.dstStage);
    }
    src.texture->setLayout(srcRange, VulkanLayout::TRANSFER_SRC);

    if (fullDstOverwrite) {
        // Discarding old destination contents via UNDEFINED lets drivers skip decompressing
        // tiled/compressed data while keeping the source stage and any prior write access bit
        // so both WAR and WAW hazards are synchronized.
        fvkutils::prepareTransition({
            .image = dst.getImage(),
            .oldLayout = oldDstLayout,
            .newLayout = VulkanLayout::TRANSFER_DST,
            .subresources = dstRange,
        }, t, /* forceBarrier = */ true);
        t.barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        t.barrier.srcAccessMask &= kWriteAccessMask;
        batch.add(t.barrier, t.srcStage, t.dstStage);
    } else if (fvkutils::prepareTransition({
                .image = dst.getImage(),
                .oldLayout = oldDstLayout,
                .newLayout = VulkanLayout::TRANSFER_DST,
                .subresources = dstRange,
            }, t)) {
        batch.add(t.barrier, t.srcStage, t.dstStage);
    }
    dst.texture->setLayout(dstRange, VulkanLayout::TRANSFER_DST);

    batch.flush(cmdbuf);

    return {
        srcRange, dstRange, oldSrcLayout, oldDstLayout,
        fvkutils::getVkLayout(VulkanLayout::TRANSFER_SRC),
        fvkutils::getVkLayout(VulkanLayout::TRANSFER_DST),
        false,
    };
}

inline void endTransfer(VkCommandBuffer cmdbuf,
        VulkanAttachment& src, VulkanAttachment& dst,
        TransferLayouts const& state) noexcept {
    VulkanLayout const restoreSrcLayout = state.oldSrcLayout == VulkanLayout::UNDEFINED
            ? src.texture->getDefaultLayout()
            : state.oldSrcLayout;
    VulkanLayout const restoreDstLayout = state.oldDstLayout == VulkanLayout::UNDEFINED
            ? dst.texture->getDefaultLayout()
            : state.oldDstLayout;

    BlitterBarrierBatch batch;
    if (state.sameSubresource) {
        fvkutils::ImageBarrierTransition t;
        fvkutils::prepareTransition({
            .image = src.getImage(),
            .oldLayout = VulkanLayout::STAGING,
            .newLayout = restoreSrcLayout,
            .subresources = state.srcRange,
        }, t, /* forceBarrier = */ true);
        t.barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        t.srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        batch.add(t.barrier, t.srcStage, t.dstStage);
        batch.flush(cmdbuf);
        src.texture->setLayout(state.srcRange, restoreSrcLayout);
        return;
    }

    fvkutils::ImageBarrierTransition t;
    if (fvkutils::prepareTransition({
                .image = src.getImage(),
                .oldLayout = VulkanLayout::TRANSFER_SRC,
                .newLayout = restoreSrcLayout,
                .subresources = state.srcRange,
            }, t)) {
        batch.add(t.barrier, t.srcStage, t.dstStage);
    }
    src.texture->setLayout(state.srcRange, restoreSrcLayout);

    if (fvkutils::prepareTransition({
                .image = dst.getImage(),
                .oldLayout = VulkanLayout::TRANSFER_DST,
                .newLayout = restoreDstLayout,
                .subresources = state.dstRange,
            }, t)) {
        batch.add(t.barrier, t.srcStage, t.dstStage);
    }
    dst.texture->setLayout(state.dstRange, restoreDstLayout);

    batch.flush(cmdbuf);
}

inline void copyFast(VulkanCommandBuffer* commands, VkImageAspectFlags aspect,
        VulkanAttachment src, VulkanAttachment dst,
        VkOffset3D effectiveSrcOffset, VkOffset3D effectiveDstOffset, VkExtent3D extent) {
    VkCommandBuffer const cmdbuf = commands->buffer();

    if constexpr (FVK_ENABLED(FVK_DEBUG_BLITTER)) {
        FVK_LOGE << "Fast copy from=" << src.texture->getVkImage() << ", level=" << (int) src.level
                 << ", layer=" << (int) src.layer
                 << ", layout=" << src.texture->getLayout(getSubresourceLayer(src), src.level)
                 << ", src-offset=(" << effectiveSrcOffset.x << "," << effectiveSrcOffset.y << ","
                 << effectiveSrcOffset.z << ")"
                 << " to=" << dst.texture->getVkImage() << ", level=" << (int) dst.level
                 << ", layer=" << (int) dst.layer
                 << ", layout=" << dst.texture->getLayout(getSubresourceLayer(dst), dst.level)
                 << ", dst-offset=(" << effectiveDstOffset.x << "," << effectiveDstOffset.y << ","
                 << effectiveDstOffset.z << ")"
                 << ", extent=(" << extent.width << "," << extent.height << "," << extent.depth
                 << ")";
    }

    bool const fullDstOverwrite = isFullSubresourceOverwrite(dst, effectiveDstOffset, extent);
    TransferLayouts const state = beginTransfer(cmdbuf, src, dst, fullDstOverwrite);

    VkImageCopy const copyRegion = {
        .srcSubresource = { aspect, src.level, getSubresourceLayer(src), 1 },
        .srcOffset = effectiveSrcOffset,
        .dstSubresource = { aspect, dst.level, getSubresourceLayer(dst), 1 },
        .dstOffset = effectiveDstOffset,
        .extent = extent,
    };
    vkCmdCopyImage(cmdbuf,
            src.getImage(), state.srcVkLayout,
            dst.getImage(), state.dstVkLayout,
            1, &copyRegion);

    endTransfer(cmdbuf, src, dst, state);
}

inline void blitFast(VulkanCommandBuffer* commands, VkImageAspectFlags aspect, VkFilter filter,
        VulkanAttachment src, VulkanAttachment dst,
        const VkOffset3D effectiveSrcRect[2], const VkOffset3D effectiveDstRect[2]) {
    VkCommandBuffer const cmdbuf = commands->buffer();

    if constexpr (FVK_ENABLED(FVK_DEBUG_BLITTER)) {
        FVK_LOGE << "Fast blit from=" << src.texture->getVkImage() << ", level=" << (int) src.level
                 << ", layer=" << (int) src.layer
                 << ", layout=" << src.texture->getLayout(getSubresourceLayer(src), src.level)
                 << ", src-rect=(" << effectiveSrcRect[0].x << "," << effectiveSrcRect[0].y << ","
                 << effectiveSrcRect[0].z << ")->(" << effectiveSrcRect[1].x << ","
                 << effectiveSrcRect[1].y << "," << effectiveSrcRect[1].z << ")"
                 << " to=" << dst.texture->getVkImage() << ", level=" << (int) dst.level
                 << ", layer=" << (int) dst.layer
                 << ", layout=" << dst.texture->getLayout(getSubresourceLayer(dst), dst.level)
                 << ", dst-rect=(" << effectiveDstRect[0].x << "," << effectiveDstRect[0].y << ","
                 << effectiveDstRect[0].z << ")->(" << effectiveDstRect[1].x << ","
                 << effectiveDstRect[1].y << "," << effectiveDstRect[1].z << ")";
    }

    VkOffset3D const dstMin = {
        std::min(effectiveDstRect[0].x, effectiveDstRect[1].x),
        std::min(effectiveDstRect[0].y, effectiveDstRect[1].y),
        std::min(effectiveDstRect[0].z, effectiveDstRect[1].z),
    };
    int64_t const dstMaxX = std::max(effectiveDstRect[0].x, effectiveDstRect[1].x);
    int64_t const dstMaxY = std::max(effectiveDstRect[0].y, effectiveDstRect[1].y);
    int64_t const dstMaxZ = std::max(effectiveDstRect[0].z, effectiveDstRect[1].z);
    bool const fullDstOverwrite = dstMin.x >= 0 && dstMin.y >= 0 && dstMin.z >= 0 &&
            isFullSubresourceOverwrite(dst, dstMin, {
                uint32_t(dstMaxX - dstMin.x),
                uint32_t(dstMaxY - dstMin.y),
                uint32_t(dstMaxZ - dstMin.z),
            });
    TransferLayouts const state = beginTransfer(cmdbuf, src, dst, fullDstOverwrite);

    const VkImageBlit blitRegions[1] = {{
        .srcSubresource = { aspect, src.level, getSubresourceLayer(src), 1 },
        .srcOffsets = { effectiveSrcRect[0], effectiveSrcRect[1] },
        .dstSubresource = { aspect, dst.level, getSubresourceLayer(dst), 1 },
        .dstOffsets = { effectiveDstRect[0], effectiveDstRect[1] },
    }};
    vkCmdBlitImage(cmdbuf,
            src.getImage(), state.srcVkLayout,
            dst.getImage(), state.dstVkLayout,
            1, blitRegions, filter);

    endTransfer(cmdbuf, src, dst, state);
}

inline void resolveFast(VulkanCommandBuffer* commands, VkImageAspectFlags aspect,
        VulkanAttachment src, VulkanAttachment dst) {
    VkCommandBuffer const cmdbuffer = commands->buffer();
    if constexpr (FVK_ENABLED(FVK_DEBUG_BLITTER)) {
        FVK_LOGD << "Fast resolve from=" << src.texture->getVkImage()
                 << ",level=" << (int) src.level
                 << " layout=" << src.texture->getLayout(getSubresourceLayer(src), src.level)
                 << " to=" << dst.texture->getVkImage() << ",level=" << (int) dst.level
                 << " layout=" << dst.texture->getLayout(getSubresourceLayer(dst), dst.level);
    }

    assert_invariant(
            aspect != VK_IMAGE_ASPECT_DEPTH_BIT && "Resolve with depth is not yet supported.");

    VkExtent2D const srcExtent = src.getExtent2D();
    VkOffset3D const effectiveDstOffset = { 0, 0, is3D(dst) ? int32_t(dst.layer) : 0 };
    VkExtent3D const resolveExtent = { srcExtent.width, srcExtent.height, 1 };
    bool const fullDstOverwrite = isFullSubresourceOverwrite(dst, effectiveDstOffset, resolveExtent);
    TransferLayouts const state = beginTransfer(cmdbuffer, src, dst, fullDstOverwrite);
    assert_invariant(!state.sameSubresource);

    const VkImageResolve resolveRegions[1] = {{
        .srcSubresource = { aspect, src.level, getSubresourceLayer(src), 1 },
        .srcOffset = { 0, 0, 0 },
        .dstSubresource = { aspect, dst.level, getSubresourceLayer(dst), 1 },
        .dstOffset = effectiveDstOffset,
        .extent = resolveExtent,
    }};
    vkCmdResolveImage(cmdbuffer,
            src.getImage(), state.srcVkLayout,
            dst.getImage(), state.dstVkLayout,
            1, resolveRegions);

    endTransfer(cmdbuffer, src, dst, state);
}

} // anonymous namespace

VulkanBlitter::VulkanBlitter(VkPhysicalDevice physicalDevice, VulkanCommands* commands) noexcept
        : mPhysicalDevice(physicalDevice), mCommands(commands) {}

void VulkanBlitter::copy(VulkanAttachment dst, VkOffset3D dstOffset,
        VulkanAttachment src, VkOffset3D srcOffset, VkExtent3D extent) {
    assert_invariant(src.texture && dst.texture);
    assert_invariant(src.getFormat() == dst.getFormat());
    assert_invariant(src.texture->samples == dst.texture->samples);
    assert_invariant(src.texture->getImageAspect() == dst.texture->getImageAspect());
    assert_invariant(extent.width > 0 && extent.height > 0 && extent.depth > 0);

    VkOffset3D const effectiveSrcOffset = getEffectiveOffset(src, srcOffset);
    VkOffset3D const effectiveDstOffset = getEffectiveOffset(dst, dstOffset);
    if (isSameSubresource(src, dst)) {
        if (effectiveSrcOffset.x == effectiveDstOffset.x &&
                effectiveSrcOffset.y == effectiveDstOffset.y &&
                effectiveSrcOffset.z == effectiveDstOffset.z) {
            // Identical source and destination region on the same subresource is a no-op;
            // Vulkan forbids overlapping same-subresource vkCmdCopyImage regions.
            return;
        }
        bool const overlap =
                rangesOverlap(effectiveSrcOffset.x,
                        int64_t(effectiveSrcOffset.x) + extent.width,
                        effectiveDstOffset.x,
                        int64_t(effectiveDstOffset.x) + extent.width) &&
                rangesOverlap(effectiveSrcOffset.y,
                        int64_t(effectiveSrcOffset.y) + extent.height,
                        effectiveDstOffset.y,
                        int64_t(effectiveDstOffset.y) + extent.height) &&
                rangesOverlap(effectiveSrcOffset.z,
                        int64_t(effectiveSrcOffset.z) + extent.depth,
                        effectiveDstOffset.z,
                        int64_t(effectiveDstOffset.z) + extent.depth);
        FILAMENT_CHECK_PRECONDITION(!overlap)
                << "VulkanBlitter::copy() does not support overlapping regions within the same "
                << "subresource.";
    }

#if FVK_ENABLED(FVK_DEBUG_BLIT_FORMAT)
    VkPhysicalDevice const gpu = mPhysicalDevice;
    VkFormatProperties info;
    vkGetPhysicalDeviceFormatProperties(gpu, src.getFormat(), &info);
    if (!ASSERT_POSTCONDITION_NON_FATAL(
                info.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT,
                "Src format is not copyable %d", src.getFormat())) {
        return;
    }
    vkGetPhysicalDeviceFormatProperties(gpu, dst.getFormat(), &info);
    if (!ASSERT_POSTCONDITION_NON_FATAL(
                info.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                "Dst format is not copyable %d", dst.getFormat())) {
        return;
    }
#endif

    VkImageAspectFlags const aspect = src.texture->getImageAspect();
    VulkanCommandBuffer& commands = dst.texture->getIsProtected() ?
            mCommands->getProtected() : mCommands->get();
    commands.acquire(src.texture);
    if (dst.texture != src.texture) {
        commands.acquire(dst.texture);
    }
    copyFast(&commands, aspect, src, dst, effectiveSrcOffset, effectiveDstOffset, extent);
}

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

    VulkanCommandBuffer& commands = dst.texture->getIsProtected() ?
            mCommands->getProtected() : mCommands->get();
    commands.acquire(src.texture);
    if (dst.texture != src.texture) {
        commands.acquire(dst.texture);
    }
    resolveFast(&commands, aspect, src, dst);
}

void VulkanBlitter::blit(VkFilter filter,
        VulkanAttachment dst, const VkOffset3D* dstRectPair,
        VulkanAttachment src, const VkOffset3D* srcRectPair) {
    VkOffset3D const effectiveSrcRect[2] = {
        getEffectiveOffset(src, srcRectPair[0]),
        getEffectiveOffset(src, srcRectPair[1]),
    };
    VkOffset3D const effectiveDstRect[2] = {
        getEffectiveOffset(dst, dstRectPair[0]),
        getEffectiveOffset(dst, dstRectPair[1]),
    };
    if (isSameSubresource(src, dst)) {
        if (effectiveSrcRect[0].x == effectiveDstRect[0].x &&
                effectiveSrcRect[0].y == effectiveDstRect[0].y &&
                effectiveSrcRect[0].z == effectiveDstRect[0].z &&
                effectiveSrcRect[1].x == effectiveDstRect[1].x &&
                effectiveSrcRect[1].y == effectiveDstRect[1].y &&
                effectiveSrcRect[1].z == effectiveDstRect[1].z) {
            return;
        }
        bool const overlap =
                rangesOverlap(std::min(effectiveSrcRect[0].x, effectiveSrcRect[1].x),
                        std::max(effectiveSrcRect[0].x, effectiveSrcRect[1].x),
                        std::min(effectiveDstRect[0].x, effectiveDstRect[1].x),
                        std::max(effectiveDstRect[0].x, effectiveDstRect[1].x)) &&
                rangesOverlap(std::min(effectiveSrcRect[0].y, effectiveSrcRect[1].y),
                        std::max(effectiveSrcRect[0].y, effectiveSrcRect[1].y),
                        std::min(effectiveDstRect[0].y, effectiveDstRect[1].y),
                        std::max(effectiveDstRect[0].y, effectiveDstRect[1].y)) &&
                rangesOverlap(std::min(effectiveSrcRect[0].z, effectiveSrcRect[1].z),
                        std::max(effectiveSrcRect[0].z, effectiveSrcRect[1].z),
                        std::min(effectiveDstRect[0].z, effectiveDstRect[1].z),
                        std::max(effectiveDstRect[0].z, effectiveDstRect[1].z));
        FILAMENT_CHECK_PRECONDITION(!overlap)
                << "VulkanBlitter::blit() does not support overlapping regions within the same "
                << "subresource.";
    }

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
    // src and dst should have the same aspect here
    VkImageAspectFlags const aspect = src.texture->getImageAspect();
    VulkanCommandBuffer& commands = dst.texture->getIsProtected() ?
            mCommands->getProtected() : mCommands->get();
    commands.acquire(src.texture);
    if (dst.texture != src.texture) {
        commands.acquire(dst.texture);
    }
    blitFast(&commands, aspect, filter, src, dst, effectiveSrcRect, effectiveDstRect);
}

void VulkanBlitter::terminate() noexcept {
}

} // namespace filament::backend
