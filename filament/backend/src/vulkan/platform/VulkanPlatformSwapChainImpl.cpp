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

#include "VulkanPlatformSwapChainImpl.h"

#ifdef __ANDROID__
#include "AndroidNativeWindow.h"
#endif

#include "vulkan/utils/Definitions.h"
#include "vulkan/utils/Helper.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanConstants.h"

#include <backend/DriverEnums.h>

#include <algorithm>
#include <array>

#include <errno.h>


using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

struct AllocatedImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    bool isTransient = false;
};

AllocatedImage createImageAndMemory(VulkanContext const& context, VkDevice device,
        VkExtent2D extent, VkFormat format, bool isProtected, bool isReadable) {
    bool const isDepth = fvkutils::isVkDepthFormat(format) || fvkutils::isVkStencilFormat(format);
    bool useTransientDepth = isDepth && !isReadable && !isProtected &&
            context.isLazilyAllocatedMemorySupported();

    auto const makeImageInfo = [&](bool const transient) {
        VkImageUsageFlags usage = 0;
        if (isDepth) {
            usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            if (transient) {
                usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
            } else if (isReadable) {
                usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            }
        } else {
            // Filament expects blit() and readPixels() to work with swapchain color images
            // (see copyFrame() and readPixels()).
            usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        }
        return VkImageCreateInfo {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = isProtected ? VK_IMAGE_CREATE_PROTECTED_BIT : VkImageCreateFlags(0),
            .imageType = VK_IMAGE_TYPE_2D,
            .format = format,
            .extent = { extent.width, extent.height, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = usage,
        };
    };

    VkImageCreateInfo imageInfo = makeImageInfo(useTransientDepth);
    VkImage image = VK_NULL_HANDLE;
    VkResult result = vkCreateImage(device, &imageInfo, VKALLOC, &image);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "Unable to create image: " << static_cast<int32_t>(result);

    // Allocate memory for the VkImage and bind it.
    VkMemoryRequirements memReqs;
    vkGetImageMemoryRequirements(device, image, &memReqs);

    VkFlags requiredMemoryFlags =
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            (isProtected ? VK_MEMORY_PROPERTY_PROTECTED_BIT : 0U) |
            (useTransientDepth ? VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT : 0U);
    uint32_t memoryTypeIndex =
            context.selectMemoryType(memReqs.memoryTypeBits, requiredMemoryFlags);

    if (useTransientDepth && memoryTypeIndex >= VK_MAX_MEMORY_TYPES) {
        // The device exposes a lazily allocated memory type, but this depth format does not
        // support it. Fall back to a non-transient device-local depth image.
        vkDestroyImage(device, image, VKALLOC);
        useTransientDepth = false;
        imageInfo = makeImageInfo(false);
        result = vkCreateImage(device, &imageInfo, VKALLOC, &image);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Unable to create fallback depth image: " << static_cast<int32_t>(result);
        vkGetImageMemoryRequirements(device, image, &memReqs);
        requiredMemoryFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        memoryTypeIndex = context.selectMemoryType(memReqs.memoryTypeBits, requiredMemoryFlags);
    }

    FILAMENT_CHECK_POSTCONDITION(memoryTypeIndex < VK_MAX_MEMORY_TYPES)
            << "VulkanPlatformSwapChainBase: unable to find a memory type that meets requirements.";

    VkDeviceMemory imageMemory = VK_NULL_HANDLE;
    VkMemoryAllocateInfo const allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memoryTypeIndex,
    };
    result = vkAllocateMemory(device, &allocInfo, VKALLOC, &imageMemory);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS) << "Unable to allocate image memory."
                                                       << " error=" << static_cast<int32_t>(result);
    result = vkBindImageMemory(device, image, imageMemory, 0);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS) << "Unable to bind image."
                                                       << " error=" << static_cast<int32_t>(result);
    return { image, imageMemory, useTransientDepth };
}

