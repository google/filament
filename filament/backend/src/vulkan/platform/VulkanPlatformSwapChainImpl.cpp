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
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <utility>

#include <errno.h>


using namespace bluevk;
using namespace utils;

namespace filament::backend {

namespace {

std::tuple<VkImage, VkDeviceMemory> createImageAndMemory(VulkanContext const& context,
        VkDevice device, VkExtent2D extent, VkFormat format, bool isProtected) {
    bool const isDepth = fvkutils::isVkDepthFormat(format);
    // Filament expects blit() to work with any texture, so we almost always set these usage flags
    // (see copyFrame() and readPixels()).
    VkImageUsageFlags const blittable =
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

    VkImageCreateInfo imageInfo {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = isProtected ? VK_IMAGE_CREATE_PROTECTED_BIT : VkImageCreateFlags(0),
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {extent.width, extent.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = blittable | (isDepth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                      : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT),
    };
    VkImage image;
    VkResult result = vkCreateImage(device, &imageInfo, VKALLOC, &image);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "Unable to create image: " << static_cast<int32_t>(result);

    // Allocate memory for the VkImage and bind it.
    VkDeviceMemory imageMemory;
    VkMemoryRequirements memReqs;
    vkGetImageMemoryRequirements(device, image, &memReqs);

    const VkFlags requiredMemoryFlags =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        (isProtected ? VK_MEMORY_PROPERTY_PROTECTED_BIT : 0U);
    uint32_t memoryTypeIndex
            = context.selectMemoryType(memReqs.memoryTypeBits, requiredMemoryFlags);

    FILAMENT_CHECK_POSTCONDITION(memoryTypeIndex < VK_MAX_MEMORY_TYPES)
            << "VulkanPlatformSwapChainBase: unable to find a memory type that meets requirements.";

    VkMemoryAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memoryTypeIndex,
    };
    result = vkAllocateMemory(device, &allocInfo, nullptr, &imageMemory);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS) << "Unable to allocate image memory."
                                                       << " error=" << static_cast<int32_t>(result);
    result = vkBindImageMemory(device, image, imageMemory, 0);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS) << "Unable to bind image."
                                                       << " error=" << static_cast<int32_t>(result);
    return std::tuple(image, imageMemory);
}

constexpr VkPresentModeKHR PRESENT_MODE = VK_PRESENT_MODE_FIFO_KHR;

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
        destroyImage(mSwapChainBundle.depth);
    }
    mSwapChainBundle.depth = VK_NULL_HANDLE;

    // Note: Hardware-backed swapchain images are not owned by us and should not be destroyed.
    mSwapChainBundle.colors.clear();
}

VkImage VulkanPlatformSwapChainBase::createImage(VkExtent2D extent, VkFormat format,
        bool isProtected) {
    auto [image, memory] = createImageAndMemory(mContext, mDevice, extent, format, isProtected);
    mMemory.insert({image, memory});
    return image;
}

void VulkanPlatformSwapChainBase::destroyImage(VkImage image) {
    vkDestroyImage(mDevice, image, VKALLOC);
    if (auto const pos = mMemory.find(image); pos != mMemory.end()) {
        vkFreeMemory(mDevice, pos->second, VKALLOC);
        mMemory.erase(pos);
    }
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
        VkPhysicalDevice physicalDevice, VkDevice device, VkQueue queue, VkQueue protectedQueue,
        VkInstance instance, VkSurfaceKHR surface, VkExtent2D fallbackExtent, void* nativeWindow,
        uint64_t flags)
    : VulkanPlatformSwapChainBase(context, device, queue),
      mInstance(instance),
      mPhysicalDevice(physicalDevice),
      mSurface(surface),
      mProtectedQueue((flags & backend::SWAP_CHAIN_CONFIG_PROTECTED_CONTENT) != 0
                              ? protectedQueue
                              : VK_NULL_HANDLE),
      mFallbackExtent(fallbackExtent),
      mUsesRGB((flags & backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE) != 0),
      mHasStencil((flags & backend::SWAP_CHAIN_HAS_STENCIL_BUFFER) != 0),
      mIsProtected((flags & backend::SWAP_CHAIN_CONFIG_PROTECTED_CONTENT) != 0),
      mNativeWindow(nativeWindow) {
    assert_invariant(surface);
    for (VkSemaphore& semaphore: mImageReady) {
        semaphore = createSemaphore();
    }
    create();
}

