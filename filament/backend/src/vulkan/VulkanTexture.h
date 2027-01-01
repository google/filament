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

 #ifndef TNT_FILAMENT_BACKEND_VULKANTEXTURE_H
 #define TNT_FILAMENT_BACKEND_VULKANTEXTURE_H

#include "DriverBase.h"
#include "VulkanCommands.h"
#include "VulkanConstants.h"
#include "VulkanMemory.h"
#include "VulkanSmallImagePool.h"
#include "VulkanStagePool.h"

#include "vulkan/memory/Resource.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Image.h"

#include <utils/compiler.h>
#include <utils/Hash.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>

namespace filament::backend {

struct VulkanTexture;

struct VulkanStream : public HwStream, fvkmemory::ThreadSafeResource {

    //-- These methods are only called from the frontend
    void acquire(const AcquiredImage& image) {
        user_thread.mPrevious = user_thread.mAcquired;
        user_thread.mAcquired = image;
    }
    bool previousNeedsRelease() const { return (user_thread.mPrevious.image != nullptr); }
    // this function will null the previous once the caller takes it.
    // It ensures we don't schedule for release twice.
    AcquiredImage takePrevious() {
        AcquiredImage previous = user_thread.mPrevious;
        user_thread.mPrevious = {};
        return previous;
    }
    const AcquiredImage& getAcquired() const { return user_thread.mAcquired; }

    //-- These methods are only called from the backend thread
    // destroyStream() is a deferred command, but updateStreams() records its work from the
    // frontend. This means a command can be recorded for a stream that has already been destroyed
    // by the time the command executes. This marker lets such commands detect that case.
    void markDestroyed() { backend_thread.mDestroyed = true; }
    bool isDestroyed() const { return backend_thread.mDestroyed; }

private:
    // These are only called from the frontend
    struct {
        AcquiredImage mAcquired;
        AcquiredImage mPrevious;
    } user_thread;

    // These are only touched from the backend thread
    struct {
        bool mDestroyed = false;
    } backend_thread;
};

struct VulkanTextureState : public fvkmemory::BackendOnlyResource {
    VulkanTextureState(VulkanStagePool& stagePool, VulkanCommands* commands, VmaAllocator allocator,
            VkDevice device, VkImage image, VkDeviceMemory deviceMemory, VmaAllocation allocation,
            VkDeviceMemory stagingMemory, VkBuffer stagingBuffer, Platform::ExternalImageHandle ahBuffer,
            VkFormat format, VkImageViewType viewType, uint8_t levels, uint32_t layerCount,
            VkSamplerYcbcrConversion ycbcrConversion, VkImageUsageFlags usage, bool isProtected,
            VkDeviceSize stagingBufferSize = 0, uint32_t stagingLogicalWidth = 0,
            uint32_t stagingLogicalHeight = 0);

    ~VulkanTextureState();

    struct ImageViewKey {
        VkImageSubresourceRange range;  // 4 * 5 bytes
        VkImageViewType type;           // 4 bytes
        VkComponentMapping swizzle;     // 4 * 4 bytes

        bool operator==(ImageViewKey const& k2) const {
            auto const& k1 = *this;
            return k1.range.aspectMask == k2.range.aspectMask
                   && k1.range.baseMipLevel == k2.range.baseMipLevel
                   && k1.range.levelCount == k2.range.levelCount
                   && k1.range.baseArrayLayer == k2.range.baseArrayLayer
                   && k1.range.layerCount == k2.range.layerCount && k1.type == k2.type
                   && k1.swizzle.r == k2.swizzle.r && k1.swizzle.g == k2.swizzle.g
                   && k1.swizzle.b == k2.swizzle.b && k1.swizzle.a == k2.swizzle.a;
        }
    };
    // No implicit padding allowed due to it being a hash key.
    static_assert(sizeof(ImageViewKey) == 40);

    VkImageView getImageView(VkImageSubresourceRange range, VkImageViewType viewType,
            VkComponentMapping swizzle);

    // The range that covers every subresource of the image.
    VkImageSubresourceRange getFullViewRange() const;