VkFormat selectDepthFormat(fvkutils::VkFormatList const& depthFormats, bool hasStencil) {
    auto const formatItr = std::find_if(depthFormats.begin(), depthFormats.end(),
            hasStencil ? fvkutils::isVkStencilFormat : fvkutils::isVkDepthFormat);
    assert_invariant(
            formatItr != depthFormats.end() && "Cannot find suitable swapchain depth format");
    return *formatItr;
}

}// anonymous namespace

VulkanPlatformSwapChainBase::VulkanPlatformSwapChainBase(VulkanContext const& context,
        VkDevice device, VkQueue queue)
    : mContext(context),
      mDevice(device),
      mQueue(queue) {}

VulkanPlatformSwapChainBase::~VulkanPlatformSwapChainBase() = default;

void VulkanPlatformSwapChainBase::destroy() {
    if (mSwapChainBundle.depth) {
        vkDestroyImage(mDevice, mSwapChainBundle.depth, VKALLOC);
        if (mMemory.find(mSwapChainBundle.depth) != mMemory.end()) {
            vkFreeMemory(mDevice, mMemory.at(mSwapChainBundle.depth), VKALLOC);
            mMemory.erase(mSwapChainBundle.depth);
        }
    }
    mSwapChainBundle.depth = VK_NULL_HANDLE;
    mSwapChainBundle.isDepthTransient = false;

    // Note: Hardware-backed swapchain images are not owned by us and should not be destroyed.
    mSwapChainBundle.colors.clear();
}

VulkanPlatformSwapChainBase::CreatedImage VulkanPlatformSwapChainBase::createImage(
        VkExtent2D extent, VkFormat format, bool isProtected, bool isReadable) {
    AllocatedImage const created =
            createImageAndMemory(mContext, mDevice, extent, format, isProtected, isReadable);
    mMemory.insert({ created.image, created.memory });
    return { created.image, created.isTransient };
}

bool VulkanPlatformSwapChainBase::queryCompositorTiming(
        CompositorTiming* outCompositorTiming) const {
    return false;
}

bool VulkanPlatformSwapChainBase::setPresentFrameId(uint64_t frameId) const { return false; }

void VulkanPlatformSwapChainBase::setPresentationTime(int64_t frameId) noexcept {}

bool VulkanPlatformSwapChainBase::queryFrameTimestamps(uint64_t frameId,
        FrameTimestamps* outFrameTimestamps) const {
    return false;
}

int VulkanPlatformSwapChainBase::setFrameRate(float,
        Platform::FrameRateCompatibility, Platform::ChangeFrameRateStrategy) const {
    return 0;
}

VulkanPlatformSurfaceSwapChain::VulkanPlatformSurfaceSwapChain(VulkanContext const& context,
        VkPhysicalDevice physicalDevice, VkDevice device, VkQueue queue, VkInstance instance,
        VkSurfaceKHR surface, VkExtent2D fallbackExtent, void* nativeWindow, uint64_t flags,
        uint32_t desiredImageCount)
    : VulkanPlatformSwapChainBase(context, device, queue),
      mInstance(instance),
      mPhysicalDevice(physicalDevice),
      mSurface(surface),
      mFallbackExtent(fallbackExtent),
      mUsesRGB((flags & backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE) != 0),
      mHasStencil((flags & backend::SWAP_CHAIN_HAS_STENCIL_BUFFER) != 0),
      mIsProtected((flags & backend::SWAP_CHAIN_CONFIG_PROTECTED_CONTENT) != 0),
      mIsReadable((flags & backend::SWAP_CHAIN_CONFIG_READABLE) != 0),
      mDesiredImageCount(desiredImageCount),
      mNativeWindow(nativeWindow) {
    assert_invariant(surface);
    create();
}