VulkanPlatformSurfaceSwapChain::~VulkanPlatformSurfaceSwapChain() {
    VulkanPlatformSurfaceSwapChain::destroy();
    vkDestroySurfaceKHR(mInstance, mSurface, VKALLOC);
}

bool VulkanPlatformSurfaceSwapChain::selectSurfaceFormat() {
    // Find a suitable surface format.
    FixedCapacityVector<VkSurfaceFormatKHR> const surfaceFormats
            = fvkutils::enumerate(vkGetPhysicalDeviceSurfaceFormatsKHR, mPhysicalDevice, mSurface);

    // We could get no surface formats if the we've gotten a VK_ERROR_SURFACE_LOST_KHR.
    if (UTILS_VERY_UNLIKELY(surfaceFormats.empty())) {
        return false;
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
    VkSurfaceFormatKHR surfaceFormat = {};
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
    FixedCapacityVector<VkPresentModeKHR> const presentModes = fvkutils::enumerate(
            vkGetPhysicalDeviceSurfacePresentModesKHR, mPhysicalDevice, mSurface);

    // We will have no present modes if the we've gotten a VK_ERROR_SURFACE_LOST_KHR.
    if (UTILS_VERY_UNLIKELY(presentModes.empty())) {
        return false;
    }

    bool const foundSuitablePresentMode = std::find(presentModes.begin(), presentModes.end(),
                                            PRESENT_MODE) != presentModes.end();
    FILAMENT_CHECK_POSTCONDITION(foundSuitablePresentMode)
            << "Desired present mode is not supported by this device.";

    mSurfaceFormat = surfaceFormat;
    return true;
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

    VkSurfaceCapabilitiesKHR caps;
    if (UTILS_VERY_UNLIKELY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mPhysicalDevice, mSurface,
                &caps) != VK_SUCCESS)) {
        mSurfaceLost = true;
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    // The general advice is to require one more than the minimum swap chain length, since the
    // absolute minimum could easily require waiting for a driver or presentation layer to release
    // the previous frame's buffer. The only situation in which we'd ask for the minimum length is
    // when using a MAILBOX presentation strategy for low-latency situations where tearing is
    // acceptable.
    uint32_t const maxImageCount = caps.maxImageCount;
    uint32_t const minImageCount = caps.minImageCount;
    uint32_t desiredImageCount = minImageCount + 1;

    // According to section 30.5 of VK 1.1, maxImageCount of zero means "that there is no limit on
    // the number of images, though there may be limits related to the total amount of memory used
    // by presentable images."
    if (maxImageCount != 0 && desiredImageCount > maxImageCount) {
        FVK_LOGE << "Swap chain does not support " << desiredImageCount << " images.";
        desiredImageCount = caps.minImageCount;
    }

    // There is usually no need to select the format again when recreating.
    bool const isFormatCached = mSurfaceFormat.format != VK_FORMAT_UNDEFINED;
    if (!isFormatCached && !selectSurfaceFormat()) {
        mSurfaceLost = true;
        return VK_ERROR_SURFACE_LOST_KHR;
    }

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

    VkSwapchainCreateInfoKHR createInfo{
            .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
            .flags = mIsProtected ? VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR :
                VkSwapchainCreateFlagsKHR(0),
            .surface = mSurface,
            .minImageCount = desiredImageCount,
            .imageFormat = mSurfaceFormat.format,
            .imageColorSpace = mSurfaceFormat.colorSpace,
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
            .presentMode = PRESENT_MODE,
            .clipped = VK_TRUE,

            .oldSwapchain = mRetiredSwapchains.empty() ? VK_NULL_HANDLE
                                                       : mRetiredSwapchains.back().swapchain,
    };
    VkResult result = vkCreateSwapchainKHR(mDevice, &createInfo, VKALLOC, &mSwapchain);

    // The surface might not support the format anymore, for example if the window moved to another
    // display.
    if (UTILS_VERY_UNLIKELY(result != VK_SUCCESS && result != VK_ERROR_SURFACE_LOST_KHR &&
                isFormatCached)) {
        VkSurfaceFormatKHR const previous = mSurfaceFormat;
        if (selectSurfaceFormat() && (mSurfaceFormat.format != previous.format ||
                    mSurfaceFormat.colorSpace != previous.colorSpace)) {
            createInfo.imageFormat = mSurfaceFormat.format;
            createInfo.imageColorSpace = mSurfaceFormat.colorSpace;
            // The old swapchain can't be used again, even though the previous call failed.
            createInfo.oldSwapchain = VK_NULL_HANDLE;
            result = vkCreateSwapchainKHR(mDevice, &createInfo, VKALLOC, &mSwapchain);
        }
    }

    if (UTILS_VERY_UNLIKELY(result != VK_SUCCESS)) {
        mSurfaceLost = true;
        LOG(ERROR) << "vkCreateSwapchainKHR failed. error=" << static_cast<int32_t>(result);
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    mSwapChainBundle.colors = fvkutils::enumerate(vkGetSwapchainImagesKHR, mDevice, mSwapchain);
    mSwapChainBundle.colorFormat = mSurfaceFormat.format;
    mSwapChainBundle.depthFormat =
            selectDepthFormat(mContext.getAttachmentDepthStencilFormats(), mHasStencil);
    mSwapChainBundle.depth = createImage(mSwapChainBundle.extent,
            mSwapChainBundle.depthFormat, mIsProtected);
    mSwapChainBundle.isProtected = mIsProtected;

    FVK_LOGI << "vkCreateSwapchain"
           << ": " << mSwapChainBundle.extent.width << "x" << mSwapChainBundle.extent.height << ", "
           << mSurfaceFormat.format << ", " << mSurfaceFormat.colorSpace << ", "
           << "swapchain-size=" << mSwapChainBundle.colors.size() << ", "
           << "identity-transform=" << (caps.currentTransform == 1) << ", "
           << "depth=" << mSwapChainBundle.depthFormat << ", "
           << "protected=" << mSwapChainBundle.isProtected;

    return result;
}

VkSemaphore VulkanPlatformSurfaceSwapChain::createSemaphore() const {
    VkSemaphoreCreateInfo const createInfo = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
    };
    VkSemaphore semaphore = VK_NULL_HANDLE;
    VkResult const result = vkCreateSemaphore(mDevice, &createInfo, VKALLOC, &semaphore);
    FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
            << "Failed to create semaphore."
            << " error=" << static_cast<int32_t>(result);
    return semaphore;
}

