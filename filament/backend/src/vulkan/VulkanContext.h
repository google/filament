/*
 * Copyright (C) 2019 The Android Open Source Project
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

#ifndef TNT_FILAMENT_BACKEND_VULKANCONTEXT_H
#define TNT_FILAMENT_BACKEND_VULKANCONTEXT_H

#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Definitions.h"
#include "vulkan/utils/Image.h"

#include <bluevk/BlueVK.h>

#include <utils/bitset.h>
#include <utils/Mutex.h>
#include <utils/Slice.h>

#include <algorithm>
#include <cstdint>
#include <vector>

VK_DEFINE_HANDLE(VmaAllocator)
VK_DEFINE_HANDLE(VmaPool)

namespace filament::backend {

struct VulkanCommandBuffer;
struct VulkanRenderPass;
struct VulkanRenderTarget;
struct VulkanSwapChain;
struct VulkanTexture;
class VulkanStagePool;
struct VulkanTimerQuery;

struct VulkanAttachment {
    fvkmemory::resource_ptr<VulkanTexture> texture;
    uint8_t level = 0;
    uint8_t layerCount = 1;
    uint8_t layer = 0;

    bool isDepth() const;
    VkImage getImage() const;
    VkFormat getFormat() const;
    VulkanLayout getLayout() const;
    VkExtent2D getExtent2D() const;
    VkImageView getImageView();
    // TODO: maybe embed aspect into the attachment or texture itself.
    VkImageSubresourceRange getSubresourceRange() const;
};

struct VulkanRenderPassContext {
    // Between the begin and end command render pass we cache the command buffer
    VulkanCommandBuffer* commandBuffer= nullptr;
    fvkmemory::resource_ptr<VulkanRenderTarget> renderTarget {};
    fvkmemory::resource_ptr<VulkanRenderPass> renderPass {};
    RenderPassParams params = {};
    VkRect2D renderArea = {};
    int currentSubpass = 0;
};

namespace fvkutils {

// Converts a client-space (bottom-left origin) Viewport to a VkRect2D clamped to
// [0, extent.width] x [0, extent.height] in client space without integer overflow.
inline VkRect2D clampViewportToExtent(Viewport const& vp, VkExtent2D extent) noexcept {
    int64_t const fbW = extent.width;
    int64_t const fbH = extent.height;
    int64_t const left = vp.left;
    int64_t const bottom = vp.bottom;
    int64_t const right = left + int64_t(vp.width);
    int64_t const top = bottom + int64_t(vp.height);

    int64_t const clampedLeft = std::clamp<int64_t>(left, 0, fbW);
    int64_t const clampedRight = std::clamp<int64_t>(right, 0, fbW);
    int64_t const clampedBottom = std::clamp<int64_t>(bottom, 0, fbH);
    int64_t const clampedTop = std::clamp<int64_t>(top, 0, fbH);

    return {
        .offset = { int32_t(clampedLeft), int32_t(clampedBottom) },
        .extent = {
            uint32_t(std::max<int64_t>(0, clampedRight - clampedLeft)),
            uint32_t(std::max<int64_t>(0, clampedTop - clampedBottom)),
        },
    };
}

// Intersects two platform-space VkRect2D rectangles. If they do not overlap, returns a
// zero-extent rectangle positioned at bounds.offset so the result always lies within bounds.
inline VkRect2D intersectRects(VkRect2D const& rect, VkRect2D const& bounds) noexcept {
    int64_t const left = std::max<int64_t>(rect.offset.x, bounds.offset.x);
    int64_t const top = std::max<int64_t>(rect.offset.y, bounds.offset.y);
    int64_t const right = std::min<int64_t>(
            int64_t(rect.offset.x) + rect.extent.width,
            int64_t(bounds.offset.x) + bounds.extent.width);
    int64_t const bottom = std::min<int64_t>(
            int64_t(rect.offset.y) + rect.extent.height,
            int64_t(bounds.offset.y) + bounds.extent.height);
    if (right <= left || bottom <= top) {
        return { .offset = bounds.offset, .extent = { 0, 0 } };
    }
    return {
        .offset = { int32_t(left), int32_t(top) },
        .extent = { uint32_t(right - left), uint32_t(bottom - top) },
    };
}

// Returns true when renderArea can be narrowed to params.viewport without changing observable
// clear semantics: no present color attachment is cleared, and every present depth or stencil
// attachment that is cleared is also in discardEndVal (so its contents outside the viewport are
// undefined after the pass anyway).
inline bool canNarrowRenderArea(TargetBufferFlags presentAttachments, TargetBufferFlags clearVal,
        TargetBufferFlags discardEndVal) noexcept {
    TargetBufferFlags const activeClear = clearVal & presentAttachments;
    if (any(activeClear & TargetBufferFlags::COLOR_ALL)) {
        return false;
    }
    TargetBufferFlags const clearedDepthStencil = activeClear & TargetBufferFlags::DEPTH_AND_STENCIL;
    return none(clearedDepthStencil & ~discardEndVal);
}

} // namespace fvkutils

/** 
 * For pipeline cache eviction policy.
 */