uint32_t VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(
        uint32_t const requestedImageCount, uint32_t const minImageCount,
        uint32_t const maxImageCount) noexcept {
    // Request one more than minImageCount for double-buffered surfaces (avoiding presentation
    // stalls), but cap the default heuristic at 3 when minImageCount is already 3+ so we do not
    // allocate an unnecessary 4th full-resolution swapchain image.
    uint32_t desiredImageCount = requestedImageCount != 0
            ? std::max(requestedImageCount, minImageCount)
            : (minImageCount >= 3 ? minImageCount : minImageCount + 1);

    // According to section 30.5 of VK 1.1, maxImageCount of zero means "that there is no limit on
    // the number of images, though there may be limits related to the total amount of memory used
    // by presentable images."
    if (maxImageCount != 0 && desiredImageCount > maxImageCount) {
        desiredImageCount = maxImageCount;
    }
    return desiredImageCount;
}

VulkanPlatformSurfaceSwapChain::~VulkanPlatformSurfaceSwapChain() {
    VulkanPlatformSurfaceSwapChain::destroy();
    vkDestroySurfaceKHR(mInstance, mSurface, VKALLOC);
}

VkResult VulkanPlatformSurfaceSwapChain::create() {
    if (UTILS_VERY_UNLIKELY(mSurfaceLost)) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

#ifdef __ANDROID__
    // Frame timestamps only mean something for windows SurfaceFlinger composites. Enabling them
    // on other consumers, such as a MediaCodec input surface, can crash the codec process and
    // the app.
    if (NativeWindow::queuesToWindowComposer(static_cast<ANativeWindow*>(mNativeWindow))) {
        NativeWindow::enableFrameTimestamps(static_cast<ANativeWindow*>(mNativeWindow), true);
    }
    // on Android, disable producer throttling
    if (NativeWindow::isProducerThrottlingSupported()) {
        NativeWindow::setProducerThrottlingEnabled(
                static_cast<ANativeWindow*>(mNativeWindow), false);
    }
#endif

    VkSurfaceFormatKHR surfaceFormat = {};
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mPhysicalDevice, mSurface, &caps);

    uint32_t const maxImageCount = caps.maxImageCount;
    uint32_t const minImageCount = caps.minImageCount;
    uint32_t const desiredImageCount =
            selectSwapChainImageCount(mDesiredImageCount, minImageCount, maxImageCount);
    if (mDesiredImageCount != 0 && maxImageCount != 0 && mDesiredImageCount > maxImageCount) {
        FVK_LOGW << "Requested swap chain image count (" << mDesiredImageCount
                 << ") exceeds maxImageCount (" << maxImageCount << "); clamping to "
                 << desiredImageCount << ".";
    }

    // Find a suitable surface format.
    FixedCapacityVector<VkSurfaceFormatKHR> const surfaceFormats
            = fvkutils::enumerate(vkGetPhysicalDeviceSurfaceFormatsKHR, mPhysicalDevice, mSurface);

    // We could get no surface formats if the we've gotten a VK_ERROR_SURFACE_LOST_KHR.
    if (UTILS_VERY_UNLIKELY(surfaceFormats.empty())) {
        mSurfaceLost = true;
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    std::array<VkFormat, 2> expectedFormats = {
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_UNORM,
    };
    if (mUsesRGB) {
        expectedFormats = {
            VK_FORMAT_R8G8B8A8_SRGB,
            VK_FORMAT_B8G8R8A8_SRGB,
        };
    }
    for (VkSurfaceFormatKHR const& format: surfaceFormats) {
        if (std::any_of(expectedFormats.begin(), expectedFormats.end(),
                    [&format](VkFormat f) { return f == format.format; })) {
            surfaceFormat = format;
            break;
        }
    }
    FILAMENT_CHECK_POSTCONDITION(surfaceFormat.format != VK_FORMAT_UNDEFINED)
            << "Cannot find suitable swapchain format";

    // Verify that our chosen present mode is supported. In practice all devices support the FIFO
    // mode, but we check for it anyway for completeness.  (and to avoid validation warnings)
    VkPresentModeKHR const desiredPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    FixedCapacityVector<VkPresentModeKHR> presentModes = fvkutils::enumerate(
            vkGetPhysicalDeviceSurfacePresentModesKHR, mPhysicalDevice, mSurface);

    // We will have no present modes if the we've gotten a VK_ERROR_SURFACE_LOST_KHR.
    if (UTILS_VERY_UNLIKELY(presentModes.empty())) {
        mSurfaceLost = true;
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    bool const foundSuitablePresentMode = std::find(presentModes.begin(), presentModes.end(),
                                            desiredPresentMode) != presentModes.end();
    FILAMENT_CHECK_POSTCONDITION(foundSuitablePresentMode)
            << "Desired present mode is not supported by this device.";

    // Create the low-level swap chain.
    if (caps.currentExtent.width == VULKAN_UNDEFINED_EXTENT
            || caps.currentExtent.height == VULKAN_UNDEFINED_EXTENT) {
        mSwapChainBundle.extent = mFallbackExtent;
    } else {
        mSwapChainBundle.extent = caps.currentExtent;
    }

    VkCompositeAlphaFlagBitsKHR const compositeAlpha
            = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
                      ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                      : VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;

    VkSwapchainCreateInfoKHR const createInfo{
            .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
            .flags = mIsProtected ? VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR :
                VkSwapchainCreateFlagsKHR(0),
            .surface = mSurface,
            .minImageCount = desiredImageCount,
            .imageFormat = surfaceFormat.format,
            .imageColorSpace = surfaceFormat.colorSpace,
            .imageExtent = mSwapChainBundle.extent,
            .imageArrayLayers = 1,
            .imageUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
              | VK_IMAGE_USAGE_TRANSFER_DST_BIT // Allows use as a blit destination (for copyFrame)
              | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,// Allows use as a blit source (for readPixels)

            // TODO: Setting the preTransform to IDENTITY means we are letting the Android
            // Compositor handle the rotation. In some situations it might be more efficient to
            // handle this ourselves by setting this field to be equal to the currentTransform mask
            // in the caps, but this would involve adjusting the MVP, derivatives in GLSL, and
            // possibly more.
            // https://android-developers.googleblog.com/2020/02/handling-device-orientation-efficiently.html
            .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,

            .compositeAlpha = compositeAlpha,
            .presentMode = desiredPresentMode,
            .clipped = VK_TRUE,

            .oldSwapchain = mSwapchain,
    };
    VkResult result = vkCreateSwapchainKHR(mDevice, &createInfo, VKALLOC, &mSwapchain);

    if (UTILS_VERY_UNLIKELY(result != VK_SUCCESS)) {
        mSurfaceLost = true;
        LOG(ERROR) << "vkCreateSwapchainKHR failed. error=" << static_cast<int32_t>(result);
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    mSwapChainBundle.colors = fvkutils::enumerate(vkGetSwapchainImagesKHR, mDevice, mSwapchain);
    mSwapChainBundle.colorFormat = surfaceFormat.format;
    mSwapChainBundle.depthFormat =
            selectDepthFormat(mContext.getAttachmentDepthStencilFormats(), mHasStencil);
    CreatedImage const depth = createImage(mSwapChainBundle.extent,
            mSwapChainBundle.depthFormat, mIsProtected, mIsReadable);
    mSwapChainBundle.depth = depth.image;
    mSwapChainBundle.isProtected = mIsProtected;
    mSwapChainBundle.isReadable = mIsReadable;
    mSwapChainBundle.isDepthTransient = depth.isTransient;

    FVK_LOGI << "vkCreateSwapchain"
           << ": " << mSwapChainBundle.extent.width << "x" << mSwapChainBundle.extent.height << ", "
           << surfaceFormat.format << ", " << surfaceFormat.colorSpace << ", "
           << "swapchain-size=" << mSwapChainBundle.colors.size() << ", "
           << "identity-transform=" << (caps.currentTransform == 1) << ", "
           << "depth=" << mSwapChainBundle.depthFormat << ", "
           << "protected=" << mSwapChainBundle.isProtected << ", "
           << "readable=" << mSwapChainBundle.isReadable << ", "
           << "transient-depth=" << mSwapChainBundle.isDepthTransient;

    VkSemaphoreCreateInfo const semaphoreCreateInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };

    for (uint32_t i = 0; i < IMAGE_READY_SEMAPHORE_COUNT; ++i) {
        VkResult result = vkCreateSemaphore(mDevice, &semaphoreCreateInfo, nullptr,
                mImageReady + i);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Failed to create semaphore."
                << " error=" << static_cast<int32_t>(result);
    }

    return result;
}

VkResult VulkanPlatformSurfaceSwapChain::acquire(VulkanPlatform::ImageSyncData* outImageSyncData) {
    if (UTILS_VERY_UNLIKELY(mSurfaceLost)) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    mCurrentImageReadyIndex = (mCurrentImageReadyIndex + 1) % IMAGE_READY_SEMAPHORE_COUNT;
    outImageSyncData->imageReadySemaphore = mImageReady[mCurrentImageReadyIndex];
    VkResult result = vkAcquireNextImageKHR(mDevice, mSwapchain, UINT64_MAX,
            outImageSyncData->imageReadySemaphore, VK_NULL_HANDLE, &outImageSyncData->imageIndex);

    // Users should be notified of a suboptimal surface, but it should not cause a cascade of
    // log messages or a loop of re-creations.
    if (result == VK_SUBOPTIMAL_KHR && !mSuboptimal) {
        FVK_LOGW << "Vulkan Driver: Suboptimal swap chain.";
        mSuboptimal = true;
    }

    if (UTILS_VERY_UNLIKELY(result == VK_ERROR_SURFACE_LOST_KHR)) {
        mSurfaceLost = true;
    }

    return result;
}

VkResult VulkanPlatformSurfaceSwapChain::present(uint32_t index, VkSemaphore finished) {
    if (UTILS_VERY_UNLIKELY(mSurfaceLost)) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    uint32_t currentIndex = index;
    VkSemaphore finishedDrawing = finished;

    VkPresentTimeGOOGLE presentTime = {
        .presentID = mArbitraryFrameId++,
        .desiredPresentTime = uint64_t(mPresentationTime),
    };

    VkPresentTimesInfoGOOGLE presentTimeInfoGoogle = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE,
        .swapchainCount = 1,
        .pTimes = &presentTime,
    };

    VkPresentInfoKHR presentInfo = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &finishedDrawing,
        .swapchainCount = 1,
        .pSwapchains = &mSwapchain,
        .pImageIndices = &currentIndex,
    };

    if (mContext.isGoogleDisplayTimingEnabled() && mPresentationTime != 0) {
        presentInfo.pNext = &presentTimeInfoGoogle;
    }

    VkResult result = vkQueuePresentKHR(mQueue, &presentInfo);

    // On Android Q and above, a suboptimal surface is always reported after screen rotation:
    // https://android-developers.googleblog.com/2020/02/handling-device-orientation-efficiently.html
    if (result == VK_SUBOPTIMAL_KHR && !mSuboptimal) {
        FVK_LOGW << "Vulkan Driver: Suboptimal swap chain.";
        mSuboptimal = true;
    }
    if (UTILS_VERY_UNLIKELY(result == VK_ERROR_SURFACE_LOST_KHR)) {
        mSurfaceLost = true;
    }

    return result;
}