    // Returns the subresources of the image that `range` designates. This resolves
    // VK_REMAINING_MIP_LEVELS and VK_REMAINING_ARRAY_LAYERS. Also, Filament designates a slice of a
    // 3D image as a layer, but such an image has a single layer, which is what this returns. All of
    // its slices therefore share the same layout.
    // This is for layouts and barriers only: views of a 3D image do designate its slices as layers.
    VkImageSubresourceRange resolveRange(VkImageSubresourceRange const& range) const;

    VulkanLayout getLayout(uint32_t layer, uint32_t level) const {
        if (UTILS_LIKELY(hasUniformLayout())) {
            return mUniformLayout;
        }
        return mSubresourceLayouts[getLayoutIndex(layer, level)];
    }

    void setLayout(VkImageSubresourceRange const& range, VulkanLayout newLayout);

    // Returns whether every subresource of `range` is in `layout`.
    bool isInLayout(VkImageSubresourceRange const& range, VulkanLayout layout) const;

    // Returns whether all the subresources are known to be in the same layout, in which case there
    // is no need to compare them.
    bool hasUniformLayout() const { return !mSubresourceLayouts; }

private:
    size_t getLayoutIndex(uint32_t layer, uint32_t level) const;
    void clearCachedImageViews() noexcept;

    VulkanStagePool& mStagePool;
    VulkanCommands* const mCommands;
    VmaAllocator const mAllocator;
    VkDevice const mDevice;

    // The texture with the sidecar owns the sidecar.
    fvkmemory::resource_ptr<VulkanTexture> mSidecarMSAA;
    // The stream this texture is associated with.
    fvkmemory::resource_ptr<VulkanStream> mStream;

    VkImage const mTextureImage;

    // At most one of these is set, and it means this texture owns the image:
    //  - mTextureImageMemory: memory handed over with an internally created image.
    //  - mTextureImageAllocation: memory allocated through VMA (user-facing textures).
    // If neither is set, the image is owned elsewhere (e.g. swapchain images).
    VkDeviceMemory const mTextureImageMemory;
    VmaAllocation const mTextureImageAllocation;

    // Note that this parameter is not constant due to the fact that AHB can force a change in the
    // conversion matrix per-frame.
    struct Ycbcr {
        VkSamplerYcbcrConversion conversion;

        bool operator==(Ycbcr const& other) const {
            return conversion == other.conversion;
        }

        bool operator!=(Ycbcr const& other) const {
            return !((*this) == other);
        }

    } mYcbcr;

    // The view of the whole image with its own view type and no swizzle. Most textures only ever
    // need this one.
    VkImageView mPrimaryView = VK_NULL_HANDLE;

    // All the other views, which include those with a swizzle or a subset of the mip levels. Only
    // allocated once there is such a view.
    using ImageViewHash = utils::hash::MurmurHashFn<ImageViewKey>;
    using ImageViewCache = std::unordered_map<ImageViewKey, VkImageView, ImageViewHash>;
    std::unique_ptr<ImageViewCache> mExtraViews;

    // Tracks the layout of each subresource, as mLayerCount rows of mLevelCount entries. This is
    // only allocated while the subresources are in different layouts. Otherwise, they are all in
    // mUniformLayout.
    std::unique_ptr<VulkanLayout[]> mSubresourceLayouts;

    // Note: In the case of a software decoded YUV frame we introduced a staging buffer
    // we need to copy the data from this source every time the data changes
    struct SoftwareYUVStaging{
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        uint32_t logicalWidth = 0;
        uint32_t logicalHeight = 0;
        // Note: this may or may not be acceptable on one hand this is a platform object
        // by definition it is platform agnostic. On the other hand this would be the
        // only place where a platform specific object is tied to the VulkanTexture.
        // External images that do not need the staging buffer also set it, in order to keep a
        // reference to the image.
        Platform::ExternalImageHandle ahbuffer;
    };
    // Only allocated for external images.
    std::unique_ptr<SoftwareYUVStaging> mSoftwareYUVStaging;

    VkFormat const mVkFormat;
    VkImageViewType const mViewType;
    VkImageUsageFlags const mUsage;
    uint32_t const mLayerCount;
    uint8_t const mLevelCount;
    VulkanLayout const mDefaultLayout;
    VulkanLayout mUniformLayout = VulkanLayout::UNDEFINED;
    bool const mIsProtected;