enum class PipelineCacheEvictionPolicy : uint8_t {
    // Default: time to live
    TTL_ONLY,
    // Evict oldest expired pipelines when count > FVK_MAX_PIPELINE_COUNT
    COUNT,
    // Evict oldest expired pipelines when total binary size > FVK_MAX_PIPELINE_CACHE_SIZE
    SIZE,
};

// This is a collection of immutable data about the vulkan context. This actual handles to the
// context are stored in VulkanPlatform.
struct VulkanContext {
public:
    class DebugUtils {
    public:
        DebugUtils() = default;
        ~DebugUtils() = default;

        void init(VkInstance instance, VkDevice device, bool enabled);
        void terminate();

        void setName(VkObjectType type, uint64_t handle, char const* name) const;

        inline bool isEnabled() const noexcept { return mDevice != VK_NULL_HANDLE; }

    private:
        VkInstance mInstance = VK_NULL_HANDLE;
        VkDevice mDevice = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT mDebugMessenger = VK_NULL_HANDLE;
    };

    inline DebugUtils const& getDebugUtils() const noexcept { return mDebugUtils; }
    inline DebugUtils& getDebugUtils() noexcept { return mDebugUtils; }

    static uint32_t selectMemoryType(VkPhysicalDeviceMemoryProperties const& memoryProperties,
            uint32_t types, VkFlags reqs) {
        for (uint32_t i = 0; i < VK_MAX_MEMORY_TYPES; i++) {
            if (types & 1) {
                if ((memoryProperties.memoryTypes[i].propertyFlags & reqs) == reqs) {
                    return i;
                }
            }
            types >>= 1;
        }
        return (uint32_t) VK_MAX_MEMORY_TYPES;
    }

    inline uint32_t selectMemoryType(uint32_t types, VkFlags reqs) const {
        if ((reqs & VK_MEMORY_PROPERTY_PROTECTED_BIT) != 0) {
            assert_invariant(isProtectedMemorySupported());
        }
        return selectMemoryType(mMemoryProperties, types, reqs);
    }

    /**
     * For pipeline cache prewarming, if external samplers are present, we need to build
     * the fake pipeline using the proper formats specified. Since there's no way to
     * get these at material build time, we allow the app to register them before
     * creating materials.
     *
     * @param format The format, containing the external format value which should be
     *               extracted from an AHardwareBuffer.
     */
    inline void addPipelineCachePrewarmExternalFormat(const VulkanPlatform::ExternalYcbcrFormat& format) {
        mPipelineCachePrewarmExternalFormats.push_back(format);
    }

    inline fvkutils::VkFormatList const& getAttachmentDepthStencilFormats() const {
        return mDepthStencilFormats;
    }

    inline fvkutils::VkFormatList const& getBlittableDepthStencilFormats() const {
        return mBlittableDepthStencilFormats;
    }

    inline VkPhysicalDeviceLimits const& getPhysicalDeviceLimits() const noexcept {
        return mPhysicalDeviceProperties.properties.limits;
    }

    inline VkPhysicalDeviceProperties const& getPhysicalDeviceProperties() const noexcept {
        return mPhysicalDeviceProperties.properties;
    }

    inline uint32_t getPhysicalDeviceVendorId() const noexcept {
        return mPhysicalDeviceProperties.properties.vendorID;
    }

    /**
     * Fetches a list of pre-registered external formats for prewarming the Vulkan
     * pipeline cache.
     *
     * @return A list containing an external format number, YCbCr color model conversion,
     *         and YCbCr color range.
     */
    inline const std::vector<VulkanPlatform::ExternalYcbcrFormat>&
    getPipelineCachePrewarmExternalFormats() const noexcept {
        return mPipelineCachePrewarmExternalFormats;
    }