bool VulkanPlatformSurfaceSwapChain::hasResized() const {
    if (UTILS_VERY_UNLIKELY(mSurfaceLost)) {
        // We return "false" here to indicate that we're in a bad state and will not trigger the
        // recreate path.
        return false;
    }

    VkSurfaceCapabilitiesKHR caps;
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mPhysicalDevice, mSurface, &caps);

    if (UTILS_VERY_UNLIKELY(result == VK_ERROR_SURFACE_LOST_KHR)) {
        mSurfaceLost = true;
        return false;
    }

    VkExtent2D perceivedExtent = caps.currentExtent;
    // Create the low-level swap chain.
    if (perceivedExtent.width == VULKAN_UNDEFINED_EXTENT
            || perceivedExtent.height == VULKAN_UNDEFINED_EXTENT) {
        perceivedExtent = mFallbackExtent;
    }
    return !fvkutils::equivalent(mSwapChainBundle.extent, perceivedExtent);
}

bool VulkanPlatformSurfaceSwapChain::isProtected() const {
    return mIsProtected;
}

int VulkanPlatformSurfaceSwapChain::setFrameRate(float const frameRate,
        Platform::FrameRateCompatibility const compatibility,
        Platform::ChangeFrameRateStrategy const strategy) const {
#ifdef __ANDROID__
    return mNativeWindow ? NativeWindow::setFrameRate(
            static_cast<ANativeWindow*>(mNativeWindow), frameRate, compatibility, strategy) : -ENOSYS;
#else
    return 0;
#endif
}