    friend struct VulkanTexture;
};

struct VulkanTexture : public HwTexture, fvkmemory::Resource {
    // Standard constructor for user-facing textures.
    VulkanTexture(VkDevice device, VkPhysicalDevice physicalDevice, VulkanContext const& context,
            VmaAllocator allocator, fvkmemory::ResourceManager* resourceManager,
            VulkanCommands* commands, SamplerType target, uint8_t levels, TextureFormat tformat,
            uint8_t samples, uint32_t w, uint32_t h, uint32_t depth, TextureUsage tusage,
            VulkanStagePool& stagePool, VulkanSmallImagePool const& smallImagePool);

    // Specialized constructor for internally created textures (e.g. from a swap chain)
    VulkanTexture(VulkanContext const& context, VkDevice device, VmaAllocator allocator,
            fvkmemory::ResourceManager* resourceManager, VulkanCommands* commands, VkImage image,
            VkDeviceMemory memory, VkFormat format, VkSamplerYcbcrConversion conversion,
            VkDeviceMemory stagingMemory, VkBuffer stagingBuffer, Platform::ExternalImageHandle ahBuffer,
            uint8_t levels, uint8_t samples, uint32_t width, uint32_t height, uint32_t depth,
            TextureUsage tusage, VulkanStagePool& stagePool,
            VkDeviceSize stagingBufferSize = 0, uint32_t stagingLogicalWidth = 0,
            uint32_t stagingLogicalHeight = 0);

    // Constructor for creating a texture view for wrt specific mip range
    VulkanTexture(VkDevice device, VkPhysicalDevice physicalDevice, VulkanContext const& context,
            VmaAllocator allocator, VulkanCommands* commands,
            fvkmemory::resource_ptr<VulkanTexture> src, uint8_t baseLevel, uint8_t levelCount);

    // Constructor for creating a texture view for swizzle.
    VulkanTexture(VkDevice device, VkPhysicalDevice physicalDevice, VulkanContext const& context,
            VmaAllocator allocator, VulkanCommands* commands,
            fvkmemory::resource_ptr<VulkanTexture> src, VkComponentMapping swizzle);

    ~VulkanTexture() = default;

    // Uploads data into a subregion of a 2D or 3D texture.
    void updateImage(const PixelBufferDescriptor& data, uint32_t width, uint32_t height,
            uint32_t depth, uint32_t xoffset, uint32_t yoffset, uint32_t zoffset, uint32_t miplevel);

    VkImageViewType getViewType() const {
        return mState->mViewType;
    }

    VkImageSubresourceRange const& getPrimaryViewRange() const { return mPrimaryViewRange; }

    VulkanLayout getSamplerLayout() const {
        if (!isSampleable()) {
            return VulkanLayout::UNDEFINED;
        }
        if (mState->mUsage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            return VulkanLayout::DEPTH_SAMPLER;
        }
        return VulkanLayout::FRAG_READ;
    }

    // Returns the layout for the intended use of this texture (and not the expected layout at the
    // time of the call.
    VulkanLayout getDefaultLayout() const;

    // Gets or creates a cached VkImageView for a subresource that can be used as a render
    // target attachment.  Unlike the primary image view, this always the identity swizzle.
    VkImageView getAttachmentView(VkImageSubresourceRange const& range, VkImageViewType type);

    VkImageView getView(VkImageSubresourceRange const& range);

    VkFormat getVkFormat() const {
        return mState->mVkFormat;
    }
    VkImage getVkImage() const {
        return mState->mTextureImage;
    }

    VulkanLayout getLayout(uint32_t layer, uint32_t level) const {
        return mState->getLayout(layer, level);
    }

    void setSidecar(fvkmemory::resource_ptr<VulkanTexture> sidecar) {
        mState->mSidecarMSAA = sidecar;
    }

    fvkmemory::resource_ptr<VulkanTexture> getSidecar() const {
        return mState->mSidecarMSAA;
    }

    void setStream(fvkmemory::resource_ptr<VulkanStream> stream) {
        mState->mStream = stream;
    }

    fvkmemory::resource_ptr<VulkanStream> getStream() const {
        return mState->mStream;
    }