    inline VkExternalFenceHandleTypeFlags getFenceExportFlags() const noexcept {
        return mFenceExportFlags;
    }

    inline const char* getPhysicalDeviceName() const noexcept {
        return mPhysicalDeviceProperties.properties.deviceName;
    }

    inline const char* getDriverName() const noexcept { return mDriverProperties.driverName; }

    inline const char* getDriverInfo() const noexcept { return mDriverProperties.driverInfo; }

    inline bool isImageCubeArraySupported() const noexcept {
        return mPhysicalDeviceFeatures.features.imageCubeArray == VK_TRUE;
    }

    inline bool isDepthClampSupported() const noexcept {
        return mPhysicalDeviceFeatures.features.depthClamp == VK_TRUE;
    }

    inline bool isDebugMarkersSupported() const noexcept {
        return mDebugMarkersSupported;
    }

    inline bool isDebugUtilsEnabled() const noexcept { return mDebugUtilsEnabled; }

    inline bool isDebugUtilsNamesEnabled() const noexcept { return mDebugUtilsNamesEnabled; }

    inline bool isRenderDocCaptureEnabled() const noexcept { return mRenderDocCaptureEnabled; }

    inline bool isDynamicRenderingSupported() const noexcept {
        return mDynamicRenderingFeatures.dynamicRendering == VK_TRUE;
    }

    inline bool isMultiviewEnabled() const noexcept {
        return mPhysicalDeviceVk11Features.multiview == VK_TRUE;
    }

    inline bool isLazilyAllocatedMemorySupported() const noexcept {
        return mLazilyAllocatedMemorySupported;
    }

    inline bool isProtectedMemorySupported() const noexcept {
        return mProtectedMemorySupported;
    }

    // True if VK_EXT_pipeline_protected_access is enabled on the device, in which case every
    // pipeline should be restricted to either protected or unprotected command buffers.
    inline bool isPipelineProtectedAccessSupported() const noexcept {
        return mPipelineProtectedAccessSupported;
    }

    inline bool isImageView2DOn3DImageSupported() const noexcept {
        return mPortabilitySubsetFeatures.imageView2DOn3DImage == VK_TRUE;
    }

    inline bool isUnifiedMemoryArchitecture() const noexcept {
        return mIsUnifiedMemoryArchitecture;
    }

    inline bool isVertexInputDynamicStateSupported() const noexcept {
        return mVertexInputDynamicStateFeatures.vertexInputDynamicState == VK_TRUE;
    }

    inline bool isExtendedDynamicStateSupported() const noexcept {
        return mExtendedDynamicStateFeatures.extendedDynamicState == VK_TRUE;
    }

    inline bool isExtendedDynamicState2Supported() const noexcept {
        return mExtendedDynamicState2Features.extendedDynamicState2 == VK_TRUE;
    }

    inline bool isColorWriteEnableSupported() const noexcept {
        return mColorWriteEnableFeatures.colorWriteEnable == VK_TRUE;
    }

    inline bool isHostQueryResetSupported() const noexcept {
        return mHostQueryResetFeatures.hostQueryReset == VK_TRUE;
    }

    inline bool isPipelineBinarySupported() const noexcept {
        return mPipelineBinaryFeatures.pipelineBinaries == VK_TRUE;
    }

    // https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_pipeline_binary.html
    // We are introducing VK_KHR_pipeline_binary and VK_KHR_maintenance5 is the
    // minimum Extension/Version Dependency required.
    inline bool isMaintenance5Supported() const noexcept {
        return mMaintenance5.maintenance5 == VK_TRUE;
    }

    inline bool pipelineCreationFeedbackSupported() const noexcept {
        return mPipelineCreationFeedbackSupported;
    }

    inline bool asyncPipelineCachePrewarmingEnabled() const noexcept {
        return mAsyncPipelineCachePrewarmingEnabled;
    }

    inline bool parallelShaderCompilationDisabled() const noexcept {
        return mParallelShaderCompileDisabled;
    }

    inline bool stagingBufferBypassEnabled() const noexcept {
        return mStagingBufferBypassEnabled;
    }

    inline bool shouldUsePipelineCachePrewarming() const noexcept {
        return asyncPipelineCachePrewarmingEnabled() &&
               !parallelShaderCompilationDisabled() &&
               isVertexInputDynamicStateSupported() &&
               isDynamicRenderingSupported();
    }