VkResult VulkanPlatformSurfaceSwapChain::acquire(VulkanPlatform::ImageSyncData* outImageSyncData) {
    if (UTILS_VERY_UNLIKELY(mSurfaceLost)) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }

    uint32_t const imageReadyIndex = (mCurrentImageReadyIndex + 1) % IMAGE_READY_SEMAPHORE_COUNT;
    outImageSyncData->imageReadySemaphore = mImageReady[imageReadyIndex];
    VkResult const result = vkAcquireNextImageKHR(mDevice, mSwapchain, UINT64_MAX,
            outImageSyncData->imageReadySemaphore, VK_NULL_HANDLE, &outImageSyncData->imageIndex);

    // A failed acquire leaves the semaphore unsignaled, so the next acquire can use it.
    if (UTILS_LIKELY(result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)) {
        mCurrentImageReadyIndex = imageReadyIndex;
        mImageAcquired = true;
    }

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

    VkResult const result = vkQueuePresentKHR(mQueue, &presentInfo);
    mImageAcquired = false;
    if (UTILS_LIKELY(result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)) {
        mPresentCount++;
        gcRetiredSwapchains();
    }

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
#ifdef __ANDROID__
    // On Android, neither vkAcquireNextImageKHR() nor vkQueuePresentKHR() report a change of the
    // window size. Querying the window is much cheaper than querying the surface capabilities.
    VkExtent2D extent;
    if (UTILS_LIKELY(!mSurfaceLost) &&
            NativeWindow::getDefaultSize(static_cast<ANativeWindow*>(mNativeWindow),
                    &extent.width, &extent.height)) {
        return !fvkutils::equivalent(mSwapChainBundle.extent, extent);
    }