bool VulkanPlatformSurfaceSwapChain::queryCompositorTiming(
        CompositorTiming* outCompositorTiming) const {
#ifdef __ANDROID__
    // fallback to private APIs
    if (UTILS_VERY_LIKELY(mNativeWindow)) {
        CompositorTiming::duration_ns dummyCompositeDeadlineLatency;
        int const status = NativeWindow::getCompositorTiming(
                static_cast<ANativeWindow*>(mNativeWindow),
                &dummyCompositeDeadlineLatency,
                &outCompositorTiming->compositeInterval,
                &outCompositorTiming->compositeToPresentLatency);
        if (status == 0) {
            return true;
        }
    }
#endif
    return VulkanPlatformSwapChainBase::queryCompositorTiming(outCompositorTiming);
}

bool VulkanPlatformSurfaceSwapChain::setPresentFrameId(uint64_t frameId) const {
#ifdef __ANDROID__
    return mImpl.setPresentFrameId(static_cast<ANativeWindow*>(mNativeWindow), frameId);
#endif
    return VulkanPlatformSwapChainBase::setPresentFrameId(frameId);
}

void VulkanPlatformSurfaceSwapChain::setPresentationTime(int64_t presentationTime) noexcept {
    mPresentationTime = presentationTime;
}

bool VulkanPlatformSurfaceSwapChain::queryFrameTimestamps(uint64_t const frameId,
        FrameTimestamps* outFrameTimestamps) const {
#ifdef __ANDROID__
    uint64_t const hwFrameId = mImpl.getFrameId(frameId);
    if (hwFrameId == std::numeric_limits<uint64_t>::max()) {
        return false;
    }
    // fallback to private APIs
    int const status = NativeWindow::getFrameTimestamps(
            static_cast<ANativeWindow*>(mNativeWindow), hwFrameId,
            &outFrameTimestamps->requestedPresentTime,
            &outFrameTimestamps->acquireTime,
            &outFrameTimestamps->latchTime,
            &outFrameTimestamps->firstCompositionStartTime,
            &outFrameTimestamps->lastCompositionStartTime,
            &outFrameTimestamps->gpuCompositionDoneTime,
            &outFrameTimestamps->displayPresentTime,
            &outFrameTimestamps->dequeueReadyTime,
            &outFrameTimestamps->releaseTime);
    if (status == 0) {
        return true;
    }
#endif
    return VulkanPlatformSwapChainBase::queryFrameTimestamps(frameId, outFrameTimestamps);
}