    inline bool isPipelineDynamicStateEnabled() const noexcept {
        return mPipelineDynamicStateEnabled;
    }

    inline PipelineCacheEvictionPolicy getPipelineCacheEvictionPolicy() const noexcept {
        auto policy = mPipelineCacheEvictionPolicy;
        // Logic trick to just ensure that if the client asked for size, but we do not
        // have the extension, we fallback to count (still some eviction policy in place)
        // @TODO: b/592162393
        if (mPipelineCacheEvictionPolicy == PipelineCacheEvictionPolicy::SIZE && 
            !isPipelineBinarySupported()) {
                policy = PipelineCacheEvictionPolicy::COUNT;
            }
        return policy;
    }

    inline bool isPipelineCachePersistenceEnabled() const noexcept {
        return mPipelineCachePersistenceEnabled;
    }

    inline bool isGlobalPrioritySupported() const noexcept {
        return mGlobalPrioritySupported;
    }

    inline bool isDriverPropertiesSupported() const noexcept { return mDriverPropertiesSupported; }

    inline bool isGoogleDisplayTimingEnabled() const noexcept {
        return mGoogleDisplayTimingEnabled;
    }

private:
    VkPhysicalDeviceMemoryProperties mMemoryProperties = {};
    VkPhysicalDeviceProperties2 mPhysicalDeviceProperties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
    };
    VkPhysicalDeviceDriverProperties mDriverProperties = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
    };
    VkPhysicalDeviceVulkan11Features mPhysicalDeviceVk11Features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
    };
    VkPhysicalDeviceFeatures2 mPhysicalDeviceFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
    };
    VkPhysicalDeviceDynamicRenderingFeaturesKHR mDynamicRenderingFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR,
    };
    VkPhysicalDevicePortabilitySubsetFeaturesKHR mPortabilitySubsetFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR,
        // By default, on platforms where we don't have portability subset, then this feature must
        // exists.  We only fill this struct only when portability subset is needed (i.e.
        // non-conformant vulkan implementation).
        .imageView2DOn3DImage = VK_TRUE,
    };
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT mVertexInputDynamicStateFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT,
    };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT mExtendedDynamicStateFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
    };
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT mExtendedDynamicState2Features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT,
    };
    VkPhysicalDeviceColorWriteEnableFeaturesEXT mColorWriteEnableFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT,
    };
    VkPhysicalDeviceHostQueryResetFeaturesEXT mHostQueryResetFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES_EXT,
    };
    VkPhysicalDevicePipelineBinaryFeaturesKHR mPipelineBinaryFeatures = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR,
    };
    VkPhysicalDeviceMaintenance5FeaturesKHR mMaintenance5 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR,
    };
    VkExternalFenceHandleTypeFlags mFenceExportFlags = {};

    // These are options that are either supported or not supported in the current
    // device and instance.
    bool mDebugMarkersSupported = false;
    bool mDebugUtilsEnabled = false;
    bool mDebugUtilsNamesEnabled = false;
    bool mRenderDocCaptureEnabled = false;
    bool mIsUnifiedMemoryArchitecture = false;
    bool mLazilyAllocatedMemorySupported = false;
    bool mPipelineCreationFeedbackSupported = false;
    bool mProtectedMemorySupported = false;
    bool mPipelineProtectedAccessSupported = false;
    bool mGlobalPrioritySupported = false;
    bool mDriverPropertiesSupported = false;

    // VK_GOOGLE_display_timing device extension
    bool mGoogleDisplayTimingEnabled = false;

    // These are options that can be enabled or disabled at an application level.
    bool mAsyncPipelineCachePrewarmingEnabled = false;
    bool mParallelShaderCompileDisabled = false;
    bool mStagingBufferBypassEnabled = false;
    bool mPipelineDynamicStateEnabled = false;
    bool mPipelineCachePersistenceEnabled = false;
    PipelineCacheEvictionPolicy mPipelineCacheEvictionPolicy 
        = PipelineCacheEvictionPolicy::TTL_ONLY;

    fvkutils::VkFormatList mDepthStencilFormats;
    fvkutils::VkFormatList mBlittableDepthStencilFormats;

    std::vector<VulkanPlatform::ExternalYcbcrFormat> mPipelineCachePrewarmExternalFormats;

    DebugUtils mDebugUtils;

    // For convenience so that VulkanPlatform can initialize the private fields.
    friend class VulkanPlatform;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_VULKANCONTEXT_H
