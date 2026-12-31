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

#ifndef TNT_FILAMENT_BACKEND_VULKAN_UTILS_IMAGE_H
#define TNT_FILAMENT_BACKEND_VULKAN_UTILS_IMAGE_H

#include <backend/DriverEnums.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <utils/Log.h>

#include <array>
#include <cstddef>
#include <cstdint>

namespace filament::backend {

struct VulkanTexture;

enum class VulkanLayout : uint8_t {
    // The initial layout after the creation of the VkImage. We use this to denote the state before
    // any transition.
    UNDEFINED,
    // Fragment/vertex shader accessible layout for reading and writing.
    STAGING,
    // Fragment shader accessible layout for reading only.
    FRAG_READ,
    // Vertex shader accessible layout for reading only.
    VERT_READ,
    // For the source of a copy operation.
    TRANSFER_SRC,
    // For the destination of a copy operation.
    TRANSFER_DST,
    // For using a depth/stencil texture as an attachment.
    DEPTH_STENCIL_ATTACHMENT,
    // For using a depth texture both as an attachment and as a sampler.
    DEPTH_SAMPLER,
    // For swapchain images that will be presented.
    PRESENT,
    // For color attachments, but also used when the image is a sampler.
    // TODO: explore separate layout policies for attachment+sampling and just attachment.
    COLOR_ATTACHMENT,
    // For color attachment MSAA resolves.
    COLOR_ATTACHMENT_RESOLVE,
};

struct VulkanLayoutTransition {
    VkImage image {};
    VulkanLayout oldLayout {};
    VulkanLayout newLayout {};
    VkImageSubresourceRange subresources {};
};

namespace fvkutils {

constexpr inline VkImageLayout getVkLayout(VulkanLayout layout) {
    switch (layout) {
        case VulkanLayout::UNDEFINED:
            return VK_IMAGE_LAYOUT_UNDEFINED;
        case VulkanLayout::STAGING:
            return VK_IMAGE_LAYOUT_GENERAL;
        case VulkanLayout::FRAG_READ:
        case VulkanLayout::VERT_READ:
            return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        case VulkanLayout::TRANSFER_SRC:
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        case VulkanLayout::TRANSFER_DST:
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        case VulkanLayout::DEPTH_STENCIL_ATTACHMENT:
            return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        case VulkanLayout::DEPTH_SAMPLER:
            return VK_IMAGE_LAYOUT_GENERAL;
        case VulkanLayout::PRESENT:
            return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        case VulkanLayout::COLOR_ATTACHMENT:
        case VulkanLayout::COLOR_ATTACHMENT_RESOLVE:
            return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
}

// Returns true if a transition has been added to the command buffer, false otherwise (where there is
// no transition necessary).
bool transitionLayout(VkCommandBuffer cmdbuffer, VulkanLayoutTransition transition);

// Populates the Vulkan destination stage, access mask, and layout corresponding to `newLayout`.
void getDestinationBarrierInfo(VulkanLayout newLayout, VkPipelineStageFlags& dstStage,
        VkAccessFlags& dstAccess, VkImageLayout& dstVkLayout) noexcept;

// Collects multiple VkImageMemoryBarrier entries and emits them in a single vkCmdPipelineBarrier.
// Stores up to INLINE_CAPACITY barriers on the stack and spills to heap storage only if exceeded.
class ImageBarrierBatch {
public:
    static constexpr size_t INLINE_CAPACITY = 16;

    ImageBarrierBatch() noexcept = default;
    ~ImageBarrierBatch() noexcept;

    ImageBarrierBatch(ImageBarrierBatch const&) = delete;
    ImageBarrierBatch& operator=(ImageBarrierBatch const&) = delete;

    bool addTransition(VulkanLayoutTransition const& transition);

    void addBarrier(VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
            VkImageMemoryBarrier const& barrier);

    bool flush(VkCommandBuffer cmdbuffer);

    bool empty() const noexcept { return mCount == 0; }

    size_t size() const noexcept { return mCount; }

private:
    std::array<VkImageMemoryBarrier, INLINE_CAPACITY> mInlineBarriers;
    VkImageMemoryBarrier* mHeapBarriers = nullptr;
    uint32_t mCount = 0;
    uint32_t mHeapCapacity = 0;
    VkPipelineStageFlags mSrcStages = 0;
    VkPipelineStageFlags mDstStages = 0;
};

bool isVkDepthFormat(VkFormat format);

bool isVkStencilFormat(VkFormat format);

bool isVKYcbcrConversionFormat(VkFormat format);

VkImageAspectFlags getImageAspect(VkFormat format);

uint8_t reduceSampleCount(uint8_t sampleCount, VkSampleCountFlags mask);

Platform::ExternalImageHandle createExternalImageFromRaw(filament::backend::VulkanPlatform* platform,
        void* image,
        bool sRGB);

struct Yuv420StagingLayout {
    // Even-aligned (>= 2) dimensions matching VK_FORMAT_G8_B8R8_2PLANE_420_UNORM requirements.
    uint32_t imageWidth = 0;
    uint32_t imageHeight = 0;
    uint32_t chromaWidth = 0;
    uint32_t chromaHeight = 0;
    uint32_t yRowStride = 0;
    uint32_t uvRowStride = 0;
    VkDeviceSize yPlaneSize = 0;
    VkDeviceSize uvPlaneOffset = 0;
    VkDeviceSize uvPlaneSize = 0;
    VkDeviceSize totalBufferSize = 0;

    bool valid() const noexcept { return totalBufferSize > 0; }
};

Yuv420StagingLayout computeYuv420StagingLayout(uint32_t width, uint32_t height,
        uint32_t maxExtent = 65536u) noexcept;

struct Yuv420SourcePlanes {
    uint8_t const* yData = nullptr;
    uint32_t yRowStride = 0;
    uint32_t yPixelStride = 1;
    uint8_t const* uData = nullptr;
    uint32_t uRowStride = 0;
    uint32_t uPixelStride = 0;
    uint8_t const* vData = nullptr;
    uint32_t vRowStride = 0;
    uint32_t vPixelStride = 0;
    // Samples per row and number of rows that the U and V planes are known to hold. A 4:2:0
    // picture has ceil(n / 2) of them, but an allocator may only provide floor(n / 2).
    uint32_t chromaWidth = 0;
    uint32_t chromaHeight = 0;
};

bool packYuv420ToNv12(Yuv420SourcePlanes const& src, uint32_t srcWidth, uint32_t srcHeight,
        void* dstData, size_t dstSize, Yuv420StagingLayout const& layout) noexcept;

// Platform-independent subset of AHardwareBuffer_Desc validated before Vulkan import.
struct AndroidExternalImageDesc {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t layers = 0;
    bool isBlobFormat = false;
    bool hasGpuDataBufferUsage = false;
    bool hasGpuCubeMapUsage = false;
    bool isProtected = false;
};

bool validateAndroidExternalImageDesc(AndroidExternalImageDesc const& desc,
        uint32_t maxImageDimension2D, uint32_t maxImageArrayLayers,
        bool protectedMemorySupported) noexcept;

bool validateExternalImageProperties(VulkanPlatform::ExternalImageMetadata const& metadata,
        bool hasGpuSampledUsage, uint64_t driverExternalFormat,
        bool hasGpuCubeMapUsage) noexcept;

} // namespace fvkutils

} // namespace filament::backend

bool operator<(const VkImageSubresourceRange& a, const VkImageSubresourceRange& b);

namespace utils::io {
utils::io::ostream& operator<<(utils::io::ostream& out, const filament::backend::VulkanLayout& layout);
}

#endif // TNT_FILAMENT_BACKEND_VULKAN_UTILS_IMAGE_H