    bool isTransientAttachment() const {
        return mState->mUsage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    }

    bool isSampleable() const {
        return mState->mUsage & VK_IMAGE_USAGE_SAMPLED_BIT;
    }

    bool getIsProtected() const {
        return mState->mIsProtected;
    }

    bool isYUVStaging() const {
        return getYUVStagingBuffer() != VK_NULL_HANDLE;
    }

    VkDeviceMemory getYUVStagingMemory() const {
        auto const& staging = mState->mSoftwareYUVStaging;
        return staging ? staging->memory : VK_NULL_HANDLE;
    }

    VkBuffer getYUVStagingBuffer() const {
        auto const& staging = mState->mSoftwareYUVStaging;
        return staging ? staging->buffer : VK_NULL_HANDLE;
    }

    Platform::ExternalImageHandle getYUVStagingHandle() const {
        auto const& staging = mState->mSoftwareYUVStaging;
        return staging ? staging->ahbuffer : Platform::ExternalImageHandle();
    }

    VkDeviceSize getYUVStagingBufferSize() const noexcept {
        auto const& staging = mState->mSoftwareYUVStaging;
        return staging ? staging->size : 0;
    }

    uint32_t getYUVStagingLogicalWidth() const noexcept {
        auto const& staging = mState->mSoftwareYUVStaging;
        return staging ? staging->logicalWidth : 0;
    }

    uint32_t getYUVStagingLogicalHeight() const noexcept {
        auto const& staging = mState->mSoftwareYUVStaging;
        return staging ? staging->logicalHeight : 0;
    }

    bool isExternallySampled() const { return mState->mYcbcr.conversion != VK_NULL_HANDLE; }

    bool transitionLayout(VulkanCommandBuffer* commands, VkImageSubresourceRange const& range,
            VulkanLayout newLayout);

    bool transitionLayout(VkCommandBuffer cmdbuf, VkImageSubresourceRange const& range,
            VulkanLayout newLayout);

    void attachmentToSamplerBarrier(VulkanCommandBuffer* commands,
            VkImageSubresourceRange const& range);

    void samplerToAttachmentBarrier(VulkanCommandBuffer* commands,
            VkImageSubresourceRange const& range);

    // Returns the preferred data plane of interest for all image views.
    // For now this always returns either DEPTH or COLOR.
    VkImageAspectFlags getImageAspect() const;

    // Returns whether every subresource of `range` is in `layout`.
    bool isInLayout(VkImageSubresourceRange const& range, VulkanLayout layout) const {
        return mState->isInLayout(range, layout);
    }

    // For implicit transition like the end of a render pass, we need to be able to set the layout
    // manually (outside of calls to transitionLayout).
    void setLayout(VkImageSubresourceRange const& range, VulkanLayout newLayout) {
        mState->setLayout(range, newLayout);
    }

    // This is used in the case of external images and external samplers. AHB might update the
    // conversion per-frame. This implies that we need to invalidate the view cache when that
    // happens.
    void setYcbcrConversion(VkSamplerYcbcrConversion conversion);

    VkSamplerYcbcrConversion getYcbcrConversion() const { return mState->mYcbcr.conversion; }

#if FVK_ENABLED(FVK_DEBUG_TEXTURE)
    void print() const;
#endif

private:
    // Gets or creates a cached VkImageView for a range of miplevels, array layers, viewType, and
    // swizzle (or not).
    VkImageView getImageView(VkImageSubresourceRange range, VkImageViewType viewType,
            VkComponentMapping swizzle);

    void updateImageWithBlit(const PixelBufferDescriptor& hostData, uint32_t width, uint32_t height,
            uint32_t depth, uint32_t xoffset, uint32_t yoffset, uint32_t zoffset, uint32_t miplevel);

    fvkmemory::resource_ptr<VulkanTextureState> mState;

    // Track the range of subresources that define the "primary" image view, which is the special
    // image view that gets bound to an actual texture sampler.
    VkImageSubresourceRange mPrimaryViewRange;

    VkComponentMapping mSwizzle {};
};

} // namespace filament::backend

#endif // TNT_FILAMENT_BACKEND_VULKANTEXTURE_H