// Non-virtual override
VkResult VulkanPlatformSurfaceSwapChain::recreate() {
    destroy();
    return create();
}

void VulkanPlatformSurfaceSwapChain::destroy() {
    // The next part is not ideal. We don't have a good signal on when it's ok to destroy
    // a swapchain. This is a spec oversight and mentioned as much:
    // https://github.com/KhronosGroup/Vulkan-Docs/issues/1678
    //
    // One workaround [1] is:
    // https://docs.vulkan.org/samples/latest/samples/api/swapchain_recreation/README.html
    //
    // The proper fix is to use VK_EXT_swapchain_maintenance1, but availability of this extension is
    // unknown (not yet ratified).
    //
    // Instead of adding too much mechanics, we're taking a hacksaw to the problem - just wait for
    // the queue to be idle. The hope is that this only happens on resize, where performance
    // degradation is less obvious (until, of course, people complain about lag when rotating their
    // phone). If necessary, we can revisit and implement the workaround [1].
    vkQueueWaitIdle(mQueue);

    VulkanPlatformSwapChainBase::destroy();

    for (uint32_t i = 0; i < IMAGE_READY_SEMAPHORE_COUNT; ++i) {
        if (mImageReady[i] != VK_NULL_HANDLE) {
            vkDestroySemaphore(mDevice, mImageReady[i], VKALLOC);
            mImageReady[i] = VK_NULL_HANDLE;
        }
    }
    if (mSwapchain) {
        vkDestroySwapchainKHR(mDevice, mSwapchain, VKALLOC);
        mSwapchain = VK_NULL_HANDLE;
    }
}

