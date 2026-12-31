/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "vulkan/utils/Image.h"

#include "vulkan/VulkanTexture.h"

#if defined(__ANDROID__)
#include "backend/platforms/VulkanPlatformAndroid.h"
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#endif

#include <utils/Panic.h>
#include <utils/algorithm.h>
#include <utils/compiler.h>
#include <utils/debug.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <tuple>

using namespace bluevk;

namespace filament::backend::fvkutils {

namespace {

inline std::tuple<VkAccessFlags, VkAccessFlags, VkPipelineStageFlags, VkPipelineStageFlags,
        VkImageLayout, VkImageLayout>
getVkTransition(const VulkanLayoutTransition& transition) {
    VkAccessFlags srcAccessMask, dstAccessMask;
    VkPipelineStageFlags srcStage, dstStage;

    switch (transition.oldLayout) {
        case VulkanLayout::UNDEFINED:
            srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
            srcStage = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
            break;
        case VulkanLayout::COLOR_ATTACHMENT:
            srcAccessMask =
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            srcStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            break;
        case VulkanLayout::STAGING:
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            srcStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        case VulkanLayout::FRAG_READ:
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        case VulkanLayout::VERT_READ:
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
            break;
        case VulkanLayout::TRANSFER_SRC:
            srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            break;
        case VulkanLayout::TRANSFER_DST:
            srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            break;
        case VulkanLayout::DEPTH_STENCIL_ATTACHMENT:
            srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            srcStage = VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            break;
        case VulkanLayout::DEPTH_SAMPLER:
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        case VulkanLayout::COLOR_ATTACHMENT_RESOLVE:
            srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            break;
        case VulkanLayout::PRESENT:
            srcAccessMask = VK_ACCESS_NONE;
            srcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            break;
    }

    switch (transition.newLayout) {
        case VulkanLayout::COLOR_ATTACHMENT:
            dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                            | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            dstStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            break;
        case VulkanLayout::STAGING:
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            dstStage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        case VulkanLayout::FRAG_READ:
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dstStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        case VulkanLayout::VERT_READ:
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dstStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
            break;
        case VulkanLayout::TRANSFER_SRC:
            dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            break;
        case VulkanLayout::TRANSFER_DST:
            dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            dstStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            break;
        case VulkanLayout::DEPTH_STENCIL_ATTACHMENT:
            dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                            | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            dstStage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            break;
        case VulkanLayout::DEPTH_SAMPLER:
            dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            dstStage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        case VulkanLayout::PRESENT:
        case VulkanLayout::COLOR_ATTACHMENT_RESOLVE:
        case VulkanLayout::UNDEFINED:
            dstAccessMask = 0;
            dstStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            break;
    }

    return std::make_tuple(srcAccessMask, dstAccessMask, srcStage, dstStage,
            getVkLayout(transition.oldLayout), getVkLayout(transition.newLayout));
}

inline VkPipelineStageFlags combinePipelineStages(VkPipelineStageFlags current,
        VkPipelineStageFlags added) noexcept {
    if (current == 0) {
        return added;
    }
    if (current == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT &&
            added != VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) {
        return added;
    }
    if (added == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) {
        return current;
    }
    return current | added;
}

}// anonymous namespace

void getDestinationBarrierInfo(VulkanLayout newLayout, VkPipelineStageFlags& dstStage,
        VkAccessFlags& dstAccess, VkImageLayout& dstVkLayout) noexcept {
    std::tie(std::ignore, dstAccess, std::ignore, dstStage, std::ignore, dstVkLayout) =
            getVkTransition({
                .image = VK_NULL_HANDLE,
                .oldLayout = VulkanLayout::UNDEFINED,
                .newLayout = newLayout,
                .subresources = {},
            });
}

ImageBarrierBatch::~ImageBarrierBatch() noexcept {
    std::free(mHeapBarriers);
}

bool ImageBarrierBatch::addTransition(VulkanLayoutTransition const& transition) {
    if (transition.oldLayout == transition.newLayout) {
        return false;
    }
    auto const [srcAccessMask, dstAccessMask, srcStage, dstStage, oldLayout, newLayout] =
            getVkTransition(transition);
    if (oldLayout == newLayout) {
        return false;
    }

    assert_invariant(transition.image != VK_NULL_HANDLE && "No image for transition");
    addBarrier(srcStage, dstStage, {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcAccessMask,
        .dstAccessMask = dstAccessMask,
        .oldLayout = oldLayout,
        .newLayout = newLayout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = transition.image,
        .subresourceRange = transition.subresources,
    });
    return true;
}

void ImageBarrierBatch::addBarrier(VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
        VkImageMemoryBarrier const& barrier) {
    assert_invariant(srcStage != 0 && dstStage != 0);
    mSrcStages = combinePipelineStages(mSrcStages, srcStage);
    mDstStages = combinePipelineStages(mDstStages, dstStage);
    if (!mHeapBarriers) {
        if (mCount < INLINE_CAPACITY) {
            mInlineBarriers[mCount++] = barrier;
            return;
        }
        uint32_t const newCap = INLINE_CAPACITY * 2;
        mHeapBarriers = static_cast<VkImageMemoryBarrier*>(
                std::malloc(sizeof(VkImageMemoryBarrier) * newCap));
        FILAMENT_CHECK_POSTCONDITION(mHeapBarriers != nullptr) << "Out of memory";
        std::memcpy(mHeapBarriers, mInlineBarriers.data(),
                sizeof(VkImageMemoryBarrier) * mCount);
        mHeapCapacity = newCap;
    } else if (mCount == mHeapCapacity) {
        uint32_t const newCap = mHeapCapacity * 2;
        auto* const grown = static_cast<VkImageMemoryBarrier*>(
                std::realloc(mHeapBarriers, sizeof(VkImageMemoryBarrier) * newCap));
        FILAMENT_CHECK_POSTCONDITION(grown != nullptr) << "Out of memory";
        mHeapBarriers = grown;
        mHeapCapacity = newCap;
    }
    mHeapBarriers[mCount++] = barrier;
}

bool ImageBarrierBatch::flush(VkCommandBuffer cmdbuffer) {
    if (mCount == 0) {
        return false;
    }
    assert_invariant(mSrcStages != 0 && mDstStages != 0);
    VkImageMemoryBarrier const* const barriers =
            mHeapBarriers ? mHeapBarriers : mInlineBarriers.data();
    vkCmdPipelineBarrier(cmdbuffer, mSrcStages, mDstStages, 0, 0, nullptr, 0, nullptr,
            mCount, barriers);
    mCount = 0;
    mSrcStages = 0;
    mDstStages = 0;
    return true;
}

bool transitionLayout(VkCommandBuffer cmdbuffer,
        VulkanLayoutTransition transition) {
    if (transition.oldLayout == transition.newLayout) {
        return false;
    }
    auto [srcAccessMask, dstAccessMask, srcStage, dstStage, oldLayout, newLayout]
            = getVkTransition(transition);
    if (oldLayout == newLayout) {
        return false;
    }

    assert_invariant(transition.image != VK_NULL_HANDLE && "No image for transition");
    VkImageMemoryBarrier barrier = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = srcAccessMask,
            .dstAccessMask = dstAccessMask,
            .oldLayout = oldLayout,
            .newLayout = newLayout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = transition.image,
            .subresourceRange = transition.subresources,
    };
   vkCmdPipelineBarrier(cmdbuffer, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    return true;
}

VkImageAspectFlags getImageAspect(VkFormat format) {
    switch (format) {
        case VK_FORMAT_D16_UNORM_S8_UINT:
        case VK_FORMAT_D24_UNORM_S8_UINT:
        case VK_FORMAT_D32_SFLOAT_S8_UINT:
            return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_X8_D24_UNORM_PACK32:
        case VK_FORMAT_D32_SFLOAT:
            return VK_IMAGE_ASPECT_DEPTH_BIT;
        case VK_FORMAT_S8_UINT:
            return VK_IMAGE_ASPECT_STENCIL_BIT;
        default:
            return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

bool isVkDepthFormat(VkFormat format) {
    return (getImageAspect(format) & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
}

bool isVkStencilFormat(VkFormat format) {
    return (getImageAspect(format) & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
}

bool isVKYcbcrConversionFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_G8B8G8R8_422_UNORM:
        case VK_FORMAT_B8G8R8G8_422_UNORM:
        case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
        case VK_FORMAT_G8_B8_R8_3PLANE_422_UNORM:
        case VK_FORMAT_G8_B8R8_2PLANE_422_UNORM:
        case VK_FORMAT_G8_B8_R8_3PLANE_444_UNORM:
        case VK_FORMAT_G10X6B10X6G10X6R10X6_422_UNORM_4PACK16:
        case VK_FORMAT_B10X6G10X6R10X6G10X6_422_UNORM_4PACK16:
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_420_UNORM_3PACK16:
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16:
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_422_UNORM_3PACK16:
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_422_UNORM_3PACK16:
        case VK_FORMAT_G10X6_B10X6_R10X6_3PLANE_444_UNORM_3PACK16:
        case VK_FORMAT_G12X4B12X4G12X4R12X4_422_UNORM_4PACK16:
        case VK_FORMAT_B12X4G12X4R12X4G12X4_422_UNORM_4PACK16:
        case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_420_UNORM_3PACK16:
        case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16:
        case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_422_UNORM_3PACK16:
        case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_422_UNORM_3PACK16:
        case VK_FORMAT_G12X4_B12X4_R12X4_3PLANE_444_UNORM_3PACK16:
        case VK_FORMAT_G16B16G16R16_422_UNORM:
        case VK_FORMAT_B16G16R16G16_422_UNORM:
        case VK_FORMAT_G16_B16_R16_3PLANE_420_UNORM:
        case VK_FORMAT_G16_B16R16_2PLANE_420_UNORM:
        case VK_FORMAT_G16_B16_R16_3PLANE_422_UNORM:
        case VK_FORMAT_G16_B16R16_2PLANE_422_UNORM:
        case VK_FORMAT_G16_B16_R16_3PLANE_444_UNORM:
        case VK_FORMAT_G8_B8R8_2PLANE_444_UNORM:
        case VK_FORMAT_G10X6_B10X6R10X6_2PLANE_444_UNORM_3PACK16:
        case VK_FORMAT_G12X4_B12X4R12X4_2PLANE_444_UNORM_3PACK16:
        case VK_FORMAT_G16_B16R16_2PLANE_444_UNORM:
            return true;
        default:
            return false;
    }
}

static uint32_t mostSignificantBit(uint32_t x) { return 1ul << (31ul - utils::clz(x)); }

uint8_t reduceSampleCount(uint8_t sampleCount, VkSampleCountFlags mask) {
    if (sampleCount & mask) {
        return sampleCount;
    }
    return mostSignificantBit((sampleCount - 1) & mask);
}

filament::backend::Platform::ExternalImageHandle createExternalImageFromRaw(
        filament::backend::VulkanPlatform* platform, void* image, bool sRGB) {

#if defined(__ANDROID__)
    if (__builtin_available(android 26, *)) {
        return static_cast<filament::backend::VulkanPlatformAndroid*>(platform)
                ->createExternalImage(reinterpret_cast<AHardwareBuffer const*>(image), sRGB);
    }
#endif
    return {};

}

Yuv420StagingLayout computeYuv420StagingLayout(uint32_t const width, uint32_t const height,
        uint32_t const maxExtent) noexcept {
    if (width == 0 || height == 0 || maxExtent < 2u || width > maxExtent || height > maxExtent) {
        return {};
    }
    uint32_t const maxAllowed = std::min(maxExtent, std::numeric_limits<uint32_t>::max() - 1u);
    if (width > maxAllowed || height > maxAllowed) {
        return {};
    }
    uint32_t const alignedWidth = (width + 1u) & ~1u;
    uint32_t const alignedHeight = (height + 1u) & ~1u;
    if (alignedWidth < 2u || alignedHeight < 2u ||
            alignedWidth > maxExtent || alignedHeight > maxExtent) {
        return {};
    }

    uint32_t const chromaWidth = alignedWidth / 2u;
    uint32_t const chromaHeight = alignedHeight / 2u;
    uint32_t const yRowStride = alignedWidth;
    uint32_t const uvRowStride = chromaWidth * 2u;

    VkDeviceSize const yPlaneSize = VkDeviceSize(yRowStride) * VkDeviceSize(alignedHeight);
    if (yPlaneSize / alignedHeight != yRowStride) {
        return {};
    }
    VkDeviceSize const uvPlaneSize = VkDeviceSize(uvRowStride) * VkDeviceSize(chromaHeight);
    if (uvPlaneSize / chromaHeight != uvRowStride) {
        return {};
    }
    VkDeviceSize const totalBufferSize = yPlaneSize + uvPlaneSize;
    if (totalBufferSize < yPlaneSize || totalBufferSize > std::numeric_limits<size_t>::max()) {
        return {};
    }

    return Yuv420StagingLayout{
        .imageWidth = alignedWidth,
        .imageHeight = alignedHeight,
        .chromaWidth = chromaWidth,
        .chromaHeight = chromaHeight,
        .yRowStride = yRowStride,
        .uvRowStride = uvRowStride,
        .yPlaneSize = yPlaneSize,
        .uvPlaneOffset = yPlaneSize,
        .uvPlaneSize = uvPlaneSize,
        .totalBufferSize = totalBufferSize,
    };
}

bool packYuv420ToNv12(Yuv420SourcePlanes const& src, uint32_t const srcWidth,
        uint32_t const srcHeight, void* const dstData, size_t const dstSize,
        Yuv420StagingLayout const& layout) noexcept {
    if (!layout.valid() || !dstData || dstSize < layout.totalBufferSize) {
        return false;
    }
    if (layout.imageWidth < 2u || layout.imageHeight < 2u ||
            (layout.imageWidth & 1u) != 0u || (layout.imageHeight & 1u) != 0u ||
            layout.chromaWidth != layout.imageWidth / 2u ||
            layout.chromaHeight != layout.imageHeight / 2u ||
            layout.yRowStride < layout.imageWidth ||
            layout.uvRowStride < layout.chromaWidth * 2u) {
        return false;
    }
    VkDeviceSize const requiredYSize =
            VkDeviceSize(layout.imageHeight - 1u) * VkDeviceSize(layout.yRowStride) +
            VkDeviceSize(layout.imageWidth);
    VkDeviceSize const requiredUvSpan =
            VkDeviceSize(layout.chromaHeight - 1u) * VkDeviceSize(layout.uvRowStride) +
            VkDeviceSize(layout.chromaWidth) * 2u;
    if (layout.uvPlaneOffset < requiredYSize ||
            layout.uvPlaneOffset > VkDeviceSize(dstSize) ||
            requiredUvSpan > VkDeviceSize(dstSize) - layout.uvPlaneOffset ||
            layout.uvPlaneOffset + requiredUvSpan > layout.totalBufferSize) {
        return false;
    }
    if (srcWidth == 0 || srcHeight == 0 ||
            srcWidth > layout.imageWidth || srcHeight > layout.imageHeight) {
        return false;
    }
    if (!src.yData || !src.uData || !src.vData) {
        return false;
    }
    if (src.yPixelStride == 0 || src.uPixelStride == 0 || src.vPixelStride == 0) {
        return false;
    }
    if (src.chromaWidth == 0 || src.chromaHeight == 0) {
        return false;
    }

    // Missing chroma samples are edge-clamped below.
    uint32_t const srcChromaWidth = std::min(srcWidth / 2u + (srcWidth & 1u), src.chromaWidth);
    uint32_t const srcChromaHeight = std::min(srcHeight / 2u + (srcHeight & 1u), src.chromaHeight);

    // Verify row strides and plane byte spans cover the last byte read without 32-bit size_t
    // overflow.
    uint64_t const yMaxColOffset = uint64_t(srcWidth - 1u) * uint64_t(src.yPixelStride);
    uint64_t const uMaxColOffset = uint64_t(srcChromaWidth - 1u) * uint64_t(src.uPixelStride);
    uint64_t const vMaxColOffset = uint64_t(srcChromaWidth - 1u) * uint64_t(src.vPixelStride);
    if (uint64_t(src.yRowStride) <= yMaxColOffset ||
            uint64_t(src.uRowStride) <= uMaxColOffset ||
            uint64_t(src.vRowStride) <= vMaxColOffset) {
        return false;
    }
    uint64_t const maxSizeT = std::numeric_limits<size_t>::max();
    if (uint64_t(srcHeight) * uint64_t(src.yRowStride) > maxSizeT ||
            uint64_t(srcChromaHeight) * uint64_t(src.uRowStride) > maxSizeT ||
            uint64_t(srcChromaHeight) * uint64_t(src.vRowStride) > maxSizeT) {
        return false;
    }

    auto* const dstBytes = static_cast<uint8_t*>(dstData);
    uint8_t* const yDst = dstBytes;
    uint8_t* const uvDst = dstBytes + static_cast<size_t>(layout.uvPlaneOffset);

    // Pack luminance plane (plane 0) with edge clamping for odd dimensions.
    for (uint32_t row = 0; row < layout.imageHeight; ++row) {
        uint32_t const srcRow = std::min(row, srcHeight - 1u);
        uint8_t* const yRowDst = yDst + size_t(row) * size_t(layout.yRowStride);
        uint8_t const* const yRowSrc = src.yData + size_t(srcRow) * size_t(src.yRowStride);
        if (src.yPixelStride == 1u) {
            std::memcpy(yRowDst, yRowSrc, srcWidth);
        } else {
            for (uint32_t col = 0; col < srcWidth; ++col) {
                yRowDst[col] = yRowSrc[size_t(col) * size_t(src.yPixelStride)];
            }
        }
        uint8_t const edgeLuma = yRowDst[srcWidth - 1u];
        for (uint32_t col = srcWidth; col < layout.imageWidth; ++col) {
            yRowDst[col] = edgeLuma;
        }
    }

    // Pack interleaved Cb/Cr chroma plane (plane 1, NV12 layout) with row stride = chromaWidth * 2.
    for (uint32_t row = 0; row < layout.chromaHeight; ++row) {
        uint32_t const srcRow = std::min(row, srcChromaHeight - 1u);
        uint8_t* const uvRowDst = uvDst + size_t(row) * size_t(layout.uvRowStride);
        uint8_t const* const uRowSrc = src.uData + size_t(srcRow) * size_t(src.uRowStride);
        uint8_t const* const vRowSrc = src.vData + size_t(srcRow) * size_t(src.vRowStride);
        for (uint32_t col = 0; col < srcChromaWidth; ++col) {
            uvRowDst[size_t(col) * 2u + 0u] = uRowSrc[size_t(col) * size_t(src.uPixelStride)];
            uvRowDst[size_t(col) * 2u + 1u] = vRowSrc[size_t(col) * size_t(src.vPixelStride)];
        }
        if (UTILS_UNLIKELY(srcChromaWidth < layout.chromaWidth)) {
            uint8_t const edgeU = uvRowDst[size_t(srcChromaWidth - 1u) * 2u + 0u];
            uint8_t const edgeV = uvRowDst[size_t(srcChromaWidth - 1u) * 2u + 1u];
            for (uint32_t col = srcChromaWidth; col < layout.chromaWidth; ++col) {
                uvRowDst[size_t(col) * 2u + 0u] = edgeU;
                uvRowDst[size_t(col) * 2u + 1u] = edgeV;
            }
        }
    }

    return true;
}

bool validateAndroidExternalImageDesc(AndroidExternalImageDesc const& desc,
        uint32_t const maxImageDimension2D, uint32_t const maxImageArrayLayers,
        bool const protectedMemorySupported) noexcept {
    if (desc.width == 0 || desc.height == 0 ||
            desc.width > maxImageDimension2D || desc.height > maxImageDimension2D) {
        LOG(ERROR) << "Unsupported AHardwareBuffer dimensions: " << desc.width << "x" << desc.height
                   << " (maxImageDimension2D=" << maxImageDimension2D << ")";
        return false;
    }
    // VulkanTextureState stores layerCount as uint8_t, so cap at 255 to avoid truncation.
    uint32_t const maxLayers = std::min(
            maxImageArrayLayers, uint32_t(std::numeric_limits<uint8_t>::max()));
    if (desc.layers == 0 || desc.layers > maxLayers) {
        LOG(ERROR) << "Unsupported AHardwareBuffer layer count: " << desc.layers
                   << " (maxLayers=" << maxLayers << ")";
        return false;
    }
    if (desc.isBlobFormat) {
        LOG(ERROR) << "AHARDWAREBUFFER_FORMAT_BLOB is not supported as an external image.";
        return false;
    }
    if (desc.hasGpuDataBufferUsage) {
        LOG(ERROR) << "AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER is not supported as an external "
                   << "image.";
        return false;
    }
    // Match Vulkan (VUID-VkImageCreateInfo-flags-08865/08866) and Android AHardwareBuffer
    // requirements for cubemap and cubemap-array buffers.
    if (desc.hasGpuCubeMapUsage &&
            (desc.width != desc.height || desc.layers < 6 || (desc.layers % 6) != 0)) {
        LOG(ERROR) << "Unsupported cubemap AHardwareBuffer descriptor: " << desc.width << "x"
                   << desc.height << ", layers=" << desc.layers;
        return false;
    }
    if (desc.isProtected && !protectedMemorySupported) {
        LOG(ERROR) << "Protected AHardwareBuffer requested without protected memory support.";
        return false;
    }
    return true;
}

bool validateExternalImageProperties(VulkanPlatform::ExternalImageMetadata const& metadata,
        bool const hasGpuSampledUsage, uint64_t const driverExternalFormat,
        bool const hasGpuCubeMapUsage) noexcept {
    if (metadata.isStagingRequired) {
        // Software YUV staging packs and copies a single 2D layer without cubemap flags.
        if (metadata.layers != 1 || hasGpuCubeMapUsage) {
            LOG(ERROR) << "Unsupported staged AHardwareBuffer properties "
                       << "(layers=" << metadata.layers
                       << ", hasGpuCubeMapUsage=" << hasGpuCubeMapUsage << ")";
            return false;
        }
        return true;
    }
    // Allow allocationSize == 0. Some drivers (e.g. Android emulator Goldfish/gfxstream for
    // GPU-only buffers) report 0 here and only fill in the real size during vkAllocateMemory.
    // Vulkan requires passing the driver's reported size unchanged, so if 0 is actually invalid,
    // let vkAllocateMemory reject it and fall back cleanly in createVkImageFromExternal.
    if (metadata.isChromaConversionRequired) {
        if (driverExternalFormat == 0 || !hasGpuSampledUsage || hasGpuCubeMapUsage ||
                metadata.memoryTypeBits == 0) {
            LOG(ERROR) << "Unsupported external format AHardwareBuffer properties "
                       << "(externalFormat=" << driverExternalFormat
                       << ", hasGpuSampledUsage=" << hasGpuSampledUsage
                       << ", hasGpuCubeMapUsage=" << hasGpuCubeMapUsage
                       << ", allocationSize=" << metadata.allocationSize
                       << ", memoryTypeBits=" << metadata.memoryTypeBits << ")";
            return false;
        }
        return true;
    }
    if (metadata.format == VK_FORMAT_UNDEFINED || metadata.usage == 0 ||
            metadata.memoryTypeBits == 0) {
        LOG(ERROR) << "Unsupported AHardwareBuffer Vulkan properties "
                   << "(format=" << metadata.format << ", usage=" << metadata.usage
                   << ", allocationSize=" << metadata.allocationSize
                   << ", memoryTypeBits=" << metadata.memoryTypeBits << ")";
        return false;
    }
    return true;
}

} // namespace filament::backend::fvkutils

bool operator<(const VkImageSubresourceRange& a, const VkImageSubresourceRange& b) {
    if (a.aspectMask < b.aspectMask) return true;
    if (a.aspectMask > b.aspectMask) return false;
    if (a.baseMipLevel < b.baseMipLevel) return true;
    if (a.baseMipLevel > b.baseMipLevel) return false;
    if (a.levelCount < b.levelCount) return true;
    if (a.levelCount > b.levelCount) return false;
    if (a.baseArrayLayer < b.baseArrayLayer) return true;
    if (a.baseArrayLayer > b.baseArrayLayer) return false;
    if (a.layerCount < b.layerCount) return true;
    if (a.layerCount > b.layerCount) return false;
    return false;
}

#if FVK_ENABLED(FVK_DEBUG_LAYOUT_TRANSITION) || FVK_ENABLED(FVK_DEBUG_TEXTURE)
#define CASE(VALUE)                                                                                \
    case filament::backend::VulkanLayout::VALUE: {                                                 \
        out << #VALUE;                                                                             \
        out << " ["                                                                                \
            << filament::backend::fvkutils::getVkLayout(                                           \
                       filament::backend::VulkanLayout::VALUE)                                     \
            << "]";                                                                                \
        break;                                                                                     \
    }

namespace utils::io {
utils::io::ostream& operator<<(utils::io::ostream& out,
        const filament::backend::VulkanLayout& layout) {
    switch (layout) {
        CASE(UNDEFINED)
        CASE(FRAG_READ)
        CASE(VERT_READ)
        CASE(STAGING)
        CASE(TRANSFER_SRC)
        CASE(TRANSFER_DST)
        CASE(DEPTH_STENCIL_ATTACHMENT)
        CASE(DEPTH_SAMPLER)
        CASE(PRESENT)
        CASE(COLOR_ATTACHMENT)
        CASE(COLOR_ATTACHMENT_RESOLVE)
    }
    return out;
}
} // namespace utils::io

#undef CASE
#endif