#endif
    // On other platforms, vkAcquireNextImageKHR() and vkQueuePresentKHR() report it.
    return false;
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
    if (UTILS_VERY_UNLIKELY(mSurfaceLost)) {
        return VK_ERROR_SURFACE_LOST_KHR;
    }
    retire();
    return create();
}

void VulkanPlatformSurfaceSwapChain::retire() {
    // When resizing continuously, swapchains don't live long enough for gcRetiredSwapchains() to
    // destroy the previous ones. Wait for them here to bound the memory used.
    if (UTILS_UNLIKELY(mRetiredSwapchains.size() >= MAX_RETIRED_SWAPCHAIN_COUNT) &&
            waitForQueues()) {
        for (RetiredSwapchain const& retired: mRetiredSwapchains) {
            destroyRetiredSwapchain(retired);
        }
        mRetiredSwapchains.clear();
    }

    VkSemaphore imageReady = VK_NULL_HANDLE;
    if (mImageAcquired) {
        // This happens when an acquire returned VK_SUBOPTIMAL_KHR. Nothing will ever wait on the
        // semaphore, so it will stay signaled and it can't be used for another acquire.
        imageReady = std::exchange(mImageReady[mCurrentImageReadyIndex], createSemaphore());
        mImageAcquired = false;
    }

    mRetiredSwapchains.push_back({
        .swapchain = std::exchange(mSwapchain, VK_NULL_HANDLE),
        .depth = std::exchange(mSwapChainBundle.depth, VK_NULL_HANDLE),
        .imageReady = imageReady,
        .fence = VK_NULL_HANDLE,
        .protectedFence = VK_NULL_HANDLE,
    });
    mSwapChainBundle.colors.clear();
    mPresentCount = 0;
}

void VulkanPlatformSurfaceSwapChain::gcRetiredSwapchains() {
    // Vulkan has no direct way to know when the presentation engine is done with a swapchain,
    // short of using VK_EXT_swapchain_maintenance1:
    // https://github.com/KhronosGroup/Vulkan-Docs/issues/1678
    //
    // However, once the current swapchain has presented more images than it has, at least one of
    // them was presented and then acquired again. That image has replaced the ones of the retired
    // swapchains on the screen. The last submission waited on its semaphore, so a fence submitted
    // now signals after this happened, and after all the rendering to the retired swapchains.
    bool const canRelease = mPresentCount > mSwapChainBundle.colors.size();

    // An error doesn't mean that the work is done, so keep everything until the next time in that
    // case. destroy() takes care of it if the device is lost.
    auto isSignaled = [this](VkFence fence) {
        return fence != VK_NULL_HANDLE && vkGetFenceStatus(mDevice, fence) == VK_SUCCESS;
    };

    for (size_t i = 0; i < mRetiredSwapchains.size();) {
        RetiredSwapchain& retired = mRetiredSwapchains[i];
        if (isSignaled(retired.fence) &&
                (mProtectedQueue == VK_NULL_HANDLE || isSignaled(retired.protectedFence))) {
            destroyRetiredSwapchain(retired);
            mRetiredSwapchains.erase(mRetiredSwapchains.begin() + i);
            continue;
        }
        if (canRelease && retired.fence == VK_NULL_HANDLE) {
            retired.fence = submitFence(mQueue);
        }
        if (canRelease && mProtectedQueue != VK_NULL_HANDLE &&
                retired.protectedFence == VK_NULL_HANDLE) {
            retired.protectedFence = submitFence(mProtectedQueue);
        }
        i++;
    }
}