VulkanPlatformHeadlessSwapChain::VulkanPlatformHeadlessSwapChain(VulkanContext const& context,
        VkDevice device, VkQueue queue, VkExtent2D extent, uint64_t flags)
    : VulkanPlatformSwapChainBase(context, device, queue),
      mCurrentIndex(0) {
    bool const isReadable = (flags & backend::SWAP_CHAIN_CONFIG_READABLE) != 0;
    mSwapChainBundle.extent = extent;
    mSwapChainBundle.colorFormat = (flags & backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE) != 0
                                           ? VK_FORMAT_R8G8B8A8_SRGB
                                           : VK_FORMAT_R8G8B8A8_UNORM;
    mSwapChainBundle.isReadable = isReadable;

    auto& images = mSwapChainBundle.colors;
    images.reserve(HEADLESS_SWAPCHAIN_SIZE);
    images.resize(HEADLESS_SWAPCHAIN_SIZE);
    for (size_t i = 0; i < HEADLESS_SWAPCHAIN_SIZE; ++i) {
        images[i] = createImage(extent, mSwapChainBundle.colorFormat, false, isReadable).image;
    }

    bool const hasStencil = (flags & backend::SWAP_CHAIN_HAS_STENCIL_BUFFER) != 0;
    mSwapChainBundle.depthFormat =
            selectDepthFormat(mContext.getAttachmentDepthStencilFormats(), hasStencil);
    CreatedImage const depth =
            createImage(extent, mSwapChainBundle.depthFormat, false, isReadable);
    mSwapChainBundle.depth = depth.image;
    mSwapChainBundle.isDepthTransient = depth.isTransient;
}

VulkanPlatformHeadlessSwapChain::~VulkanPlatformHeadlessSwapChain() {
    VulkanPlatformHeadlessSwapChain::destroy();
}

VkResult VulkanPlatformHeadlessSwapChain::present(uint32_t index, VkSemaphore finished) {
    // No-op for headless swapchain.
    return VK_SUCCESS;
}

VkResult VulkanPlatformHeadlessSwapChain::acquire(VulkanPlatform::ImageSyncData* outImageSyncData) {
    outImageSyncData->imageIndex = mCurrentIndex;
    mCurrentIndex = (mCurrentIndex + 1) % HEADLESS_SWAPCHAIN_SIZE;
    return VK_SUCCESS;
}

int VulkanPlatformHeadlessSwapChain::setFrameRate(float,
        Platform::FrameRateCompatibility, Platform::ChangeFrameRateStrategy) const {
#ifdef __ANDROID__
    return -ENOSYS;
#else
    return 0;
#endif
}

void VulkanPlatformHeadlessSwapChain::destroy() {
    // This is only ever called from the destructor since headless does not recreate.
    for (auto image: mSwapChainBundle.colors) {
        vkDestroyImage(mDevice, image, VKALLOC);
        if (mMemory.find(image) != mMemory.end()) {
            vkFreeMemory(mDevice, mMemory.at(image), VKALLOC);
            mMemory.erase(image);
        }
    }
    mSwapChainBundle.colors.clear();

    // Still need to call through to free the depth image.  But must do it after releasing the color
    // images.
    VulkanPlatformSwapChainBase::destroy();
}

}// namespace filament::backend