VkFence VulkanPlatformSurfaceSwapChain::submitFence(VkQueue queue) const {
    VkFenceCreateInfo const createInfo = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
    };
    VkFence fence = VK_NULL_HANDLE;
    if (vkCreateFence(mDevice, &createInfo, VKALLOC, &fence) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    if (vkQueueSubmit(queue, 0, nullptr, fence) != VK_SUCCESS) {
        vkDestroyFence(mDevice, fence, VKALLOC);
        return VK_NULL_HANDLE;
    }
    return fence;
}

bool VulkanPlatformSurfaceSwapChain::waitForQueues() const {
    VkResult const result = vkQueueWaitIdle(mQueue);
    VkResult const protectedResult =
            mProtectedQueue != VK_NULL_HANDLE ? vkQueueWaitIdle(mProtectedQueue) : VK_SUCCESS;
    return result == VK_SUCCESS && protectedResult == VK_SUCCESS;
}

void VulkanPlatformSurfaceSwapChain::destroyRetiredSwapchain(RetiredSwapchain const& retired) {
    destroyImage(retired.depth);
    vkDestroySemaphore(mDevice, retired.imageReady, VKALLOC);
    vkDestroyFence(mDevice, retired.fence, VKALLOC);
    vkDestroyFence(mDevice, retired.protectedFence, VKALLOC);
    vkDestroySwapchainKHR(mDevice, retired.swapchain, VKALLOC);
}

void VulkanPlatformSurfaceSwapChain::destroy() {
    // See gcRetiredSwapchains(). Presents might still be pending, and waiting for the queues to be
    // idle is the best that we can do here.
    waitForQueues();

    for (RetiredSwapchain const& retired: mRetiredSwapchains) {
        destroyRetiredSwapchain(retired);
    }
    mRetiredSwapchains.clear();

    VulkanPlatformSwapChainBase::destroy();

    for (VkSemaphore& semaphore: mImageReady) {
        vkDestroySemaphore(mDevice, semaphore, VKALLOC);
        semaphore = VK_NULL_HANDLE;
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
    mSwapChainBundle.extent = extent;
    mSwapChainBundle.colorFormat = (flags & backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE) != 0
                                           ? VK_FORMAT_R8G8B8A8_SRGB
                                           : VK_FORMAT_R8G8B8A8_UNORM;

    auto& images = mSwapChainBundle.colors;
    images.reserve(HEADLESS_SWAPCHAIN_SIZE);
    images.resize(HEADLESS_SWAPCHAIN_SIZE);
    for (size_t i = 0; i < HEADLESS_SWAPCHAIN_SIZE; ++i) {
        images[i] = createImage(extent, mSwapChainBundle.colorFormat, false);
    }

    bool const hasStencil = (flags & backend::SWAP_CHAIN_HAS_STENCIL_BUFFER) != 0;
    mSwapChainBundle.depthFormat =
            selectDepthFormat(mContext.getAttachmentDepthStencilFormats(), hasStencil);
    mSwapChainBundle.depth = createImage(extent, mSwapChainBundle.depthFormat, false);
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
        destroyImage(image);
    }
    mSwapChainBundle.colors.clear();

    // Still need to call through to free the depth image.  But must do it after releasing the color
    // images.
    VulkanPlatformSwapChainBase::destroy();
}

}// namespace filament::backend
