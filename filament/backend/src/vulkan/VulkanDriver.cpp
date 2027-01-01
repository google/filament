/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "VulkanDriver.h"

#include "CommandStreamDispatcher.h"
#include "SystraceProfile.h"
#include "VulkanAsyncHandles.h"
#include "VulkanBufferCache.h"
#include "VulkanBufferProxy.h"
#include "VulkanCommands.h"
#include "VulkanConstants.h"
#include "VulkanDriverFactory.h"
#include "VulkanHandles.h"
#include "VulkanMemory.h"
#include "VulkanSamplerCache.h"
#include "VulkanTexture.h"

#include "vulkan/memory/ResourceManager.h"
#include "vulkan/memory/ResourcePointer.h"
#include "vulkan/utils/Conversion.h"
#include "vulkan/utils/Definitions.h"
#include "vulkan/utils/Image.h"

#include <backend/DriverEnums.h>
#include <backend/platforms/VulkanPlatform.h>

#include <private/utils/FeatureFlagManager.h>

#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/ImmutableCString.h>
#include <utils/Panic.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#ifndef NDEBUG
#include <set>  // For VulkanDriver::debugCommandBegin
#endif

using namespace bluevk;

#if defined(__clang__)
// Vulkan functions often immediately dereference pointers, so it's fine to pass in a pointer
// to a stack-allocated variable.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-stack-address"
#pragma clang diagnostic ignored "-Wunused-parameter"
#endif

namespace filament::backend {

namespace {

// The image behind a CPU staged YUV texture is padded to even dimensions, so its extent comes from
// the staging layout and not from the external image metadata.
fvkutils::Yuv420StagingLayout getYUVStagingLayout(VulkanPlatform::ImageData::Bundle const& bundle,
        uint32_t maxImageDimension2D) {
    auto const layout = fvkutils::computeYuv420StagingLayout(bundle.stagingWidth,
            bundle.stagingHeight, maxImageDimension2D);
    FILAMENT_CHECK_POSTCONDITION(layout.valid())
            << "Invalid YUV staging layout for external image (stagingWidth="
            << bundle.stagingWidth << ", stagingHeight=" << bundle.stagingHeight << ")";
    return layout;
}

void destroyExternalImageData(VkDevice device, VulkanPlatform::ImageData const& data) noexcept {
    auto destroyBundle = [device](VulkanPlatform::ImageData::Bundle const& bundle) noexcept {
        if (bundle.image != VK_NULL_HANDLE) {
            vkDestroyImage(device, bundle.image, VKALLOC);
        }
        if (bundle.memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, bundle.memory, VKALLOC);
        }
        if (bundle.stagingBuffer != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, bundle.stagingBuffer, VKALLOC);
        }
        if (bundle.stagingMemory != VK_NULL_HANDLE) {
            vkFreeMemory(device, bundle.stagingMemory, VKALLOC);
        }
    };
    destroyBundle(data.internal);
    destroyBundle(data.external);
}

struct ResolvedExternalImage {
    VkFormat vkformat = VK_FORMAT_UNDEFINED;
    VkImage vkimage = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
};

bool resolveExternalImageBinding(VkDevice device,
        VulkanExternalImageManager& externalImageManager,
        VulkanPlatform::ExternalImageMetadata const& metadata,
        VulkanPlatform::ImageData const& imgData,
        ResolvedExternalImage& out) noexcept {
    if (!imgData.internal.valid() && !imgData.external.valid()) {
        destroyExternalImageData(device, imgData);
        return false;
    }

    VulkanPlatform::ExternalImageMetadata conversionMetadata = metadata;
    out.vkformat = metadata.format;
    if (imgData.internal.valid()) {
        conversionMetadata.externalFormat = 0;
        out.vkimage = imgData.internal.image;
        out.memory = imgData.internal.memory;
    } else { // imgData.external.valid()
        out.vkformat = VK_FORMAT_UNDEFINED;
        out.vkimage = imgData.external.image;
        out.memory = imgData.external.memory;
    }

    bool const requiresYcbcrConversion = conversionMetadata.externalFormat != 0 ||
            fvkutils::isVKYcbcrConversionFormat(out.vkformat);
    out.conversion = externalImageManager.getVkSamplerYcbcrConversion(conversionMetadata);
    if (requiresYcbcrConversion && out.conversion == VK_NULL_HANDLE) {
        destroyExternalImageData(device, imgData);
        return false;
    }
    return true;
}

bool updateYUVStagingTexture(VulkanPlatform* platform, VulkanCommandBuffer& commands,
        resource_ptr<VulkanTexture> texture) {
    if (!texture || !texture->isYUVStaging()) {
        return false;
    }
    Platform::ExternalImageHandle externalHandle = texture->getYUVStagingHandle();
    VkBuffer const stagingBuffer = texture->getYUVStagingBuffer();
    VkDeviceMemory const stagingMemory = texture->getYUVStagingMemory();
    VkDeviceSize const stagingSize = texture->getYUVStagingBufferSize();
    if (!externalHandle || stagingBuffer == VK_NULL_HANDLE || stagingMemory == VK_NULL_HANDLE) {
        return false;
    }

    uint32_t const logicalW = texture->getYUVStagingLogicalWidth()
            ? texture->getYUVStagingLogicalWidth()
            : texture->width;
    uint32_t const logicalH = texture->getYUVStagingLogicalHeight()
            ? texture->getYUVStagingLogicalHeight()
            : texture->height;
    uint32_t const maxExtent = std::max(texture->width, texture->height);
    auto const layout = fvkutils::computeYuv420StagingLayout(logicalW, logicalH, maxExtent);
    if (!layout.valid() || layout.imageWidth != texture->width ||
            layout.imageHeight != texture->height || stagingSize < layout.totalBufferSize) {
        FVK_LOGE << "Invalid YUV staging texture layout (logical=" << logicalW << "x" << logicalH
                 << ", image=" << texture->width << "x" << texture->height
                 << ", stagingSize=" << stagingSize
                 << ", required=" << layout.totalBufferSize << ")";
        return false;
    }

    VkDevice const device = platform->getDevice();

    // CPU mapped data
    void* mappedData = nullptr;
    VkResult const result =
            vkMapMemory(device, stagingMemory, 0, layout.totalBufferSize, 0, &mappedData);
    if (result != VK_SUCCESS || !mappedData) {
        FVK_LOGE << "vkMapMemory failed YUV staging with error=" << static_cast<int32_t>(result);
        return false;
    }

    // Rely on platform code for the copy from the internal handle.
    // We use NV12 encoding into the VkBuffer using the validated even-aligned staging layout.
    bool const copied = platform->copyExternalImageToMemoryYUV(externalHandle, mappedData,
            static_cast<size_t>(layout.totalBufferSize), logicalW, logicalH);
    if (copied) {
        // Just making sure it has no memory coherency issues
        VkMappedMemoryRange const flushRange = {
            .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
            .pNext = nullptr,
            .memory = stagingMemory,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        };
        vkFlushMappedMemoryRanges(device, 1, &flushRange);
    }
    vkUnmapMemory(device, stagingMemory);

    if (!copied) {
        return false;
    }

    // Set the barrier to transfer destination
    texture->transitionLayout(&commands, texture->getPrimaryViewRange(), VulkanLayout::TRANSFER_DST);
    VkCommandBuffer const cmdbuf = commands.buffer();

    VkBufferImageCopy regions[2] = {};

    // Offset zero is luma
    regions[0].bufferOffset = 0;
    regions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, 0, 1};
    regions[0].imageExtent = {layout.imageWidth, layout.imageHeight, 1};

    // We know the chroma packing (see comments near copyExternalImageToMemoryYUV)
    regions[1].bufferOffset = layout.uvPlaneOffset;
    regions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, 0, 1};
    regions[1].imageExtent = {layout.chromaWidth, layout.chromaHeight, 1};

    commands.acquire(texture);

    // Split copies because of some issue copying both planes at once.
    // @TODO: When this CL gets submitted to github, we need to revisit this
    vkCmdCopyBufferToImage(cmdbuf, stagingBuffer, texture->getVkImage(),
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &regions[0]);
    vkCmdCopyBufferToImage(cmdbuf, stagingBuffer, texture->getVkImage(),
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &regions[1]);

    texture->transitionLayout(&commands, texture->getPrimaryViewRange(), VulkanLayout::FRAG_READ);
    return true;
}

VmaAllocator createAllocator(VkInstance instance, VkPhysicalDevice physicalDevice,
        VkDevice device) {
    VmaAllocator allocator;
    VmaVulkanFunctions const funcs {
#if VMA_DYNAMIC_VULKAN_FUNCTIONS
        .vkGetInstanceProcAddr = vkGetInstanceProcAddr,
        .vkGetDeviceProcAddr = vkGetDeviceProcAddr,
#else
        .vkGetPhysicalDeviceProperties = vkGetPhysicalDeviceProperties,
        .vkGetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties,
        .vkAllocateMemory = vkAllocateMemory,
        .vkFreeMemory = vkFreeMemory,
        .vkMapMemory = vkMapMemory,
        .vkUnmapMemory = vkUnmapMemory,
        .vkFlushMappedMemoryRanges = vkFlushMappedMemoryRanges,
        .vkInvalidateMappedMemoryRanges = vkInvalidateMappedMemoryRanges,
        .vkBindBufferMemory = vkBindBufferMemory,
        .vkBindImageMemory = vkBindImageMemory,
        .vkGetBufferMemoryRequirements = vkGetBufferMemoryRequirements,
        .vkGetImageMemoryRequirements = vkGetImageMemoryRequirements,
        .vkCreateBuffer = vkCreateBuffer,
        .vkDestroyBuffer = vkDestroyBuffer,
        .vkCreateImage = vkCreateImage,
        .vkDestroyImage = vkDestroyImage,
        .vkCmdCopyBuffer = vkCmdCopyBuffer,
        // With vulkanApiVersion 1.1, VMA reads the core 1.1 functions from these *KHR slots.
        .vkGetBufferMemoryRequirements2KHR = vkGetBufferMemoryRequirements2,
        .vkGetImageMemoryRequirements2KHR = vkGetImageMemoryRequirements2,
        .vkBindBufferMemory2KHR = vkBindBufferMemory2,
        .vkBindImageMemory2KHR = vkBindImageMemory2,
        .vkGetPhysicalDeviceMemoryProperties2KHR = vkGetPhysicalDeviceMemoryProperties2,
        .vkGetPhysicalDeviceProperties2KHR = vkGetPhysicalDeviceProperties2,
#endif
    };

    // Target Vulkan 1.1, Filament's minimum, so VMA honors the driver's dedicated allocation hints.
    // Disabled on ARM for now: Mali only flags transient attachments, which are already dedicated,
    // and on a Pixel 6 Pro the hints left 90-280 MB of unused VMA block space versus about 23 MB
    // without them.
    VkPhysicalDeviceProperties physicalDeviceProperties;
    vkGetPhysicalDeviceProperties(physicalDevice, &physicalDeviceProperties);
    bool const isARM = physicalDeviceProperties.vendorID == 0x13B5;
    uint32_t const vmaApiVersion = isARM ? VK_API_VERSION_1_0
                                         : VK_MAKE_API_VERSION(0, FVK_REQUIRED_VERSION_MAJOR,
                                                   FVK_REQUIRED_VERSION_MINOR, 0);

    VmaAllocatorCreateInfo const allocatorInfo{
        // Disable the internal VMA synchronization because the backend is singled threaded.
        // Improve CPU performance when using VMA functions. The backend will guarantee that all
        // access to VMA is done in a thread safe way.
        .flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT,
        .physicalDevice = physicalDevice,
        .device = device,
        .pVulkanFunctions = &funcs,
        .instance = instance,
        .vulkanApiVersion = vmaApiVersion,
    };
    vmaCreateAllocator(&allocatorInfo, &allocator);
    return allocator;
}

#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
VKAPI_ATTR VkBool32 VKAPI_CALL debugReportCallback(VkDebugReportFlagsEXT flags,
        VkDebugReportObjectTypeEXT objectType, uint64_t object, size_t location,
        int32_t messageCode, const char* pLayerPrefix, const char* pMessage, void* pUserData) {
    if (flags & VK_DEBUG_REPORT_ERROR_BIT_EXT) {
        FVK_LOGE << "VULKAN ERROR: (" << pLayerPrefix << ") " << pMessage;
    } else {
        // VulkanReadPixels still emits ALL_COMMANDS_BIT on its TRANSFER_SRC fallback barrier.
        if (strstr(pMessage, "ALL_COMMANDS_BIT")) {
            return VK_FALSE;
        }
        FVK_LOGW << "VULKAN WARNING: (" << pLayerPrefix << ") " << pMessage;
    }
    FVK_LOGE;
    return VK_FALSE;
}
#endif // FVK_ENABLED(FVK_DEBUG_VALIDATION)

static CallbackHandler::Callback syncCallbackWrapper = [](void* userData) {
    std::unique_ptr<VulkanSync::CallbackData> cbData(
            static_cast<VulkanSync::CallbackData*>(userData));
    // This assumes the sync has not yet been destroyed. If it has, this will be
    // undefined behavior.
    cbData->cb(cbData->sync, cbData->userData);
};

/**
 * Shorthand for converting a description for an external YCbCr format used for
 * pipeline cache prewarming to the params for the actual YCbCr conversion.
 */
inline VulkanYcbcrConversionCache::Params getYcbcrConversionParams(const VulkanPlatform::ExternalYcbcrFormat& format) {
    return VulkanYcbcrConversionCache::Params {
        .conversion = {
            .ycbcrModel = fvkutils::getYcbcrModelConversionFilament(format.ycbcrModelConversion),
            .r = fvkutils::getSwizzleFilament(VK_COMPONENT_SWIZZLE_R, 0),
            .g = fvkutils::getSwizzleFilament(VK_COMPONENT_SWIZZLE_G, 1),
            .b = fvkutils::getSwizzleFilament(VK_COMPONENT_SWIZZLE_B, 2),
            .a = fvkutils::getSwizzleFilament(VK_COMPONENT_SWIZZLE_A, 3),
            .ycbcrRange = fvkutils::getYcbcrRangeFilament(format.ycbcrRange),
            .xChromaOffset = fvkutils::getChromaLocationFilament(VK_CHROMA_LOCATION_MIDPOINT),
            .yChromaOffset = fvkutils::getChromaLocationFilament(VK_CHROMA_LOCATION_MIDPOINT),
            .chromaFilter = SamplerMagFilter::NEAREST,
        },
        .format = VK_FORMAT_UNDEFINED,
        .externalFormat = format.externalFormat,
    };
}

}// anonymous namespace

Dispatcher VulkanDriver::getDispatcher() const noexcept {
    return ConcreteDispatcher<VulkanDriver>::make();
}

VulkanDriver::VulkanDriver(VulkanPlatform* platform, VulkanContext& context,
        Platform::DriverConfig const& driverConfig)
        : DriverBase(driverConfig),
          mPlatform(platform),
          mResourceManager(driverConfig.handleArenaSize,
                  (driverConfig.featureFlagManager
                                  ? driverConfig.featureFlagManager->features.backend
                                            .disable_handle_use_after_free_check
                                  : false),
                  (driverConfig.featureFlagManager ? driverConfig.featureFlagManager->features
                                                             .backend.disable_heap_handle_tags
                                                   : false)),
          // Note that we always create the default rendertarget before createDefaultRenderTarget().
          // We swap the content later when createDefaultRenderTarget() is called.  This frees
          // createDefaultRenderTarget() from being ordered with makeCurrent().
          mDefaultRenderTarget(
                  fvkmemory::resource_ptr<VulkanRenderTarget>::construct(&mResourceManager)),
          mAllocator(createAllocator(mPlatform->getInstance(), mPlatform->getPhysicalDevice(),
                  mPlatform->getDevice())),
          mContext(context),
          mSemaphoreManager(mPlatform->getDevice(), &mResourceManager),
          mCommands(mPlatform->getDevice(), mPlatform->getGraphicsQueue(),
                  mPlatform->getGraphicsQueueFamilyIndex(), mPlatform->getProtectedGraphicsQueue(),
                  mPlatform->getProtectedGraphicsQueueFamilyIndex(), mContext, &mSemaphoreManager),
          mPipelineLayoutCache(mPlatform->getDevice()),
          mPipelineCache(*this, *mPlatform, mContext),
          mStagePool(mAllocator, &mResourceManager, &mCommands, mPlatform->getPhysicalDevice(),
                  &mContext.getPhysicalDeviceLimits()),
          mBufferCache(mContext, mResourceManager, mAllocator),
          mSmallImagePool(mAllocator, mContext),
          mFramebufferCache(mPlatform->getDevice(),
                  mPlatform->getCustomization().timeBeforeEvictionFbo),
          mYcbcrConversionCache(mPlatform->getDevice()),
          mSamplerCache(mPlatform->getDevice()),
          mBlitter(mPlatform->getPhysicalDevice(), &mCommands),
          mReadPixels(mPlatform->getDevice(), mContext, mPlatform->getGraphicsQueue(),
                  mPlatform->getGraphicsQueueFamilyIndex(),
                  [this](PixelBufferDescriptor&& pbd) { scheduleDestroy(std::move(pbd)); }),
          mDescriptorSetLayoutCache(mPlatform->getDevice(), &mResourceManager),
          mDescriptorSetCache(mPlatform->getDevice(), &mResourceManager,
                  mCommands.getAgeCounter()),
          mQueryManager(mContext, mPlatform->getDevice()),
          mExternalImageManager(&mSamplerCache, &mYcbcrConversionCache, &mDescriptorSetCache,
                  &mDescriptorSetLayoutCache),
          mStreamedImageManager(&mExternalImageManager),
          mIsSRGBSwapChainSupported(mPlatform->getCustomization().isSRGBSwapChainSupported),
          mIsMSAASwapChainSupported(false), // TODO: support MSAA swapchain
          mAcquireSwapChainInMakeCurrent(
                  driverConfig.featureFlagManager
                          ? driverConfig.featureFlagManager->features.backend.vulkan
                                    .enable_acquire_swapchain_in_make_current
                          : false),
          mStereoscopicType(driverConfig.stereoscopicType),
          mStereoscopicEyeCount(driverConfig.stereoscopicEyeCount),
          mAsynchronousMode(driverConfig.asynchronousMode) {

    if (mAsynchronousMode != AsynchronousMode::NONE) {
        mJobQueue = JobQueue::create();
        // In Phase 1, always use AmortizationWorker for Vulkan, until Phase 2 is implemented, even
        // when the requested mode is THREAD_PREFERRED. Vulkan's single-threaded backend and
        // explicit synchronization model make the ThreadWorker hard to implement without
        // significant infrastructure refactor (transfer queues, thread-safe VMA, etc), which will
        // be done in Phase 2.
        mJobWorker = AmortizationWorker::create(mJobQueue, driverConfig.asynchronousFrameBudget);
    }

    mContext.getDebugUtils().init(mPlatform->getInstance(), mPlatform->getDevice(),
            mContext.isDebugUtilsEnabled());

#if FVK_ENABLED(FVK_DEBUG_VALIDATION)
    UTILS_UNUSED const PFN_vkCreateDebugReportCallbackEXT createDebugReportCallback
            = vkCreateDebugReportCallbackEXT;
    if (!mContext.isDebugUtilsEnabled() && createDebugReportCallback) {
        VkDebugReportCallbackCreateInfoEXT const cbinfo = {
                .sType = VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT,
                .flags = VK_DEBUG_REPORT_WARNING_BIT_EXT | VK_DEBUG_REPORT_ERROR_BIT_EXT,
                .pfnCallback = debugReportCallback,
        };
        VkResult result = createDebugReportCallback(mPlatform->getInstance(), &cbinfo, VKALLOC,
                &mDebugCallback);
        FILAMENT_CHECK_POSTCONDITION(result == VK_SUCCESS)
                << "Unable to create Vulkan debug callback."
                << " error=" << static_cast<int32_t>(result);
    }
#endif
}

VulkanDriver::~VulkanDriver() noexcept = default;

UTILS_NOINLINE
Driver* VulkanDriver::create(VulkanPlatform* platform, VulkanContext& context,
         Platform::DriverConfig const& driverConfig) {
#if 0
    // this is useful for development, but too verbose even for debug builds
    // For reference on a 64-bits machine in Release mode:
    //    HwStream                      :  24       few
    //    VulkanFence                   :  32       few
    //    VulkanProgram                 :  32       moderate
    //    VulkanIndexBuffer             :  64       moderate
    //    VulkanBufferObject            :  64       many
    // -- less than or equal 64 bytes
    //    VulkanRenderPrimitive         :  72       many
    //    VulkanVertexBufferInfo        :  96       moderate
    //    VulkanSwapChain               : 104       few
    //    VulkanTimerQuery              : 160       few
    // -- less than or equal 160 bytes
    //    VulkanVertexBuffer            : 192       moderate
    //    VulkanTexture                 : 224       moderate
    //    VulkanRenderTarget            : 312       few
    // -- less than or equal to 312 bytes

    FVK_LOGD << "VulkanSwapChain: " << sizeof(VulkanSwapChain);
    FVK_LOGD << "VulkanBufferObject: " << sizeof(VulkanBufferObject);
    FVK_LOGD << "VulkanVertexBuffer: " << sizeof(VulkanVertexBuffer);
    FVK_LOGD << "VulkanVertexBufferInfo: " << sizeof(VulkanVertexBufferInfo);
    FVK_LOGD << "VulkanIndexBuffer: " << sizeof(VulkanIndexBuffer);
    FVK_LOGD << "VulkanRenderPrimitive: " << sizeof(VulkanRenderPrimitive);
    FVK_LOGD << "VulkanTexture: " << sizeof(VulkanTexture);
    FVK_LOGD << "VulkanTimerQuery: " << sizeof(VulkanTimerQuery);
    FVK_LOGD << "HwStream: " << sizeof(HwStream);
    FVK_LOGD << "VulkanRenderTarget: " << sizeof(VulkanRenderTarget);
    FVK_LOGD << "VulkanFence: " << sizeof(VulkanFence);
    FVK_LOGD << "VulkanProgram: " << sizeof(VulkanProgram);
#endif

    assert_invariant(platform);
    size_t defaultSize = FVK_HANDLE_ARENA_SIZE_IN_MB * 1024U * 1024U;
    Platform::DriverConfig validConfig {driverConfig};
    validConfig.handleArenaSize = std::max(driverConfig.handleArenaSize, defaultSize);
    return new VulkanDriver(platform, context, validConfig);
}

ShaderModel VulkanDriver::getShaderModel() const noexcept {
#if defined(__ANDROID__) || defined(FILAMENT_IOS)
    return ShaderModel::MOBILE;
#else
    return ShaderModel::DESKTOP;
#endif
}

utils::FixedCapacityVector<ShaderLanguage> VulkanDriver::getShaderLanguages(
        ShaderLanguage /*prefferedLanguage*/) const noexcept {
    return { ShaderLanguage::SPIRV };
}

void VulkanDriver::terminate() {
    // Flush all pending asynchronous tasks. Some tasks may end up posting follow-up operations to
    // the `ServiceThread` (e.g., via CountdownCallbackHandler or any user-provided handlers), which
    // is stopped at the end of this method. Tasks posted to the main thread (due to no user
    // handler) during this process are handled later by `Driver::purge` within `FEngine::shutdown`.
    if (getJobWorker()) {
        getJobWorker()->terminate();
    }

    // Flush and wait here to make sure all queued commands are executed and resources that are tied
    // to those commands are no longer referenced.
    finish(0);

    mCurrentSwapChain = {};
    mDefaultRenderTarget = {};
    mFallbackExternalTexture = {};
    for (auto& tex : mPendingSampledTransitions) {
        tex->setPendingSampledTransition(false);
    }
    mPendingSampledTransitions.clear();
    mPipelineState = {};

    mQueryManager.terminate();

    mBlitter.terminate();
    mReadPixels.terminate();

    // Allow the stage pool to clean up.
    mStagePool.gc();

    mCommands.terminate();

    // Must come before mResourceManager: this holds resource_ptrs to textures and descriptor sets.
    mStreamedImageManager.terminate();

    // Must come before samplerCache, ycbcrConversionCache, descriptorSetCache,
    // descriptorSetLayoutCache
    mExternalImageManager.terminate();

    mPipelineCache.terminate();
    mFramebufferCache.terminate();
    mSamplerCache.terminate();
    mDescriptorSetLayoutCache.terminate();
    mDescriptorSetCache.terminate();
    mPipelineLayoutCache.terminate();

    // Before terminating ResourceManager, we must make sure all of the resource_ptrs have been unset.
    mResourceManager.terminate();

    // Must come after `mResourceManager`.
    // Before terminating the memory pool, we must make sure all the VulkanBufferMemory are yielded
    // back to the pool.
    mBufferCache.terminate();

    // Before terminating stagePool, we need all resources to have been
    // reclaimed, as they perform cleanup within the stage pool.
    mStagePool.terminate();

    // By this point, all of the VkSemaphores should have been returned to the pool.
    mSemaphoreManager.terminate();

#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
    mResourceManager.print();
#endif

    // All textures must have been destroyed by now so that their allocations have been returned to
    // the pool. The pool must be destroyed before the allocator.
    mSmallImagePool.terminate();

    vmaDestroyAllocator(mAllocator);

    if (mDebugCallback) {
        vkDestroyDebugReportCallbackEXT(mPlatform->getInstance(), mDebugCallback, VKALLOC);
    }

    mContext.getDebugUtils().terminate();

    mPlatform->terminate();

    if constexpr (UTILS_HAS_THREADING) {
        // Stop last so the callbacks scheduled above, by finish(0)'s readPixels drain and by
        // mPipelineCache.terminate(), are still dispatched on the ServiceThread.
        stopServiceThread();
    }
}

void VulkanDriver::tick(int) {
    mCommands.updateFences();

    // Destroy the resources of the readbacks that completed on the readPixels thread.
    mReadPixels.gc();
}

// Garbage collection should not occur too frequently, only about once per frame. Internally, the
// eviction time of various resources is often measured in terms of an approximate frame number
// rather than the wall clock, because we must wait 3 frames after a DriverAPI-level resource has
// been destroyed for safe destruction, due to outstanding command buffers and triple buffering.
void VulkanDriver::collectGarbage() {
    FVK_SYSTRACE_SCOPE();

    // Command buffers need to be submitted and completed before other resources can be gc'd.
    mCommands.gc();
    mDescriptorSetCache.gc();
    mStagePool.gc();
    mBufferCache.gc();
    mFramebufferCache.gc();
    mPipelineCache.gc();

    mResourceManager.gc();
    if (pruneDeadPendingSampledTransitions()) {
        mResourceManager.drain();
    }

#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
    mResourceManager.print();
#endif
}
void VulkanDriver::beginFrame(int64_t monotonic_clock_ns,
        int64_t refreshIntervalNs, uint32_t frameId) {
    FVK_PROFILE_MARKER(PROFILE_NAME_BEGINFRAME);

    // if frameId is 0, it means we're not associated to a particular frame, which is the case
    // for standalone views. And in this case we skip the frame info timing collection.
    if (frameId && mCurrentSwapChain) { // This should be guaranteed
        mPlatform->setPresentFrameId(mCurrentSwapChain->swapChain, frameId);
    }

    // Check if any command have finished and reset all its used resources. The resources
    // won't be destroyed but their reference count will be decreased if the command is already
    // completed.
    //
    // This will let us check if any VulkanBuffer is currently in flight or not.
    mCommands.gc();
}

void VulkanDriver::setFrameScheduledCallback(Handle<HwSwapChain> sch, CallbackHandler* handler,
        FrameScheduledCallback&& callback, uint64_t flags) {
    auto swapChain = resource_ptr<VulkanSwapChain>::cast(&mResourceManager, sch);
    swapChain->setFrameScheduledCallback(handler, std::move(callback));
}

void VulkanDriver::setFrameCompletedCallback(Handle<HwSwapChain> sch,
        CallbackHandler* handler, utils::Invocable<void(void)>&& callback) {
}

bool VulkanDriver::isPresentationTimeSupported() {
    return mPlatform->isPresentationTimeSupported();
}

void VulkanDriver::setPresentationTime(int64_t monotonic_clock_ns) {
    mPlatform->setPresentationTime(monotonic_clock_ns);
}

void VulkanDriver::endFrame(uint32_t frameId) {
    FVK_PROFILE_MARKER(PROFILE_NAME_ENDFRAME);
    endCommandRecording();
    collectGarbage();

    // Queued async jobs run after the frame's own work.
    if (getJobWorker()) {
        getJobWorker()->processFrame();
    }
}

void VulkanDriver::skipFrame(SkipFrameFlags const flags) {
    assert_invariant(!(any(flags & SkipFrameFlags::KEEP_CACHES) &&
                       any(flags & SkipFrameFlags::EVICT_CACHES)));

    // Run amortized async jobs before flushing and reclaiming so any commands or staging
    // allocations they record are submitted below and any async dec() jobs are reclaimed.
    if (none(flags & SkipFrameFlags::DEFER_ASYNC_WORK) && getJobWorker()) {
        getJobWorker()->processFrame();
    }

    // Submit any pending transfer or transition commands recorded outside a frame.
    endCommandRecording();

    // Fence polling, readback cleanup, command buffer recycling, and resetting the transient
    // descriptor-set stash do not evict reusable caches or advance frame-aging counters. Run them
    // unconditionally so completed GPU work and explicitly destroyed handles can be reclaimed
    // regardless of flags, and before mResourceManager.gc()/drain() below.
    mCommands.updateFences();
    mReadPixels.gc();
    mCommands.gc();
    mDescriptorSetCache.gc();

    if (any(flags & SkipFrameFlags::KEEP_CACHES)) {
        mResourceManager.gc();
        if (pruneDeadPendingSampledTransitions()) {
            mResourceManager.drain();
        }
        mStagePool.reclaimCompleted();
    } else if (any(flags & SkipFrameFlags::EVICT_CACHES)) {
        // Evict framebuffers first, then drain ResourceManager so retired staging segments,
        // stage images, pooled buffers, and framebuffer -> render target -> texture chains are
        // all freed before pool eviction runs.
        mFramebufferCache.evictAll();
        mResourceManager.drain();
        if (pruneDeadPendingSampledTransitions()) {
            mResourceManager.drain();
        }
        mStagePool.evictAll();
        mBufferCache.evictAll();
    } else {
        // Free what the retired command buffers released so the stage pool sees completed
        // segments as empty, then age out ref-counted transient caches.
        mResourceManager.gc();
        if (pruneDeadPendingSampledTransitions()) {
            mResourceManager.drain();
        }
        mStagePool.gc();
        mBufferCache.gc();
        mFramebufferCache.gcFramebuffers();
        mResourceManager.gc();
    }

    // Do not advance mPipelineCache (or render passes in mFramebufferCache, which mPipelineCache
    // keys on by raw VkRenderPass handle) during skipFrame(): unlike ref-counted resources
    // retained by VulkanCommandBuffer, VkPipeline objects rely on FVK_MAX_PIPELINE_AGE command
    // buffer submissions to know they are no longer in flight, so unthrottled skips without GPU
    // progress would destroy pipelines still referenced by in-flight command buffers.
    // TODO: Make VkPipeline ref-counted (like VulkanFramebuffer and VulkanRenderPass) and
    // acquired by VulkanCommandBuffer so pipeline eviction can be gated on command buffer
    // completion.

#if FVK_ENABLED(FVK_DEBUG_RESOURCE_LEAK)
    mResourceManager.print();
#endif
}

void VulkanDriver::updateDescriptorSetBuffer(
        backend::DescriptorSetHandle dsh,
        backend::descriptor_binding_t binding,
        backend::BufferObjectHandle boh,
        uint32_t offset,
        uint32_t size) {
    FVK_SYSTRACE_SCOPE();
    // Validate at entry: `binding` comes from the material file and may be out of range.
    if (UTILS_VERY_UNLIKELY(binding >= VulkanDescriptorSetLayout::MAX_BINDINGS)) {
        return;
    }

    auto set = resource_ptr<VulkanDescriptorSet>::cast(&mResourceManager, dsh);
    auto buffer = resource_ptr<VulkanBufferObject>::cast(&mResourceManager, boh);
    mDescriptorSetCache.updateBuffer(set, binding, buffer, offset, size);
}

void VulkanDriver::updateDescriptorSetTexture(
        backend::DescriptorSetHandle dsh,
        backend::descriptor_binding_t binding,
        backend::TextureHandle th,
        SamplerParams params) {
    FVK_SYSTRACE_SCOPE();
    // See updateDescriptorSetBuffer(). Checking here also covers the external image and streamed
    // image managers below, which store `binding` and apply the update later on, outside of the
    // descriptor set cache.
    if (UTILS_VERY_UNLIKELY(binding >= VulkanDescriptorSetLayout::MAX_BINDINGS)) {
        return;
    }

    auto set = resource_ptr<VulkanDescriptorSet>::cast(&mResourceManager, dsh);
    auto texture = resource_ptr<VulkanTexture>::cast(&mResourceManager, th);

    if (UTILS_UNLIKELY(texture->isExternallySampled())) {
        mExternalImageManager.bindExternallySampledTexture(set, binding, texture, params);
        mAppState.hasBoundExternalImages = true;
        set->isAnExternalSamplerBound = true;
        set->isLayoutDirty = true;

        // For YUV staging we need to perform a copy each time the descriptor set is updated
        // not that this is brittle and should the video patch change,  this will break.
        if (texture->isYUVStaging() &&
                !updateYUVStagingTexture(mPlatform, mCommands.get(), texture)) {
            FVK_LOGE << "Failed to update YUV staging texture; it keeps its previous contents.";
        }

    } else if (bool(texture->getStream())) {
        mStreamedImageManager.bindStreamedTexture(set, binding, texture, params);
        // TODO: Fix the stream flow!! In this case the binded image doesnt have to be one
        // with an external sampler.
        mAppState.hasBoundExternalImages = true;
    } else {
        if (texture->isSampleable() && !texture->isPrimaryViewInitialized()) {
            if (texture->hasUndefinedSubresources(texture->getPrimaryViewRange())) {
                FILAMENT_CHECK_PRECONDITION(!mCurrentRenderPass.commandBuffer)
                        << "Cannot bind an uninitialized texture to a descriptor set inside an "
                           "active render pass.";
                if (!texture->isPendingSampledTransition()) {
                    texture->setPendingSampledTransition(true);
                    mPendingSampledTransitions.push_back(texture);
                }
            } else {
                texture->setPrimaryViewInitialized(true);
            }
        }
        VulkanSamplerCache::Params cacheParams = {
            .sampler = params,
        };
        VkSampler const vksampler = mSamplerCache.getSampler(cacheParams);
        mDescriptorSetCache.updateSampler(set, binding, texture, vksampler);
    }
}

void VulkanDriver::copyToMemoryMappedBuffer(MemoryMappedBufferHandle mmbh, size_t offset,
        BufferDescriptor&& data) {
    FVK_SYSTRACE_SCOPE();
    auto mmb = resource_ptr<VulkanMemoryMappedBuffer>::cast(&mResourceManager, mmbh);

    assert_invariant(any(mmb->access & MapBufferAccessFlags::WRITE_BIT));
    assert_invariant(offset + data.size <= mmb->size);

    // On UMA systems, this is a memcpy into the memory-mapped buffer, otherwise use a staging buffer.
    updateBufferObject(mmb->boh, std::move(data), mmb->offset + offset);
}

void VulkanDriver::flush(int) {
    FVK_SYSTRACE_SCOPE();
    endCommandRecording();
}

void VulkanDriver::finish(int dummy) {
    FVK_SYSTRACE_SCOPE();

    if (getJobWorker()) {
        getJobWorker()->drain();
    }

    endCommandRecording();

    // It's not enough to wait on the fences of the buffers submitted.  Present calls are
    // submitted to this same queue, so the more correct option is to call vkQueueWaitIdle.
    vkQueueWaitIdle(mPlatform->getGraphicsQueue());
    if (auto protectedQueue = mPlatform->getProtectedGraphicsQueue();
            UTILS_UNLIKELY(protectedQueue != VK_NULL_HANDLE)) {
        vkQueueWaitIdle(protectedQueue);
    }

    // This wait() is still necessary to update the fence status.
    mCommands.wait();

    // Every command buffer has completed, so reclaim them now. This releases their ages, which
    // lets the buffer updates that follow finish() take the staging buffer bypass.
    mCommands.gc();

    mReadPixels.runUntilComplete();
}

void VulkanDriver::createRenderPrimitiveR(Handle<HwRenderPrimitive> rph,
        Handle<HwVertexBuffer> vbh, Handle<HwIndexBuffer> ibh,
        PrimitiveType pt, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    auto vb = resource_ptr<VulkanVertexBuffer>::cast(&mResourceManager, vbh);
    // A null `ibh` is permitted for attribute-less / non-indexed primitives. In that case the
    // primitive holds an empty resource_ptr for its index buffer and the draw site uses
    // vkCmdDraw rather than vkCmdDrawIndexed.
    resource_ptr<VulkanIndexBuffer> ib;
    if (ibh) {
        ib = resource_ptr<VulkanIndexBuffer>::cast(&mResourceManager, ibh);
    }
    auto ptr = resource_ptr<VulkanRenderPrimitive>::make(&mResourceManager, rph, pt, vb, ib);
    ptr.inc();
    mResourceManager.associateHandle(rph.getId(), std::move(tag));
}

void VulkanDriver::destroyRenderPrimitive(Handle<HwRenderPrimitive> rph) {
    if (!rph) {
        return;
    }
    FVK_SYSTRACE_SCOPE();
    auto ptr = resource_ptr<VulkanRenderPrimitive>::cast(&mResourceManager, rph);
    ptr.dec();
}

void VulkanDriver::createVertexBufferInfoR(Handle<HwVertexBufferInfo> vbih, uint8_t bufferCount,
        uint8_t attributeCount, AttributeArray attributes, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    auto vbi = resource_ptr<VulkanVertexBufferInfo>::make(&mResourceManager, vbih, bufferCount,
            attributeCount, attributes);
    vbi.inc();
    mResourceManager.associateHandle(vbih.getId(), std::move(tag));
}

void VulkanDriver::destroyVertexBufferInfo(Handle<HwVertexBufferInfo> vbih) {
    if (!vbih) {
        return;
    }
    FVK_SYSTRACE_SCOPE();
    auto vbi = resource_ptr<VulkanVertexBufferInfo>::cast(&mResourceManager, vbih);
    vbi.dec();
}

void VulkanDriver::createVertexBufferCommon(Handle<HwVertexBuffer> vbh, uint32_t vertexCount,
        Handle<HwVertexBufferInfo> vbih, bool asynchronous, utils::ImmutableCString&& tag) {
    auto vbi = resource_ptr<VulkanVertexBufferInfo>::cast(&mResourceManager, vbih);
    auto vb = resource_ptr<VulkanVertexBuffer>::make(&mResourceManager, vbh, mContext, mStagePool,
            vertexCount, vbi);
    vb->asynchronous = asynchronous;
    vb.inc();
    mResourceManager.associateHandle(vbh.getId(), std::move(tag));
}

void VulkanDriver::createVertexBufferR(Handle<HwVertexBuffer> vbh, uint32_t vertexCount,
        Handle<HwVertexBufferInfo> vbih, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    createVertexBufferCommon(vbh, vertexCount, vbih, /* asynchronous = */ false, std::move(tag));
}

void VulkanDriver::createVertexBufferAsyncR(Handle<HwVertexBuffer> vbh, uint32_t vertexCount,
        Handle<HwVertexBufferInfo> vbih, CallbackHandler* handler,
        AsyncCallback callback, void* user, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();

    // This doesn't allocate GPU memory yet, so call it synchronously on the backend thread.
    createVertexBufferCommon(vbh, vertexCount, vbih, /* asynchronous = */ true, std::move(tag));

    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void VulkanDriver::destroyVertexBuffer(Handle<HwVertexBuffer> vbh) {
    if (!vbh) {
        return;
    }
    FVK_SYSTRACE_SCOPE();
    auto vb = resource_ptr<VulkanVertexBuffer>::cast(&mResourceManager, vbh);
    if (vb->asynchronous && getJobQueue()) {
        // Route the `dec()` through the queue to preserve FIFO ordering with any pending async
        // update for this handle.
        getJobQueue()->push([vb = std::move(vb)]() mutable {
            vb.dec();
        });
    } else {
        vb.dec();
    }
}

void VulkanDriver::createIndexBufferCommon(Handle<HwIndexBuffer> ibh, ElementType elementType,
        uint32_t indexCount, bool asynchronous, utils::ImmutableCString&& tag) {
    auto elementSize = (uint8_t) getElementTypeSize(elementType);
    auto ib = resource_ptr<VulkanIndexBuffer>::make(&mResourceManager, ibh, mContext, mAllocator,
            mStagePool, mBufferCache, elementSize, indexCount);
    ib->asynchronous = asynchronous;
    ib.inc();
    mResourceManager.associateHandle(ibh.getId(), std::move(tag));
}

void VulkanDriver::createIndexBufferR(Handle<HwIndexBuffer> ibh, ElementType elementType,
        uint32_t indexCount, BufferUsage usage, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    createIndexBufferCommon(ibh, elementType, indexCount, /* asynchronous = */ false,
            std::move(tag));
}

void VulkanDriver::createIndexBufferAsyncR(Handle<HwIndexBuffer> ibh, ElementType elementType,
        uint32_t indexCount, BufferUsage usage, CallbackHandler* handler,
        AsyncCallback callback, void* user, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();

    // Create the resource synchronously on the backend thread because:
    //  1. VMA (also a part of ResourceManager) is not thread-safe
    //  2. and the resource allocated via VMA must be almost immediately ready for use.
    // Only the callback is deferred through the JobQueue to preserve FIFO ordering.
    createIndexBufferCommon(ibh, elementType, indexCount, /* asynchronous = */ true,
            std::move(tag));

    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void VulkanDriver::destroyIndexBuffer(Handle<HwIndexBuffer> ibh) {
    if (!ibh) {
        return;
    }
    FVK_SYSTRACE_SCOPE();
    auto ib = resource_ptr<VulkanIndexBuffer>::cast(&mResourceManager, ibh);
    if (ib->asynchronous && getJobQueue()) {
        // Route the `dec()` through the queue to preserve FIFO ordering with any pending async
        // update for this handle.
        getJobQueue()->push([ib = std::move(ib)]() mutable {
            ib.dec();
        });
    } else {
        ib.dec();
    }
}

void VulkanDriver::createBufferObjectCommon(Handle<HwBufferObject> boh, uint32_t byteCount,
        BufferObjectBinding bindingType, BufferUsage usage, bool asynchronous,
        utils::ImmutableCString&& tag) {
    auto bo = resource_ptr<VulkanBufferObject>::make(&mResourceManager, boh, mContext, mAllocator,
            mStagePool, mBufferCache, byteCount, bindingType, usage);
    bo->asynchronous = asynchronous;
    bo.inc();
    mResourceManager.associateHandle(boh.getId(), std::move(tag));
}

void VulkanDriver::createBufferObjectR(Handle<HwBufferObject> boh, uint32_t byteCount,
        BufferObjectBinding bindingType, BufferUsage usage, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    createBufferObjectCommon(boh, byteCount, bindingType, usage, /* asynchronous = */ false,
            std::move(tag));
}

void VulkanDriver::createBufferObjectAsyncR(Handle<HwBufferObject> boh, uint32_t byteCount,
        BufferObjectBinding bindingType, BufferUsage usage, CallbackHandler* handler,
        AsyncCallback callback, void* user, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();

    // Create the resource synchronously on the backend thread because:
    //  1. VMA (also a part of ResourceManager) is not thread-safe
    //  2. and the resource allocated via VMA must be almost immediately ready for use.
    // Only the callback is deferred through the JobQueue to preserve FIFO ordering.
    createBufferObjectCommon(boh, byteCount, bindingType, usage, /* asynchronous = */ true,
            std::move(tag));

    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void VulkanDriver::destroyBufferObject(Handle<HwBufferObject> boh) {
    if (!boh) {
        return;
    }
    FVK_SYSTRACE_SCOPE();
    auto bo = resource_ptr<VulkanBufferObject>::cast(&mResourceManager, boh);
    if (bo->asynchronous && getJobQueue()) {
        // Route the `dec()` through the queue to preserve FIFO ordering with any pending async
        // update for this handle.
        getJobQueue()->push([bo = std::move(bo)]() mutable {
            bo.dec();
        });
    } else {
        bo.dec();
    }
}

void VulkanDriver::createTextureCommon(Handle<HwTexture> th, SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
        TextureUsage usage, bool asynchronous, utils::ImmutableCString&& tag) {
    auto texture = resource_ptr<VulkanTexture>::make(&mResourceManager, th, mPlatform->getDevice(),
            mPlatform->getPhysicalDevice(), mContext, mAllocator, &mResourceManager, &mCommands,
            target, levels, format, samples, w, h, depth, usage, mStagePool, mSmallImagePool);

    // Leave newly created textures in UNDEFINED without opening a command buffer. Enqueue pure
    // SAMPLEABLE textures (no attachment usage) so untouched textures transition before the next
    // render pass even if bound to a descriptor set after beginRenderPass(); uploaded textures
    // clear UNDEFINED before beginRenderPass() and incur zero barriers. Attachment-capable
    // textures remain unqueued until bound for sampling so FrameGraph render targets do not
    // transition prematurely before being rendered into.
    constexpr TextureUsage ATTACHMENT_USAGES = TextureUsage::COLOR_ATTACHMENT |
            TextureUsage::DEPTH_ATTACHMENT | TextureUsage::STENCIL_ATTACHMENT;
    if (any(usage & TextureUsage::SAMPLEABLE) && none(usage & ATTACHMENT_USAGES) &&
            !texture->isTransientAttachment()) {
        texture->setPendingSampledTransition(true);
        mPendingSampledTransitions.push_back(texture);
    }

    texture->asynchronous = asynchronous;
    texture.inc();
    mResourceManager.associateHandle(th.getId(), std::move(tag));
}

void VulkanDriver::createTextureR(Handle<HwTexture> th, SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
        TextureUsage usage, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    createTextureCommon(th, target, levels, format, samples, w, h, depth, usage,
            /* asynchronous = */ false, std::move(tag));
}

void VulkanDriver::createTextureAsyncR(Handle<HwTexture> th, SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
        TextureUsage usage, CallbackHandler* handler, AsyncCallback callback,
        void* user, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();

    // Executed on the backend thread for now.
    // NOTE: We could improve this by using the JobQueue in Phase 2.
    createTextureCommon(th, target, levels, format, samples, w, h, depth, usage,
            /* asynchronous = */ true, std::move(tag));

    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void VulkanDriver::createTextureViewR(Handle<HwTexture> th, Handle<HwTexture> srch,
        uint8_t baseLevel, uint8_t levelCount, utils::ImmutableCString&& tag) {
    auto src = resource_ptr<VulkanTexture>::cast(&mResourceManager, srch);
    auto texture = resource_ptr<VulkanTexture>::make(&mResourceManager, th, mPlatform->getDevice(),
            mPlatform->getPhysicalDevice(), mContext, mAllocator, &mCommands, src, baseLevel,
            levelCount);
    texture.inc();
    mResourceManager.associateHandle(th.getId(), std::move(tag));
}

void VulkanDriver::createTextureViewSwizzleCommon(Handle<HwTexture> th, Handle<HwTexture> srch,
        backend::TextureSwizzle r, backend::TextureSwizzle g, backend::TextureSwizzle b,
        backend::TextureSwizzle a, utils::ImmutableCString&& tag) {
    TextureSwizzle const swizzleArray[] = { r, g, b, a };
    VkComponentMapping const swizzle = fvkutils::getSwizzleMap(swizzleArray);
    auto src = resource_ptr<VulkanTexture>::cast(&mResourceManager, srch);
    auto texture = resource_ptr<VulkanTexture>::make(&mResourceManager, th, mPlatform->getDevice(),
            mPlatform->getPhysicalDevice(), mContext, mAllocator, &mCommands, src, swizzle);
    // The `asynchronous` flag is inherited from the source in the VulkanTexture constructor.
    texture.inc();
    mResourceManager.associateHandle(th.getId(), std::move(tag));
}

void VulkanDriver::createTextureViewSwizzleR(Handle<HwTexture> th, Handle<HwTexture> srch,
        backend::TextureSwizzle r, backend::TextureSwizzle g, backend::TextureSwizzle b,
        backend::TextureSwizzle a, utils::ImmutableCString&& tag) {
    createTextureViewSwizzleCommon(th, srch, r, g, b, a, std::move(tag));
}

void VulkanDriver::createTextureViewSwizzleAsyncR(Handle<HwTexture> th, Handle<HwTexture> srch,
        backend::TextureSwizzle r, backend::TextureSwizzle g, backend::TextureSwizzle b,
        backend::TextureSwizzle a, CallbackHandler* handler,
        AsyncCallback const callback, void* user, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();

    // This doesn't allocate GPU memory yet, so call it synchronously on the backend thread.
    createTextureViewSwizzleCommon(th, srch, r, g, b, a, std::move(tag));

    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

resource_ptr<VulkanTexture> VulkanDriver::getOrCreateFallbackExternalTexture() {
    if (!mFallbackExternalTexture) {
        mFallbackExternalTexture = resource_ptr<VulkanTexture>::construct(&mResourceManager,
                mPlatform->getDevice(), mPlatform->getPhysicalDevice(), mContext, mAllocator,
                &mResourceManager, &mCommands, SamplerType::SAMPLER_2D, /*levels=*/1,
                TextureFormat::RGBA8, /*samples=*/1, /*w=*/1, /*h=*/1, /*depth=*/1,
                TextureUsage::SAMPLEABLE | TextureUsage::UPLOADABLE, mStagePool, mSmallImagePool);
        auto& commands = mCommands.get();
        VkImageSubresourceRange const range = mFallbackExternalTexture->getPrimaryViewRange();
        mFallbackExternalTexture->transitionLayout(&commands, range, VulkanLayout::TRANSFER_DST);
        VkClearColorValue const clearColor = {{ 0.0f, 0.0f, 0.0f, 1.0f }};
        vkCmdClearColorImage(commands.buffer(), mFallbackExternalTexture->getVkImage(),
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColor, 1, &range);
        mFallbackExternalTexture->transitionLayout(&commands, range, VulkanLayout::FRAG_READ);
        commands.acquire(mFallbackExternalTexture);
    }
    return mFallbackExternalTexture;
}

void VulkanDriver::createTextureExternalImage2R(Handle<HwTexture> th, backend::SamplerType target,
        backend::TextureFormat format, uint32_t width, uint32_t height, backend::TextureUsage usage,
        Platform::ExternalImageHandleRef externalImage, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    auto bindFallback = [&]() {
        auto fallback = getOrCreateFallbackExternalTexture();
        auto texture = resource_ptr<VulkanTexture>::make(&mResourceManager, th,
                mPlatform->getDevice(), mPlatform->getPhysicalDevice(), mContext, mAllocator,
                &mCommands, fallback, /*baseLevel=*/0, /*levelCount=*/1);
        texture.inc();
        mResourceManager.associateHandle(th.getId(), std::move(tag));
    };

    auto metadata = mPlatform->extractExternalImageMetadata(externalImage);
    if (!metadata.valid()) {
        FVK_LOGE << "Invalid external image metadata; binding fallback texture.";
        bindFallback();
        return;
    }

    auto imgData = mPlatform->createVkImageFromExternal(externalImage, width, height);
    ResolvedExternalImage resolved;
    if (!resolveExternalImageBinding(mPlatform->getDevice(), mExternalImageManager, metadata,
                imgData, resolved)) {
        FVK_LOGE << "Failed to bind external image; binding fallback texture.";
        bindFallback();
        return;
    }

    uint32_t textureWidth = metadata.width;
    uint32_t textureHeight = metadata.height;
    if (imgData.internal.stagingBuffer != VK_NULL_HANDLE) {
        auto const layout = getYUVStagingLayout(imgData.internal,
                mContext.getPhysicalDeviceLimits().maxImageDimension2D);
        textureWidth = layout.imageWidth;
        textureHeight = layout.imageHeight;
    }

    auto texture = resource_ptr<VulkanTexture>::make(&mResourceManager, th, mContext,
            mPlatform->getDevice(), mAllocator, &mResourceManager, &mCommands, resolved.vkimage,
            resolved.memory, resolved.vkformat, resolved.conversion,
            imgData.internal.stagingMemory, imgData.internal.stagingBuffer,
            externalImage, static_cast<uint8_t>(metadata.mipLevels), metadata.samples,
            textureWidth, textureHeight, metadata.layers, usage, mStagePool,
            imgData.internal.stagingBufferSize, imgData.internal.stagingWidth,
            imgData.internal.stagingHeight);
    auto& commands = mCommands.get();
    // Unlike uploaded textures or swapchains, we need to explicit transition this
    // texture into the read layout.
    texture->transitionLayout(&commands, texture->getPrimaryViewRange(), VulkanLayout::FRAG_READ);

    texture.inc();
    mResourceManager.associateHandle(th.getId(), std::move(tag));
}

void VulkanDriver::createTextureExternalImageR(Handle<HwTexture> th, backend::SamplerType target,
        backend::TextureFormat format, uint32_t width, uint32_t height, backend::TextureUsage usage,
        void* externalImage, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    assert_invariant(false && "Not supported in Vulkan backend");
    // not supported in this backend
}

void VulkanDriver::createTextureExternalImagePlaneR(Handle<HwTexture> th,
        backend::TextureFormat format, uint32_t width, uint32_t height, backend::TextureUsage usage,
        void* image, uint32_t plane, utils::ImmutableCString&& tag) {
    assert_invariant(false && "Not supported in Vulkan backend");
}

void VulkanDriver::importTextureCommon(Handle<HwTexture> th, intptr_t id,
        SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
        TextureUsage usage, utils::ImmutableCString&& tag) {
    // not supported in this backend
    assert_invariant(false && "Not supported in Vulkan backend");
    mResourceManager.associateHandle(th.getId(), std::move(tag));
}

void VulkanDriver::importTextureR(Handle<HwTexture> th, intptr_t id,
        SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
        TextureUsage usage, utils::ImmutableCString&& tag) {
    importTextureCommon(th, id, target, levels, format, samples, w, h, depth, usage,
            std::move(tag));
}

void VulkanDriver::importTextureAsyncR(Handle<HwTexture> th, intptr_t id,
        SamplerType target, uint8_t levels,
        TextureFormat format, uint8_t samples, uint32_t w, uint32_t h, uint32_t depth,
        TextureUsage usage, CallbackHandler* handler, AsyncCallback callback,
        void* user, utils::ImmutableCString&& tag) {
    importTextureCommon(th, id, target, levels, format, samples, w, h, depth, usage,
            std::move(tag));
    // Still fire the callback to avoid deadlocking the frontend's `CountdownCallbackHandler`. In
    // release builds where the assert is compiled out, an unfired callback would leave
    // mCreationStatus stuck at CREATING, causing deferred destruction to spin forever.
    scheduleAsyncCallback(handler, callback, user, AsyncCallStatus::COMPLETED);
}

void VulkanDriver::destroyTexture(Handle<HwTexture> th) {
    if (!th) {
        return;
    }
    auto texture = resource_ptr<VulkanTexture>::cast(&mResourceManager, th);

    if (texture->asynchronous && getJobQueue()) {
        // Route the `dec()` through the queue to preserve FIFO ordering with any pending async
        // update for this handle.
        getJobQueue()->push([texture = std::move(texture)]() mutable {
            texture.dec();
        });
    } else {
        texture.dec();
    }
}

void VulkanDriver::createProgramR(Handle<HwProgram> ph, Program&& program, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    auto vprogram = resource_ptr<VulkanProgram>::make(&mResourceManager, ph, mContext,
            mPlatform->getDevice(), program);
    vprogram.inc();
    mResourceManager.associateHandle(ph.getId(), std::move(tag));

    if (!mContext.shouldUsePipelineCachePrewarming()) {
        return;
    }

    // If async prewarming is enabled, let's find the proper layout and build the pipeline.
    std::array<resource_ptr<VulkanDescriptorSetLayout>, MAX_DESCRIPTOR_SET_COUNT> layouts {};
    VulkanDescriptorSetLayout::DescriptorSetLayoutArray vkLayouts {};
    bool hasExternalSamplers = false;
    for (const auto& layoutBinding : program.getDescriptorSetLayouts()) {
        DescriptorSetLayout layoutDescription = layoutBinding.layout;
        auto layoutHandle = mResourceManager.allocHandle<VulkanDescriptorSetLayout>();
        auto layout = mDescriptorSetLayoutCache.createLayout(layoutHandle, std::move(layoutDescription));
        layouts[layoutBinding.set] = layout;
        vkLayouts[layoutBinding.set] = layout->getVkLayout();
        if (layout->bitmask.externalSampler.count() > 0) {
            hasExternalSamplers = true;
        }
    }

    StereoscopicType stereoscopicType = mStereoscopicType;
    if (stereoscopicType == StereoscopicType::MULTIVIEW && !program.isMultiview()) {
        stereoscopicType = StereoscopicType::NONE;
    }

    // Base case - build the pipeline without any external samplers.
    mPipelineCache.asyncPrewarmCache(
        vprogram,
        mPipelineLayoutCache.getLayout(vkLayouts, vprogram),
        stereoscopicType,
        mStereoscopicEyeCount,
        program.getPriorityQueue());

    if (!hasExternalSamplers) {
        return;
    }

    // If we have external samplers, let's do this again with the external samplers
    // specified.
    for (const auto& format : mContext.getPipelineCachePrewarmExternalFormats()) {
        // The values that seem to matter in terms of cache hits here are the model conversion,
        // and model range. We need some value for externalFormat that is known to support that
        // pair of values, but we need not find every possible externalFormat. As we test on
        // more devices, this may change.
        VkSamplerYcbcrConversion vkConversion = mYcbcrConversionCache.getConversion(
            getYcbcrConversionParams(format));
        if (vkConversion == VK_NULL_HANDLE) {
            continue;
        }
        VkSampler externalSampler = mSamplerCache.getSampler({.sampler = {}, .conversion = vkConversion});

        // Update all layouts to use the external samplers.
        for (size_t i = 0; i < MAX_DESCRIPTOR_SET_COUNT; ++i) {
            if (!layouts[i]) {
                continue;
            }

            // For cache prewarming, we don't need every single possible combination of external sampler
            // formats. It seems to be enough, in practicce, to simply run through a list of the types of
            // samplers that *might* appear. As long as the real pipeline is close enough to something that
            // the driver has seen before, we are able to get a cache hit.
            utils::FixedCapacityVector<std::pair<uint64_t, VkSampler>> externalSamplers(
                    layouts[i]->bitmask.externalSampler.count(), { 0, externalSampler });
            vkLayouts[i] = mDescriptorSetLayoutCache.getVkLayout(
                layouts[i]->bitmask, externalSamplers);
        }

        mPipelineCache.asyncPrewarmCache(
            vprogram,
            mPipelineLayoutCache.getLayout(vkLayouts, vprogram),
            stereoscopicType,
            mStereoscopicEyeCount,
            program.getPriorityQueue());
    }
}

void VulkanDriver::destroyProgram(Handle<HwProgram> ph) {
    if (!ph) {
        return;
    }
    auto vprogram = resource_ptr<VulkanProgram>::cast(&mResourceManager, ph);
    vprogram->cancelParallelCompilation();
    vprogram.dec();
}

void VulkanDriver::createDefaultRenderTargetR(Handle<HwRenderTarget> rth, utils::ImmutableCString&& tag) {
    assert_invariant(mDefaultRenderTarget); // Default render target should already exist.

    auto renderTarget = resource_ptr<VulkanRenderTarget>::make(&mResourceManager, rth,
            std::move(*mDefaultRenderTarget.get()));

    mDefaultRenderTarget = renderTarget;
    mResourceManager.associateHandle(rth.getId(), std::move(tag));
}

void VulkanDriver::createRenderTargetR(Handle<HwRenderTarget> rth,
        TargetBufferFlags targets, uint32_t width, uint32_t height, uint8_t samples,
        uint8_t layerCount, MRT color, TargetBufferInfo depth, TargetBufferInfo stencil,
        utils::ImmutableCString&& tag) {

    FVK_SYSTRACE_SCOPE();

    UTILS_UNUSED_IN_RELEASE math::vec2<uint32_t> tmin = {std::numeric_limits<uint32_t>::max()};
    UTILS_UNUSED_IN_RELEASE math::vec2<uint32_t> tmax = {0};
    UTILS_UNUSED_IN_RELEASE size_t attachmentCount = 0;

    VulkanAttachment colorTargets[MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT] = {};
    for (int i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
        if (color[i].handle) {
            colorTargets[i] = {
                .texture = resource_ptr<VulkanTexture>::cast(&mResourceManager, color[i].handle),
                .level = color[i].level,
                .layerCount = layerCount,
                .layer = (uint8_t) color[i].layer,
            };
            UTILS_UNUSED_IN_RELEASE VkExtent2D extent = colorTargets[i].getExtent2D();
            tmin = { std::min(tmin.x, extent.width), std::min(tmin.y, extent.height) };
            tmax = { std::max(tmax.x, extent.width), std::max(tmax.y, extent.height) };
            attachmentCount++;
        }
    }

    VulkanAttachment depthStencil;
    // In VK you can only have one depth/stencil attachment on a RT.
    // This can be a depth only, stencil only or depth and stencil combined.
    // You cannot have separate depth and stencil attachment (unless you use Dynamic Rendering)
    if (depth.handle || stencil.handle) {
        assert_invariant(!depth.handle || !stencil.handle || (depth.handle == stencil.handle));
        // We assume that we have depth only attachment or that depth and stencil come in the depth attachment
        // Except in the case there is a stencil only attachment
        TargetBufferInfo depthStencilBuffer = depth.handle ? depth : stencil;

        depthStencil = {
            .texture = resource_ptr<VulkanTexture>::cast(&mResourceManager, depthStencilBuffer.handle),
            .level = depthStencilBuffer.level,
            .layerCount = layerCount,
            .layer = (uint8_t) depthStencilBuffer.layer,
        };
        UTILS_UNUSED_IN_RELEASE VkExtent2D extent = depthStencil.getExtent2D();
        tmin = { std::min(tmin.x, extent.width), std::min(tmin.y, extent.height) };
        tmax = { std::max(tmax.x, extent.width), std::max(tmax.y, extent.height) };
        attachmentCount++;
    }

    // All attachments must have the same dimensions, which must be greater than or equal to the
    // render target dimensions.
    assert_invariant(attachmentCount > 0);
    assert_invariant(tmin == tmax);
    assert_invariant(tmin.x >= width && tmin.y >= height);

    auto rt = resource_ptr<VulkanRenderTarget>::make(&mResourceManager, rth, mPlatform->getDevice(),
            mPlatform->getPhysicalDevice(), mContext, &mResourceManager, mAllocator, &mCommands,
            width, height, samples, colorTargets, depthStencil, mStagePool, mSmallImagePool,
            layerCount);
    rt.inc();

    mResourceManager.associateHandle(rth.getId(), std::move(tag));
}

void VulkanDriver::destroyRenderTarget(Handle<HwRenderTarget> rth) {
    if (!rth) {
        return;
    }

    auto rt = resource_ptr<VulkanRenderTarget>::cast(&mResourceManager, rth);
    // Note that the default render target will be destroyed on shutdown
    if (UTILS_LIKELY(rt != mDefaultRenderTarget)) {
        rt.dec();
    }
}

void VulkanDriver::createFenceR(Handle<HwFence> fh, utils::ImmutableCString&& tag) {
    VulkanCommandBuffer* cmdbuf;
    if (mCurrentRenderPass.commandBuffer) {
        cmdbuf = mCurrentRenderPass.commandBuffer;
    } else {
        cmdbuf = &mCommands.get();
    }
    // Note at this point, the fence has already been constructed via createFenceS, so we just tag
    // it with appropriate VulkanCmdFence, which is associated with the current, recording command
    // buffer.
    auto fence = resource_ptr<VulkanFence>::cast(&mResourceManager, fh);
    signalFence([&] {
        fence->setFence(cmdbuf->getFenceStatus());
    });
    mResourceManager.associateHandle(fh.getId(), std::move(tag));
}

void VulkanDriver::createSyncR(Handle<HwSync> sh, utils::ImmutableCString&& tag) {
    auto sync = resource_ptr<VulkanSync>::cast(&mResourceManager, sh);
    std::shared_ptr<VulkanCmdFence> fenceStatus;
    if (mCurrentRenderPass.commandBuffer) {
        VulkanCommandBuffer* cmdBuff = mCurrentRenderPass.commandBuffer;
        fenceStatus = cmdBuff->getFenceStatus();
        // If we're currently recording, flush so that the fence only applies
        // to commands already issued.
        mCommands.flush();
    } else {
        fenceStatus = mCommands.getMostRecentFenceStatus();
    }

    {
        std::lock_guard guard(sync->lock);
        sync->sync = mPlatform->createSync(fenceStatus);
    }

    for (auto& cbData : sync->conversionCallbacks) {
        cbData->sync = sync->sync;
        scheduleCallback(cbData->handler, cbData.release(), syncCallbackWrapper);
    }

    sync->conversionCallbacks.clear();
    mResourceManager.associateHandle(sh.getId(), std::move(tag));
}

void VulkanDriver::createSwapChainR(Handle<HwSwapChain> sch, void* nativeWindow, uint64_t flags,
        utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    // Running gc() to guard against an edge case where the old swapchains need to have been
    // destroyed before the new swapchain can be created. Otherwise, we would fail
    // vkCreateSwapchainKHR with VK_ERROR_NATIVE_WINDOW_IN_USE_KHR.
    mResourceManager.gc();

    // TODO: support MSAA swapchain

    if ((flags & backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE) != 0 && !isSRGBSwapChainSupported()) {
        FVK_LOGW << "sRGB swapchain requested, but Platform does not support it";
        flags = flags | ~(backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE);
    }
    if ((flags & backend::SWAP_CHAIN_CONFIG_MSAA_4_SAMPLES) != 0 && !isMSAASwapChainSupported(4)) {
        FVK_LOGW << "MSAAx4 swapchain requested, but Platform does not support it";
        flags = flags | ~(backend::SWAP_CHAIN_CONFIG_MSAA_4_SAMPLES);
    }
    if (flags & backend::SWAP_CHAIN_CONFIG_PROTECTED_CONTENT) {
        if (!isProtectedContentSupported()) {
            FVK_LOGW << "protected swapchain requested, but Platform does not support it";
        }
    }

    auto swapChain = resource_ptr<VulkanSwapChain>::make(&mResourceManager, sch, mPlatform,
            mContext, &mResourceManager, mAllocator, &mCommands, mStagePool, nativeWindow, flags);
    swapChain.inc();
    mResourceManager.associateHandle(sch.getId(), std::move(tag));

    utils::LockGuard const lock(mTiming.lock);
    mTiming.nativeSwapchains.emplace(sch.getId(), swapChain->swapChain);
}

void VulkanDriver::createSwapChainHeadlessR(Handle<HwSwapChain> sch, uint32_t width,
        uint32_t height, uint64_t flags, utils::ImmutableCString&& tag) {
    if ((flags & backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE) != 0 && !isSRGBSwapChainSupported()) {
        FVK_LOGW << "sRGB swapchain requested, but Platform does not support it";
        flags = flags | ~(backend::SWAP_CHAIN_CONFIG_SRGB_COLORSPACE);
    }
    assert_invariant(width > 0 && height > 0 && "Vulkan requires non-zero swap chain dimensions.");
    auto swapChain = resource_ptr<VulkanSwapChain>::make(&mResourceManager, sch, mPlatform,
            mContext, &mResourceManager, mAllocator, &mCommands, mStagePool, nullptr, flags,
            VkExtent2D{width, height});
    swapChain.inc();
    mResourceManager.associateHandle(sch.getId(), std::move(tag));
}

void VulkanDriver::createTimerQueryR(Handle<HwTimerQuery> tqh, utils::ImmutableCString&& tag) {
    // nothing to do, timer query was constructed in createTimerQueryS
    mResourceManager.associateHandle(tqh.getId(), std::move(tag));
}

void VulkanDriver::createDescriptorSetLayoutR(Handle<HwDescriptorSetLayout> dslh,
        backend::DescriptorSetLayout&& info, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    auto layout = mDescriptorSetLayoutCache.createLayout(dslh, std::move(info));
    layout.inc();
    mResourceManager.associateHandle(dslh.getId(), std::move(tag));
}

void VulkanDriver::createDescriptorSetR(Handle<HwDescriptorSet> dsh,
        Handle<HwDescriptorSetLayout> dslh, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    fvkmemory::resource_ptr<VulkanDescriptorSetLayout> layout =
            fvkmemory::resource_ptr<VulkanDescriptorSetLayout>::cast(&mResourceManager, dslh);
    auto set = mDescriptorSetCache.createSet(dsh, layout);
    set.inc();

    if (layout->hasExternalSamplers()) {
        mAppState.hasExternalSamplerLayouts = true;
    }

    mResourceManager.associateHandle(dsh.getId(), std::move(tag));
}

void VulkanDriver::mapBufferR(MemoryMappedBufferHandle mmbh,
        BufferObjectHandle boh, size_t offset,
        size_t size, MapBufferAccessFlags access, utils::ImmutableCString&& tag) {
    FVK_SYSTRACE_SCOPE();
    auto mmb = resource_ptr<VulkanMemoryMappedBuffer>::make(&mResourceManager, mmbh,
            boh, offset, size, access);
    mmb.inc();
    mResourceManager.associateHandle(mmbh.getId(), std::move(tag));
}

Handle<HwVertexBufferInfo> VulkanDriver::createVertexBufferInfoS() noexcept {
    return mResourceManager.allocHandle<VulkanVertexBufferInfo>();
}

Handle<HwVertexBuffer> VulkanDriver::createVertexBufferS() noexcept {
    return mResourceManager.allocHandle<VulkanVertexBuffer>();
}

Handle<HwVertexBuffer> VulkanDriver::createVertexBufferAsyncS() noexcept {
    return mResourceManager.allocHandle<VulkanVertexBuffer>();
}

Handle<HwIndexBuffer> VulkanDriver::createIndexBufferS() noexcept {
    return mResourceManager.allocHandle<VulkanIndexBuffer>();
}

Handle<HwIndexBuffer> VulkanDriver::createIndexBufferAsyncS() noexcept {
    return mResourceManager.allocHandle<VulkanIndexBuffer>();
}

Handle<HwBufferObject> VulkanDriver::createBufferObjectS() noexcept {
    return mResourceManager.allocHandle<VulkanBufferObject>();
}

Handle<HwBufferObject> VulkanDriver::createBufferObjectAsyncS() noexcept {
    return mResourceManager.allocHandle<VulkanBufferObject>();
}

Handle<HwTexture> VulkanDriver::createTextureS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureAsyncS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureViewS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureViewSwizzleS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureViewSwizzleAsyncS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureExternalImage2S() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureExternalImageS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::createTextureExternalImagePlaneS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::importTextureS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

Handle<HwTexture> VulkanDriver::importTextureAsyncS() noexcept {
    return mResourceManager.allocHandle<VulkanTexture>();
}

AsyncCallId VulkanDriver::update3DImageAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

AsyncCallId VulkanDriver::setVertexBufferObjectAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

AsyncCallId VulkanDriver::updateBufferObjectAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

AsyncCallId VulkanDriver::updateIndexBufferAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

Handle<HwRenderPrimitive> VulkanDriver::createRenderPrimitiveS() noexcept {
    return mResourceManager.allocHandle<VulkanRenderPrimitive>();
}

Handle<HwProgram> VulkanDriver::createProgramS() noexcept {
    return mResourceManager.allocHandle<VulkanProgram>();
}

Handle<HwRenderTarget> VulkanDriver::createDefaultRenderTargetS() noexcept {
    return mResourceManager.allocHandle<VulkanRenderTarget>();
}

Handle<HwRenderTarget> VulkanDriver::createRenderTargetS() noexcept {
    return mResourceManager.allocHandle<VulkanRenderTarget>();
}

Handle<HwFence> VulkanDriver::createFenceS() noexcept {
    auto handle = mResourceManager.allocHandle<VulkanFence>();
    auto fence = resource_ptr<VulkanFence>::make(&mResourceManager, handle);
    fence.inc();
    return handle;
}

Handle<HwSync> VulkanDriver::createSyncS() noexcept {
    auto handle = mResourceManager.allocHandle<VulkanSync>();
    auto sync = resource_ptr<VulkanSync>::make(&mResourceManager, handle);
    sync.inc();
    return handle;
}

Handle<HwSwapChain> VulkanDriver::createSwapChainS() noexcept {
    return mResourceManager.allocHandle<VulkanSwapChain>();
}

Handle<HwSwapChain> VulkanDriver::createSwapChainHeadlessS() noexcept {
    return mResourceManager.allocHandle<VulkanSwapChain>();
}

Handle<HwTimerQuery> VulkanDriver::createTimerQueryS() noexcept {
    // The handle must be constructed here, as a synchronous call to getTimerQueryValue might happen
    // before createTimerQueryR is executed.
    auto query = resource_ptr<VulkanTimerQuery>::construct(&mResourceManager);
    query.inc();
    return Handle<VulkanTimerQuery>(query.id());
}

Handle<HwDescriptorSetLayout> VulkanDriver::createDescriptorSetLayoutS() noexcept {
    return mResourceManager.allocHandle<VulkanDescriptorSetLayout>();
}

Handle<HwDescriptorSet> VulkanDriver::createDescriptorSetS() noexcept {
    return mResourceManager.allocHandle<VulkanDescriptorSet>();
}

MemoryMappedBufferHandle VulkanDriver::mapBufferS() noexcept {
    return mResourceManager.allocHandle<VulkanMemoryMappedBuffer>();
}

AsyncCallId VulkanDriver::queueCommandAsyncS() noexcept {
    assert_invariant(getJobQueue());
    return getJobQueue()->issueJobId();
}

void VulkanDriver::unmapBuffer(MemoryMappedBufferHandle mmbh) {
    if (!mmbh) {
        return;
    }
    auto mmb = resource_ptr<VulkanMemoryMappedBuffer>::cast(&mResourceManager, mmbh);
    mmb.dec();
}


void VulkanDriver::destroySwapChain(Handle<HwSwapChain> sch) {
    if (!sch) {
        return;
    }
    auto swapChain = resource_ptr<VulkanSwapChain>::cast(&mResourceManager, sch);

    if (mCurrentSwapChain == swapChain) {
        mCurrentSwapChain = {};
    }
    swapChain.dec();

    utils::LockGuard const lock(mTiming.lock);
    mTiming.nativeSwapchains.erase(sch.getId());
}

void VulkanDriver::setFrameRate(Handle<HwSwapChain> const sch, float const frameRate,
        Platform::FrameRateCompatibility const compatibility,
        Platform::ChangeFrameRateStrategy const strategy) {
    if (!sch) {
        return;
    }
    auto swapChain = resource_ptr<VulkanSwapChain>::cast(&mResourceManager, sch);
    if (swapChain) {
        int const err = mPlatform->setFrameRate(swapChain->swapChain, frameRate, compatibility, strategy);
        if (err < 0) {
            FVK_LOGW << "Platform::setFrameRate returned an error: " << err;
        }
    }
}

void VulkanDriver::destroyStream(Handle<HwStream> sh) {
    FVK_SYSTRACE_SCOPE();
    if (!sh) {
        return;
    }
    auto stream = resource_ptr<VulkanStream>::cast(&mResourceManager, sh);
    // Commands recorded by updateStreams() before this point still hold a reference to this stream
    // and can execute after us. Mark the stream first so those commands skip their work instead of
    // re-populating the cache we are about to drop.
    stream->markDestroyed();
    mStreamedImageManager.removeStream(stream);
    stream.dec();
}

void VulkanDriver::destroySync(Handle<HwSync> sh) {
    if (!sh) {
        return;
    }
    FVK_SYSTRACE_SCOPE();

    auto sync = resource_ptr<VulkanSync>::cast(&mResourceManager, sh);
    mPlatform->destroySync(sync->sync);
    sync.dec();
}

void VulkanDriver::destroyTimerQuery(Handle<HwTimerQuery> tqh) {
    if (!tqh) {
        return;
    }
    auto vtq = resource_ptr<VulkanTimerQuery>::cast(&mResourceManager, tqh);
    mQueryManager.clearQuery(vtq);
    vtq.dec();
}

void VulkanDriver::destroyDescriptorSetLayout(Handle<HwDescriptorSetLayout> dslh) {
    auto layout = resource_ptr<VulkanDescriptorSetLayout>::cast(&mResourceManager, dslh);
    layout.dec();
}

void VulkanDriver::destroyDescriptorSet(Handle<HwDescriptorSet> dsh) {
    auto set = resource_ptr<VulkanDescriptorSet>::cast(&mResourceManager, dsh);
    set.dec();

    if (set->isAnExternalSamplerBound) {
        mExternalImageManager.removeDescriptorSet(set);
    }
}

Handle<HwStream> VulkanDriver::createStreamNative(void* nativeStream, utils::ImmutableCString tag) {
    FVK_LOGW << "createStreamNative not supported in Vulkan.";
    return {};
}

Handle<HwStream> VulkanDriver::createStreamAcquired(utils::ImmutableCString tag) {
    FVK_SYSTRACE_SCOPE();
    auto handle = mResourceManager.allocHandle<VulkanStream>();
    auto stream = resource_ptr<VulkanStream>::make(&mResourceManager, handle);
    stream.inc();
    return handle;
}

void VulkanDriver::setAcquiredImage(Handle<HwStream> sh, void* image, const math::mat3f& transform,
        CallbackHandler* handler, StreamCallback cb, void* userData) {
    FVK_SYSTRACE_SCOPE();
    auto stream = resource_ptr<VulkanStream>::cast(&mResourceManager, sh);
    assert_invariant(stream->streamType == StreamType::ACQUIRED);
    assert_invariant(image != nullptr);
    // This covers the case where setAcquiredImage is called back to back (no updateStreams in between)
    if (stream->previousNeedsRelease()) {
        scheduleRelease(stream->takePrevious());
    }
    stream->acquire({ image, cb, userData, handler});
    mStreamsWithPendingAcquiredImage.push_back(stream);
}

void VulkanDriver::setStreamDimensions(Handle<HwStream> sh, uint32_t width, uint32_t height) {
    FVK_SYSTRACE_SCOPE();
    auto stream = resource_ptr<VulkanStream>::cast(&mResourceManager, sh);
    stream->width = width;
    stream->height = height;
}

int64_t VulkanDriver::getStreamTimestamp(Handle<HwStream> sh) {
    return 0;
}

// This is currently broken, internal bug 513573228 is tracking the fix.
void VulkanDriver::updateStreams(CommandStream* driver) {
    FVK_SYSTRACE_SCOPE();
    if (UTILS_UNLIKELY(!mStreamsWithPendingAcquiredImage.empty())) {
        for (auto& stream: mStreamsWithPendingAcquiredImage) {
            if (stream->previousNeedsRelease()) {
                scheduleRelease(stream->takePrevious());
            }

            // updateStreams() is synchronous, so we're on the frontend thread here, but the
            // command we queue below executes on the backend thread. Note: stream is captured by
            // copy, which is fine, this is a copy of a resource_ptr<VulkanStream>. It keeps the
            // stream alive and lets us find the associated texture in mStreamedImageManager.
            driver->queueCommand([this, stream, image = stream->getAcquired().image]() {
                // destroyStream() is also a queued command and may have executed before us, in
                // which case there is nothing left to bind and the cache has been purged.
                if (stream->isDestroyed()) {
                    return;
                }
                auto texture = mStreamedImageManager.getTexture(stream, image);
                if (!texture) {
                    auto externalImage =
                            fvkutils::createExternalImageFromRaw(mPlatform, image, false);
                    if (!externalImage) {
                        FVK_LOGE << "Failed to wrap streamed external image; skipping frame.";
                        return;
                    }
                    auto metadata = mPlatform->extractExternalImageMetadata(externalImage);
                    if (!metadata.valid()) {
                        FVK_LOGE << "Invalid streamed external image metadata; skipping frame.";
                        return;
                    }
                    auto imgData = mPlatform->createVkImageFromExternal(externalImage,
                            metadata.width, metadata.height);
                    ResolvedExternalImage resolved;
                    if (!resolveExternalImageBinding(mPlatform->getDevice(), mExternalImageManager,
                                metadata, imgData, resolved)) {
                        FVK_LOGE << "Failed to bind streamed external image; skipping frame.";
                        return;
                    }

                    uint32_t textureWidth = metadata.width;
                    uint32_t textureHeight = metadata.height;
                    if (imgData.internal.stagingBuffer != VK_NULL_HANDLE) {
                        auto const layout = getYUVStagingLayout(imgData.internal,
                                mContext.getPhysicalDeviceLimits().maxImageDimension2D);
                        textureWidth = layout.imageWidth;
                        textureHeight = layout.imageHeight;
                    }

                    Platform::ExternalImageHandle stagingHandle =
                            imgData.internal.stagingBuffer != VK_NULL_HANDLE
                                    ? externalImage
                                    : Platform::ExternalImageHandle();
                    auto newTexture = resource_ptr<VulkanTexture>::construct(&mResourceManager,
                            mContext, mPlatform->getDevice(), mAllocator, &mResourceManager,
                            &mCommands, resolved.vkimage, resolved.memory, resolved.vkformat,
                            resolved.conversion, imgData.internal.stagingMemory,
                            imgData.internal.stagingBuffer, std::move(stagingHandle),
                            static_cast<uint8_t>(metadata.mipLevels), metadata.samples,
                            textureWidth, textureHeight, metadata.layers,
                            metadata.filamentUsage, mStagePool,
                            imgData.internal.stagingBufferSize, imgData.internal.stagingWidth,
                            imgData.internal.stagingHeight);

                    // A staging texture reaches the read layout once its first update succeeds.
                    if (!newTexture->isYUVStaging()) {
                        auto& commands = mCommands.get();
                        // Unlike uploaded textures or swapchains, we need to explicit transition
                        // this texture into the read layout.
                        newTexture->transitionLayout(&commands, newTexture->getPrimaryViewRange(),
                                VulkanLayout::FRAG_READ);
                    }

                    // Staging textures are cached too, so that a recycled AHB only costs the CPU
                    // copy below instead of a new image and staging buffer.
                    if (imgData.external.valid() || newTexture->isYUVStaging()) {
                        // Cache the AHB backed image. Acquires the image here.
                        mStreamedImageManager.pushImage(stream, image, newTexture);
                    }

                    texture = newTexture;
                }

                if (texture->isYUVStaging() &&
                        !updateYUVStagingTexture(mPlatform, mCommands.get(), texture)) {
                    FVK_LOGE << "Failed to update streamed YUV staging texture; skipping frame.";
                    return;
                }

                mStreamedImageManager.onStreamAcquireImage(texture, stream);
            });
        }
        mStreamsWithPendingAcquiredImage.clear();
    }
}

void VulkanDriver::destroyFence(Handle<HwFence> fh) {
    if (fh) {
        auto fence = resource_ptr<VulkanFence>::cast(&mResourceManager, fh);
        // note: it's invalid to call this during a fenceWait(fh) on another thread. For this
        // reason there is no point signaling the waiters. There should be no waiters.
        fence.dec();
    }
}

void VulkanDriver::fenceCancel(FenceHandle const fh) {
    // Even though this is a synchronous call, the fence handle must be (and stay) valid
    assert_invariant(fh);
    auto fence = resource_ptr<VulkanFence>::cast(&mResourceManager, fh);
    signalFence([&] {
        fence->cancel();
    });
}

FenceStatus VulkanDriver::getFenceStatus(Handle<HwFence> const fh) {
    return fenceWait(fh, 0);
}

FenceStatus VulkanDriver::fenceWait(FenceHandle const fh, uint64_t const timeout) {
    // Even though this is a synchronous call, the fence handle must be (and stay) valid
    assert_invariant(fh);

    auto fence = resource_ptr<VulkanFence>::cast(&mResourceManager, fh);

    // we have to take into account that the STL's wait_for() actually works with
    // time_points relative to steady_clock::now() internally.
    using namespace std::chrono;
    auto const now = steady_clock::now();
    steady_clock::time_point until = steady_clock::time_point::max();

    using TimeoutType = decltype(timeout);
    constexpr TimeoutType maxTimeout = std::numeric_limits<TimeoutType>::max();
    constexpr nanoseconds maxNano = nanoseconds::max();
    if (timeout < maxNano.count() && timeout < maxTimeout && // Need to account for overflow
        now <= steady_clock::time_point::max() - nanoseconds(timeout)) {
        until = now + nanoseconds(timeout);
    }

    std::shared_ptr<VulkanCmdFence> cmdfence;
    bool canceled = false;
    FenceStatus status = waitForFence([&] {
        auto fstatus = fence->getStatus();
        if (bool(fstatus.first) || fstatus.second) {
            cmdfence = fstatus.first;
            canceled = fstatus.second;
            return true;
        }
        return false;
    }, until);

    if (status == FenceStatus::ERROR) {
        return FenceStatus::ERROR;
    }

    if (!cmdfence || canceled) {
        return canceled ? FenceStatus::ERROR : FenceStatus::TIMEOUT_EXPIRED;
    }

    // now we are holding a reference to our VulkanCmdFence, so we know it can't
    // disappear while we wait
    return cmdfence->wait(mPlatform->getDevice(), timeout, until);
}

void VulkanDriver::getPlatformSync(Handle<HwSync> sh, CallbackHandler* handler,
        Platform::SyncCallback cb, void* userData) {
    auto sync = resource_ptr<VulkanSync>::cast(&mResourceManager, sh);
    auto cbData = std::make_unique<VulkanSync::CallbackData>();
    cbData->handler = handler;
    cbData->cb = cb;
    cbData->userData = userData;

    // If we haven't already set the handle, toss the conversion callback in the
    // back of the list.
    {
        std::lock_guard guard(sync->lock);
        if (sync->sync == nullptr) {
            sync->conversionCallbacks.push_back(std::move(cbData));
            return;
        }
    }

    // Otherwise, go ahead and schedule the callback now.
    cbData->sync = sync->sync;
    scheduleCallback(cbData->handler, cbData.release(), syncCallbackWrapper);
}

// We create all textures using VK_IMAGE_TILING_OPTIMAL, so our definition of "supported" is that
// the GPU supports the given texture format with non-zero optimal tiling features.
bool VulkanDriver::isTextureFormatSupported(TextureFormat format) {
    VkFormat vkformat = fvkutils::getVkFormat(format);
    if (vkformat == VK_FORMAT_UNDEFINED) {
        return false;
    }
    VkFormatProperties info;
    vkGetPhysicalDeviceFormatProperties(mPlatform->getPhysicalDevice(), vkformat, &info);
    return info.optimalTilingFeatures != 0;
}

bool VulkanDriver::isTextureSwizzleSupported() {
    return true;
}

bool VulkanDriver::isTextureFormatMipmappable(TextureFormat format) {
    switch (format) {
        case TextureFormat::STENCIL8:
        case TextureFormat::DEPTH16:
        case TextureFormat::DEPTH24:
        case TextureFormat::DEPTH32F:
        case TextureFormat::DEPTH24_STENCIL8:
        case TextureFormat::DEPTH32F_STENCIL8:
            return false;
        default:
            return isRenderTargetFormatSupported(format);
    }
}

bool VulkanDriver::isTextureFormatFilterable(TextureFormat format) {
    VkFormat vkformat = fvkutils::getVkFormat(format);
    if (vkformat == VK_FORMAT_UNDEFINED) {
        return false;
    }
    VkFormatProperties info;
    vkGetPhysicalDeviceFormatProperties(mPlatform->getPhysicalDevice(), vkformat, &info);
    return (info.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
}

bool VulkanDriver::isRenderTargetFormatSupported(TextureFormat format) {
    VkFormat vkformat = fvkutils::getVkFormat(format);
    if (vkformat == VK_FORMAT_UNDEFINED) {
        return false;
    }
    VkFormatProperties info;
    vkGetPhysicalDeviceFormatProperties(mPlatform->getPhysicalDevice(), vkformat, &info);
    VkFormatFeatureFlags const requiredFeature = isDepthFormat(format) || isStencilFormat(format)
            ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT
            : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    return (info.optimalTilingFeatures & requiredFeature) != 0;
}

bool VulkanDriver::isFrameBufferFetchSupported() {
    // TODO: we must fix this before landing descriptor set change.  Otherwise, the scuba tests will fail.
    //return true;
    return false;
}

bool VulkanDriver::isFrameBufferFetchMultiSampleSupported() {
    return false;
}

bool VulkanDriver::isFrameTimeSupported() {
    return true;
}

bool VulkanDriver::isAutoDepthResolveSupported() {
    // TODO: this could be supported with vk 1.2 or VK_KHR_depth_stencil_resolve
    return false;
}

bool VulkanDriver::isSRGBSwapChainSupported() {
    return mIsSRGBSwapChainSupported;
}

bool VulkanDriver::isMSAASwapChainSupported(uint32_t) {
    return mIsMSAASwapChainSupported;
}

bool VulkanDriver::isProtectedContentSupported() {
    return mContext.isProtectedMemorySupported();
}


bool VulkanDriver::isStereoSupported() {
    switch (mStereoscopicType) {
        case backend::StereoscopicType::MULTIVIEW:
            return mContext.isMultiviewEnabled();
        case backend::StereoscopicType::INSTANCED:
        case backend::StereoscopicType::NONE:
            return false;
    }
}

bool VulkanDriver::isParallelShaderCompileSupported() {
    return mContext.shouldUsePipelineCachePrewarming();
}

bool VulkanDriver::isDepthStencilResolveSupported() {
    // TODO: apparently it could be supported in core 1.2 and/or with VK_KHR_depth_stencil_resolve
    return false;
}

bool VulkanDriver::isDepthStencilBlitSupported(TextureFormat format) {
    auto const& formats = mContext.getBlittableDepthStencilFormats();
    return std::find(formats.begin(), formats.end(), fvkutils::getVkFormat(format)) !=
           formats.end();
}

bool VulkanDriver::isProtectedTexturesSupported() { return isProtectedContentSupported(); }

bool VulkanDriver::isDepthClampSupported() {
    return mContext.isDepthClampSupported();
}

bool VulkanDriver::isAsynchronousModeEnabled() {
    return getJobQueue() != nullptr;
}

bool VulkanDriver::isWorkaroundNeeded(Workaround workaround) {
    switch (workaround) {
        case Workaround::SPLIT_EASU: {
            auto const vendorId = mContext.getPhysicalDeviceVendorId();
            // early exit condition is flattened in EASU code
            return vendorId == 0x5143; // Qualcomm
        }
        case Workaround::POWER_VR_SHADER_WORKAROUNDS: {
            auto const vendorId = mContext.getPhysicalDeviceVendorId();
            // textureGather is slow on PowerVR + Vulkan (tested on Pixel11).
            return vendorId == 0x1010; // ImgTec (PowerVR)
        }
        case Workaround::ALLOW_READ_ONLY_ANCILLARY_FEEDBACK_LOOP:
            // Supporting depth attachment as both sampler and attachment is only possible if we set
            // the depth attachment as read-only (e.g. during SSAO pass), however note that the
            // store-ops for attachments wrt VkRenderPass only has VK_ATTACHMENT_STORE_OP_DONT_CARE
            // and VK_ATTACHMENT_STORE_OP_STORE for versions below 1.3. Only at 1.3 and above do we
            // have a true read-only choice VK_ATTACHMENT_STORE_OP_NONE. That means for < 1.3, we
            // will trigger a validation sync error if we use the depth attachment also as a
            // sampler. See full error below:
            //
            // SYNC-HAZARD-WRITE-AFTER-READ(ERROR / SPEC): msgNum: 929810911 - Validation Error:
            // [ SYNC-HAZARD-WRITE-AFTER-READ ] Object 0: handle = 0x6160000c3680,
            // type = VK_OBJECT_TYPE_RENDER_PASS; | MessageID = 0x376bc9df | vkCmdEndRenderPass:
            // Hazard WRITE_AFTER_READ in subpass 0 for attachment 1 depth aspect during store with
            // storeOp VK_ATTACHMENT_STORE_OP_STORE. Access info (usage:
            // SYNC_LATE_FRAGMENT_TESTS_DEPTH_STENCIL_ATTACHMENT_WRITE, prior_usage:
            // SYNC_FRAGMENT_SHADER_SHADER_STORAGE_READ, read_barriers: VK_PIPELINE_STAGE_2_NONE,
            // command: vkCmdDrawIndexed, seq_no: 177, reset_no: 1)
            //
            // Therefore we apply the existing workaround of an extra blit until a better
            // resolution.
            return false;
        case Workaround::ADRENO_UNIFORM_ARRAY_CRASH:
            return false;
        case Workaround::DISABLE_BLIT_INTO_TEXTURE_ARRAY:
            return false;
        default:
            return false;
    }
    return false;
}

FeatureLevel VulkanDriver::getFeatureLevel() {
    VkPhysicalDeviceLimits const& limits = mContext.getPhysicalDeviceLimits();

    // If cubemap arrays are not supported, then this is an FL1 device.
    if (!mContext.isImageCubeArraySupported()) {
        return FeatureLevel::FEATURE_LEVEL_1;
    }

    // If the max sampler counts do not meet FL2 standards, then this is an FL1 device.
    const auto& fl2 = FEATURE_LEVEL_CAPS[+FeatureLevel::FEATURE_LEVEL_2];
    if (limits.maxPerStageDescriptorSamplers < fl2.MAX_VERTEX_SAMPLER_COUNT  ||
        limits.maxPerStageDescriptorSamplers < fl2.MAX_FRAGMENT_SAMPLER_COUNT) {
        return FeatureLevel::FEATURE_LEVEL_1;
    }

    // If the max sampler counts do not meet FL3 standards, then this is an FL2 device.
    const auto& fl3 = FEATURE_LEVEL_CAPS[+FeatureLevel::FEATURE_LEVEL_3];
    if (limits.maxPerStageDescriptorSamplers < fl3.MAX_VERTEX_SAMPLER_COUNT||
        limits.maxPerStageDescriptorSamplers < fl3.MAX_FRAGMENT_SAMPLER_COUNT) {
        return FeatureLevel::FEATURE_LEVEL_2;
    }

    return FeatureLevel::FEATURE_LEVEL_3;
}

math::float2 VulkanDriver::getClipSpaceParams() {
    // virtual and physical z-coordinate of clip-space is in [-w, 0]
    // Note: this is actually never used (see: surface_main.vs), but it's a backend API, so we
    // implement it properly.
    return math::float2{ 1.0f, 0.0f };
}

uint8_t VulkanDriver::getMaxDrawBuffers() {
    return mContext.getPhysicalDeviceLimits().maxColorAttachments;
}

size_t VulkanDriver::getMaxUniformBufferSize() {
    return std::max(mContext.getPhysicalDeviceLimits().maxUniformBufferRange,
            static_cast<uint32_t>(mContext.getPhysicalDeviceLimits().nonCoherentAtomSize));
}

size_t VulkanDriver::getMaxTextureSize(SamplerType type) {
    switch (type) {
        case SamplerType::SAMPLER_2D:
            return mContext.getPhysicalDeviceLimits().maxImageDimension2D;
        case SamplerType::SAMPLER_3D:
            return mContext.getPhysicalDeviceLimits().maxImageDimension3D;
        case SamplerType::SAMPLER_CUBEMAP:
            return mContext.getPhysicalDeviceLimits().maxImageDimensionCube;
        default:
            return mContext.getPhysicalDeviceLimits().maxImageDimension1D;
    }
}

size_t VulkanDriver::getMaxArrayTextureLayers() {
    return mContext.getPhysicalDeviceLimits().maxImageArrayLayers;
}

size_t VulkanDriver::getMaxTextureCount(ShaderStage) {
    return mContext.getPhysicalDeviceLimits().maxPerStageDescriptorSampledImages;
}

size_t VulkanDriver::getMaxSamplerCount(ShaderStage) {
    return mContext.getPhysicalDeviceLimits().maxPerStageDescriptorSamplers;
}

size_t VulkanDriver::getExternalTextureCost() {
    // A multi-planar (YCbCr) image may consume more than one descriptor; see
    // VkSamplerYcbcrConversionImageFormatProperties::combinedImageSamplerDescriptorCount.
    return 2;
}

size_t VulkanDriver::getExternalSamplerCost() {
    // Combined image samplers count against both the sampled image and the sampler limits.
    return getExternalTextureCost();
}

size_t VulkanDriver::getUniformBufferOffsetAlignment() {
    return mContext.getPhysicalDeviceLimits().minUniformBufferOffsetAlignment;
}

void VulkanDriver::setVertexBufferObjectCommon(resource_ptr<VulkanVertexBuffer> vb, uint32_t index,
        resource_ptr<VulkanBufferObject> bo) {
    assert_invariant(bo->bindingType == BufferObjectBinding::VERTEX);
    vb->setBuffer(bo, index);
}

void VulkanDriver::setVertexBufferObject(Handle<HwVertexBuffer> vbh, uint32_t index,
        Handle<HwBufferObject> boh) {
    auto vb = resource_ptr<VulkanVertexBuffer>::cast(&mResourceManager, vbh);
    auto bo = resource_ptr<VulkanBufferObject>::cast(&mResourceManager, boh);
    setVertexBufferObjectCommon(vb, index, bo);
}

void VulkanDriver::setVertexBufferObjectAsyncR(AsyncCallId jobId, Handle<HwVertexBuffer> vbh,
        uint32_t index, Handle<HwBufferObject> boh, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    assert_invariant(getJobQueue());

    // No GPU work, only buffer handles to set, which the draws read.
    runAsyncCallNow(getJobQueue(), jobId, handler, callback, user,
            [&] { setVertexBufferObject(vbh, index, boh); });
}

void VulkanDriver::updateIndexBufferCommon(resource_ptr<VulkanIndexBuffer> ib,
        BufferDescriptor&& p, uint32_t byteOffset) {
    // Only a staging copy needs a command buffer, so loadFromCpu() starts one only if needed.
    if (VulkanCommandBuffer* commands = ib->loadFromCpu(mCommands, p.buffer, byteOffset, p.size)) {
        commands->acquire(ib);
    }
    scheduleDestroy(std::move(p));
}

void VulkanDriver::updateIndexBuffer(Handle<HwIndexBuffer> ibh, BufferDescriptor&& p,
        uint32_t byteOffset) {
    auto ib = resource_ptr<VulkanIndexBuffer>::cast(&mResourceManager, ibh);
    updateIndexBufferCommon(ib, std::move(p), byteOffset);
}

void VulkanDriver::updateIndexBufferAsyncR(AsyncCallId jobId, Handle<HwIndexBuffer> ibh,
        BufferDescriptor&& p, uint32_t byteOffset, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    assert_invariant(getJobQueue());

    // We cannot pass a resource handle into the lambda because the `cast` method has a strict
    // precondition, which is "the handle must not have been marked as destroyed". If an app
    // destroys a resource on the backend thread while an asynchronous update job for the same
    // resource is still pending in the queue, the `cast` call inside the lambda will crash. So we
    // pass a resource_ptr instead, which is ref-counted.
    auto ib = promoteToAsync(resource_ptr<VulkanIndexBuffer>::cast(&mResourceManager, ibh));

    getJobQueue()->push([this, ib, byteOffset,
            bufferRelease = AsyncBufferRelease(this, std::move(p)),
            completion = AsyncCompletion(this, handler, callback, user)]() mutable {
        updateIndexBufferCommon(ib, bufferRelease.detach(), byteOffset);
        completion.schedule(AsyncCallStatus::COMPLETED);
    }, jobId);
}

void VulkanDriver::updateBufferObjectCommon(resource_ptr<VulkanBufferObject> bo,
        BufferDescriptor&& bd, uint32_t byteOffset) {
    // Only a staging copy needs a command buffer, so loadFromCpu() starts one only if needed.
    if (VulkanCommandBuffer* commands =
                    bo->loadFromCpu(mCommands, bd.buffer, byteOffset, bd.size)) {
        commands->acquire(bo);
    }
    scheduleDestroy(std::move(bd));
}

void VulkanDriver::updateBufferObject(Handle<HwBufferObject> boh, BufferDescriptor&& bd,
        uint32_t byteOffset) {
    auto bo = resource_ptr<VulkanBufferObject>::cast(&mResourceManager, boh);
    updateBufferObjectCommon(bo, std::move(bd), byteOffset);
}

void VulkanDriver::updateBufferObjectAsyncR(AsyncCallId jobId, Handle<HwBufferObject> boh,
        BufferDescriptor&& bd, uint32_t byteOffset, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    assert_invariant(getJobQueue());

    // We cannot pass a resource handle into the lambda because the `cast` method has a strict
    // precondition, which is "the handle must not have been marked as destroyed". If an app
    // destroys a resource on the backend thread while an asynchronous update job for the same
    // resource is still pending in the queue, the `cast` call inside the lambda will crash. So we
    // pass a resource_ptr instead, which is ref-counted.
    auto bo = promoteToAsync(resource_ptr<VulkanBufferObject>::cast(&mResourceManager, boh));

    getJobQueue()->push([this, bo, byteOffset,
            bufferRelease = AsyncBufferRelease(this, std::move(bd)),
            completion = AsyncCompletion(this, handler, callback, user)]() mutable {
        updateBufferObjectCommon(bo, bufferRelease.detach(), byteOffset);
        completion.schedule(AsyncCallStatus::COMPLETED);
    }, jobId);
}

void VulkanDriver::updateBufferObjectUnsynchronized(Handle<HwBufferObject> boh,
        BufferDescriptor&& bd, uint32_t byteOffset) {
    auto bo = resource_ptr<VulkanBufferObject>::cast(&mResourceManager, boh);
    // TODO: implement unsynchronized version
    // Only a staging copy needs a command buffer, so loadFromCpu() starts one only if needed.
    if (VulkanCommandBuffer* commands =
                    bo->loadFromCpu(mCommands, bd.buffer, byteOffset, bd.size)) {
        commands->acquire(bo);
    }
    scheduleDestroy(std::move(bd));
}

void VulkanDriver::resetBufferObject(Handle<HwBufferObject> boh) {
    // TODO: implement resetBufferObject(). This is equivalent to calling
    // destroyBufferObject() followed by createBufferObject() keeping the same handle.
    // It is actually okay to keep a no-op implementation, the intention here is to "orphan" the
    // buffer (and possibly return it to a pool) and allocate a new one (or get it from a pool),
    // so that no further synchronization with the GPU is needed.
    // This is only useful if updateBufferObjectUnsynchronized() is implemented unsynchronizedly.
}

void VulkanDriver::update3DImageCommon(resource_ptr<VulkanTexture> texture, uint32_t level,
        uint32_t xoffset, uint32_t yoffset, uint32_t zoffset, uint32_t width, uint32_t height,
        uint32_t depth, PixelBufferDescriptor&& data) {
    texture->updateImage(data, width, height, depth, xoffset, yoffset, zoffset, level);
    scheduleDestroy(std::move(data));
}

void VulkanDriver::update3DImage(Handle<HwTexture> th, uint32_t level, uint32_t xoffset,
        uint32_t yoffset, uint32_t zoffset, uint32_t width, uint32_t height, uint32_t depth,
        PixelBufferDescriptor&& data) {
    auto texture = resource_ptr<VulkanTexture>::cast(&mResourceManager, th);
    update3DImageCommon(texture, level, xoffset, yoffset, zoffset, width, height, depth,
            std::move(data));
}

void VulkanDriver::update3DImageAsyncR(AsyncCallId jobId, Handle<HwTexture> th,
        uint32_t level, uint32_t xoffset, uint32_t yoffset, uint32_t zoffset, uint32_t width,
        uint32_t height, uint32_t depth, PixelBufferDescriptor&& data, CallbackHandler* handler,
        AsyncCallback const callback, void* user) {
    assert_invariant(getJobQueue());

    // We cannot pass a resource handle into the lambda because the `cast` method has a strict
    // precondition, which is "the handle must not have been marked as destroyed". If an app
    // destroys a resource on the backend thread while an asynchronous update job for the same
    // resource is still pending in the queue, the `cast` call inside the lambda will crash. So we
    // pass a resource_ptr instead, which is ref-counted.
    auto t = promoteToAsync(resource_ptr<VulkanTexture>::cast(&mResourceManager, th));

    getJobQueue()->push([this, t, level, xoffset, yoffset, zoffset, width, height, depth,
            bufferRelease = AsyncBufferRelease(this, std::move(data)),
            completion = AsyncCompletion(this, handler, callback, user)]() mutable {
        update3DImageCommon(t, level, xoffset, yoffset, zoffset, width, height, depth,
                bufferRelease.detach());
        completion.schedule(AsyncCallStatus::COMPLETED);
    }, jobId);
}

void VulkanDriver::setupExternalImage2(Platform::ExternalImageHandleRef image) {
}

void VulkanDriver::setupExternalImage(void* image) {
}

TimerQueryResult VulkanDriver::getTimerQueryValue(Handle<HwTimerQuery> tqh, uint64_t* elapsedTime) {
    if (!tqh) {
        return TimerQueryResult::ERROR;
    }
    auto vtq = resource_ptr<VulkanTimerQuery>::cast(&mResourceManager, tqh);
    auto results = mQueryManager.getResult(vtq);
    if (results.error) {
        return TimerQueryResult::ERROR;
    }
    if (results.beginAvailable == 0 || results.endAvailable == 0) {
        return TimerQueryResult::NOT_READY;
    }

    uint64_t const begin = results.beginTime;
    uint64_t const end = results.endTime;
    if (begin >= end) {
        // TODO: queries might have ran on different command buffers.
        FVK_LOGW << "Timestamps are not monotonically increasing. ";
        *elapsedTime = 0;
        return TimerQueryResult::ERROR;
    }

    // NOTE: MoltenVK currently writes system time so the following delta will always be zero.
    // However there are plans for implementing this properly. See the following GitHub ticket.
    // https://github.com/KhronosGroup/MoltenVK/issues/773
    float const period = mContext.getPhysicalDeviceLimits().timestampPeriod;
    *elapsedTime = uint64_t(float(end - begin) * period);
    return TimerQueryResult::AVAILABLE;
}

void VulkanDriver::setExternalStream(Handle<HwTexture> th, Handle<HwStream> sh) {
    FVK_SYSTRACE_SCOPE();
    auto t = resource_ptr<VulkanTexture>::cast(&mResourceManager, th);
    assert_invariant(t);
    auto s = resource_ptr<VulkanStream>::cast(&mResourceManager, sh);
    assert_invariant(s);
    t->setStream(s);
}

void VulkanDriver::generateMipmaps(Handle<HwTexture> th) {
    auto t = resource_ptr<VulkanTexture>::cast(&mResourceManager, th);
    assert_invariant(t);

    uint32_t layerCount = uint32_t(t->depth);
    if (t->target == SamplerType::SAMPLER_CUBEMAP_ARRAY ||
        t->target == SamplerType::SAMPLER_CUBEMAP) {
        layerCount *= 6;
    }

    assert_invariant(layerCount < 1 << (sizeof(VulkanAttachment::layerCount) * 8));

    // FIXME: the loop below can perform many layout transitions and back. We should be
    //        able to optimize that.
    uint8_t level = 0;
    int32_t srcw = int32_t(t->width);
    int32_t srch = int32_t(t->height);
    do {
        int32_t const dstw = std::max(srcw >> 1, 1);
        int32_t const dsth = std::max(srch >> 1, 1);
        const VkOffset3D srcOffsets[2] = {{ 0, 0, 0 }, { srcw, srch, 1 }};
        const VkOffset3D dstOffsets[2] = {{ 0, 0, 0 }, { dstw, dsth, 1 }};

        // TODO: there should be a way to do this using layerCount in vkBlitImage
        // TODO: vkBlitImage should be able to handle 3D textures too
        for (uint32_t layer = 0; layer < layerCount; layer++) {
            VulkanAttachment dst {
                .level = uint8_t(level + 1),
                .layer = uint8_t(layer),
            };
            dst.texture = t;
            VulkanAttachment src {
                .level = uint8_t(level),
                .layer = uint8_t(layer),
            };
            src.texture = t;
            mBlitter.blit(VK_FILTER_LINEAR, dst, dstOffsets, src, srcOffsets);
        }

        srcw = dstw;
        srch = dsth;
    } while ((srcw > 1 || srch > 1) && ++level < t->levels - 1);

    VulkanCommandBuffer* commandBuffer =
            t->getIsProtected() ? &mCommands.getProtected() : &mCommands.get();
    // Here we transition to the whole image to the most likely next layout.
    t->transitionLayout(commandBuffer, t->getPrimaryViewRange(), t->getDefaultLayout());
}

void VulkanDriver::compilePrograms(CompilerPriorityQueue priority,
        CallbackHandler* handler, CallbackHandler::Callback callback, void* user) {
    if (callback) {
        if (mContext.shouldUsePipelineCachePrewarming()) {
            mPipelineCache.addCachePrewarmCallback(handler, callback, user);
        } else {
            scheduleCallback(handler, user, callback);
        }
    }
}

void VulkanDriver::beginRenderPass(Handle<HwRenderTarget> rth, const RenderPassParams& params) {
    FVK_SYSTRACE_SCOPE();

    auto rt = resource_ptr<VulkanRenderTarget>::cast(&mResourceManager, rth);

    // Filament has the expectation that the contents of the swap chain are not preserved on the
    // first render pass. Note however that its contents are often preserved on subsequent render
    // passes, due to multiple views.
    TargetBufferFlags discardStart = params.flags.discardStart;
    fvkmemory::resource_ptr<VulkanSwapChain> swapchain;
    if (rt->isSwapChain()) {
        // There should be no subpasses for the swapchain rendertarget. This is an assumption made
        // to keep the swapchain FBO compatible without too much bookkeeping.
        assert_invariant(params.subpassMask == 0);
        swapchain = mCurrentSwapChain;
        assert_invariant(swapchain);
        if (swapchain->isFirstRenderPass()) {
            if (!acquireNextSwapchainImage()) {
                // We've failed to acquire the next image. Subsequent calls cannot assume the render
                // pass exists.
                mCurrentRenderPass = {};
                return;
            } else {
                discardStart |= TargetBufferFlags::COLOR;
                swapchain->markFirstRenderPass();
            }
        }
    }

    // Note that this needs to come after the acquireNextswapchainImage() above because that path
    // might flush the current command buffer.
    VulkanCommandBuffer* commandBuffer =
            rt->isProtected() ? &mCommands.getProtected() : &mCommands.get();

    // Note that retrieving the extent must come after the acquireNextSwapchainImage() above;
    // otherwise it might be 0.
    VkExtent2D const extent = rt->getExtent();

    assert_invariant(rt == mDefaultRenderTarget || extent.width > 0 && extent.height > 0);

#if FVK_ENABLED(FVK_DEBUG_TEXTURE)
    if (rt->hasDepthStencil()) {
        auto depthStencil = rt->getDepthStencil();
        depthStencil.texture->print();
    }
#endif

    // We need to determine whether the same depth texture is both sampled and set as an attachment.
    // If that's the case, we need to change the layout of the texture to DEPTH_SAMPLER, which is a
    // more general layout. Otherwise, we prefer the DEPTH_ATTACHMENT layout, which is optimal for
    // the non-sampling case.
    VkCommandBuffer const cmdbuffer = commandBuffer->buffer();

    // Scissor is reset with each render pass
    // This also takes care of VUID-vkCmdDrawIndexed-None-07832.
    VkRect2D const scissor{ .offset = { 0, 0 }, .extent = extent };
    vkCmdSetScissor(cmdbuffer, 0, 1, &scissor);

    VulkanLayout currentDepthStencilLayout = VulkanLayout::UNDEFINED;
    TargetBufferFlags clearVal = params.flags.clear;
    TargetBufferFlags discardEndVal = params.flags.discardEnd;
    if (rt->hasDepthStencil()) {
        if (params.readOnlyDepthStencil & RenderPassParams::READONLY_DEPTH) {
            discardEndVal &= ~TargetBufferFlags::DEPTH;
            clearVal &= ~TargetBufferFlags::DEPTH;
        }
        if (params.readOnlyDepthStencil & RenderPassParams::READONLY_STENCIL) {
            discardEndVal &= ~TargetBufferFlags::STENCIL;
            clearVal &= ~TargetBufferFlags::STENCIL;
        }

        VulkanAttachment& depthStencil = rt->getDepthStencil();
        if (depthStencil.texture->isTransientAttachment()) {
            discardEndVal |= TargetBufferFlags::DEPTH_AND_STENCIL;
        }

        currentDepthStencilLayout = VulkanLayout::DEPTH_STENCIL_ATTACHMENT;
    }


    // Create the VkRenderPass or fetch it from cache.

    VulkanFboCache::RenderPassKey const rpkey {
        .base = rt->getBaseRenderPassKey(params.subpassMask),
        .clear = clearVal,
        .discardStart = discardStart,
        .discardEnd = discardEndVal,
        .initialDepthStencilLayout = currentDepthStencilLayout,
        .usesLazilyAllocatedMemory = rt->getUsesLazilyAllocatedMemory(),
    };

    fvkmemory::resource_ptr<VulkanRenderPass> renderPass =
            mFramebufferCache.getRenderPass(rpkey, &mResourceManager);

    mPipelineCache.bindRenderPass(renderPass, 0);

    flushPendingSampledTransitions(rt);

    rt->emitBarriersBeginRenderPass(*commandBuffer);

    // Create the VkFramebuffer or fetch it from cache.
    VulkanFboCache::FboAttachments const& fboAttachments = rt->getFboAttachments();
    fvkmemory::resource_ptr<VulkanFramebuffer> vkfb;
    if (swapchain) {
        // Swapchain framebuffers are owned by the swapchain so that they are never evicted. One is
        // reused for every render pass on a given image since those render passes are compatible.
        vkfb = swapchain->getCurrentFramebuffer();
        if (!vkfb) {
            // Cached framebuffers retain the render target to keep their VkImageView cache keys
            // valid. Swapchain framebuffers are uncached and cleared when attachments change, so
            // they do not need a render target reference.
            vkfb = mFramebufferCache.createFramebuffer(fboAttachments, renderPass,
                    &mResourceManager, {});
            swapchain->setCurrentFramebuffer(vkfb);
        }
    } else {
        vkfb = mFramebufferCache.getFramebuffer(rt, renderPass, &mResourceManager);
    }

    // Assign a label to the framebuffer for debugging purposes.

    if (UTILS_UNLIKELY(mContext.isDebugUtilsNamesEnabled())) {
        auto const topMarker = mCommands.getTopGroupMarker();
        if (!topMarker.empty()) {
            uint64_t fbVk = (uint64_t) vkfb->getVkFramebuffer();
            uint64_t renderPassVk = (uint64_t) renderPass->getVkRenderPass();
            mContext.getDebugUtils().setName(VK_OBJECT_TYPE_FRAMEBUFFER, fbVk, topMarker.c_str());
            mContext.getDebugUtils().setName(VK_OBJECT_TYPE_RENDER_PASS, renderPassVk,
                    topMarker.c_str());
        }
    }

    // The current command buffer now has references to the render target and its attachments.
    commandBuffer->acquire(rt);
    commandBuffer->acquire(renderPass);
    commandBuffer->acquire(vkfb);

    // Populate the structures required for vkCmdBeginRenderPass.
    VkRenderPassBeginInfo renderPassInfo {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = renderPass->getVkRenderPass(),
        .framebuffer = vkfb->getVkFramebuffer(),

        // The renderArea field constrains the LoadOp, but scissoring does not.
        // Therefore, we do not set the scissor rect here, we only need it in draw().
        .renderArea = { .offset = {}, .extent = extent }
    };

    rt->transformClientRectToPlatform(&renderPassInfo.renderArea);

    VkClearValue clearValues[
            MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT + MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT +
            1] = {};
    if (clearVal != TargetBufferFlags::NONE) {
        // NOTE: clearValues must be populated in the same order as the attachments array in
        // VulkanFboCache::getFramebuffer. Values must be provided regardless of whether Vulkan is
        // actually clearing that particular target.
        uint32_t colorIdx = 0;
        for (int i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
            if (fboAttachments.color[i]) {
                VkClearValue &clearValue = clearValues[renderPassInfo.clearValueCount++];
                // VkClearColorValue is a union the driver reads according to the attachment's
                // format. Dispatch on the kind cached on the render target at construction time.
                // Writing the wrong arm produces silent corruption.
                switch (rt->getColorClearKind(colorIdx++)) {
                    case VulkanRenderTarget::ColorClearKind::Float: {
                        clearValue.color.float32[0] = static_cast<float>(params.clearColor[0]);
                        clearValue.color.float32[1] = static_cast<float>(params.clearColor[1]);
                        clearValue.color.float32[2] = static_cast<float>(params.clearColor[2]);
                        clearValue.color.float32[3] = static_cast<float>(params.clearColor[3]);
                        break;
                    }
                    case VulkanRenderTarget::ColorClearKind::SignedInt: {
                        clearValue.color.int32[0] = static_cast<int32_t>(params.clearColor[0]);
                        clearValue.color.int32[1] = static_cast<int32_t>(params.clearColor[1]);
                        clearValue.color.int32[2] = static_cast<int32_t>(params.clearColor[2]);
                        clearValue.color.int32[3] = static_cast<int32_t>(params.clearColor[3]);
                        break;
                    }
                    case VulkanRenderTarget::ColorClearKind::UnsignedInt: {
                        clearValue.color.uint32[0] = static_cast<uint32_t>(params.clearColor[0]);
                        clearValue.color.uint32[1] = static_cast<uint32_t>(params.clearColor[1]);
                        clearValue.color.uint32[2] = static_cast<uint32_t>(params.clearColor[2]);
                        clearValue.color.uint32[3] = static_cast<uint32_t>(params.clearColor[3]);
                        break;
                    }
                }
            }
        }
        // Resolve attachments are not cleared but still have entries in the list, so skip over them.
        for (int i = 0; i < MRT::MAX_SUPPORTED_RENDER_TARGET_COUNT; i++) {
            if (rpkey.base.needsResolveMask & (1u << i)) {
                renderPassInfo.clearValueCount++;
            }
        }
        if (fboAttachments.depthStencil) {
            VkClearValue &clearValue = clearValues[renderPassInfo.clearValueCount++];
            clearValue.depthStencil = {(float) params.clearDepth, params.clearStencil};
        }
        renderPassInfo.pClearValues = &clearValues[0];
    }

    vkCmdBeginRenderPass(cmdbuffer, &renderPassInfo, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport viewport = {
        .x = (float) params.viewport.left,
        .y = (float) params.viewport.bottom,
        .width = (float) params.viewport.width,
        .height = (float) params.viewport.height,
        .minDepth = params.depthRange.near,
        .maxDepth = params.depthRange.far
    };

    rt->transformViewportToPlatform(&viewport);
    vkCmdSetViewport(cmdbuffer, 0, 1, &viewport);

    mCurrentRenderPass = {
        .commandBuffer = commandBuffer,
        .renderTarget = rt,
        .renderPass = renderPass,
        .params = params,
        .currentSubpass = 0,
    };
}

void VulkanDriver::endRenderPass(int) {
    FVK_SYSTRACE_SCOPE();
    if (skipDueToEmptyRenderPass()) {
        return;
    }

    VkCommandBuffer cmdbuffer = mCurrentRenderPass.commandBuffer->buffer();
    vkCmdEndRenderPass(cmdbuffer);

    auto rt = mCurrentRenderPass.renderTarget;
    assert_invariant(rt);

    // Since we might soon be sampling from the render target that we just wrote to, we need a
    // pipeline barrier between framebuffer writes and shader reads.
    rt->emitBarriersEndRenderPass(*mCurrentRenderPass.commandBuffer);

    mCurrentRenderPass.renderTarget = {};
    mCurrentRenderPass.renderPass = {};
    mCurrentRenderPass.commandBuffer = nullptr;

    mPipelineCache.resetBoundDynamicState();
    mPipelineCache.unbindRenderPass();
}

void VulkanDriver::nextSubpass(int) {
    if (skipDueToEmptyRenderPass()) {
        return;
    }

    FILAMENT_CHECK_PRECONDITION(mCurrentRenderPass.currentSubpass == 0)
            << "Only two subpasses are currently supported.";

    auto renderTarget = mCurrentRenderPass.renderTarget;
    assert_invariant(renderTarget);
    assert_invariant(mCurrentRenderPass.params.subpassMask);

    vkCmdNextSubpass(mCurrentRenderPass.commandBuffer->buffer(),
            VK_SUBPASS_CONTENTS_INLINE);

    mPipelineCache.bindRenderPass(mCurrentRenderPass.renderPass,
            ++mCurrentRenderPass.currentSubpass);

    if (mCurrentRenderPass.params.subpassMask & 0x1) {
        VulkanAttachment& subpassInput = renderTarget->getColor(0);
        mDescriptorSetCache.updateInputAttachment({}, subpassInput);
    }
}

bool VulkanDriver::isCompositorTimingSupported() {
    return mPlatform->isCompositorTimingSupported();
}

bool VulkanDriver::queryCompositorTiming(Handle<HwSwapChain> const swapChain,
        CompositorTiming* outCompositorTiming) {
    // this is a synchronous call
    if (!swapChain) {
        return false;
    }

    HandleId const id = swapChain.getId();
    utils::UniqueLock lock(mTiming.lock);
    auto& swapchains = mTiming.nativeSwapchains;
    if (auto itr = swapchains.find(id); itr != swapchains.end()) {
        lock.unlock();
        return mPlatform->queryCompositorTiming(itr->second, outCompositorTiming);
    }
    return false;
}

bool VulkanDriver::queryFrameTimestamps(Handle<HwSwapChain> const swapChain, uint64_t const frameId,
        FrameTimestamps* outFrameTimestamps) {
    // this is a synchronous call
    if (!swapChain) {
        return false;
    }
    HandleId const id = swapChain.getId();
    utils::UniqueLock lock(mTiming.lock);
    auto& swapchains = mTiming.nativeSwapchains;
    if (auto itr = swapchains.find(id); itr != swapchains.end()) {
        lock.unlock();
        return mPlatform->queryFrameTimestamps(itr->second, frameId, outFrameTimestamps);
    }
    return false;
}

void VulkanDriver::makeCurrent(Handle<HwSwapChain> drawSch, Handle<HwSwapChain> readSch) {
    FVK_SYSTRACE_SCOPE();

    ASSERT_PRECONDITION_NON_FATAL(drawSch == readSch,
            "Vulkan driver does not support distinct draw/read swap chains.");

    // Before we can render into the new swapchain, we need to make sure the default render target
    // releases its old bound swapchain image.
    mDefaultRenderTarget->releaseSwapchain();

    resource_ptr<VulkanSwapChain> swapChain =
            resource_ptr<VulkanSwapChain>::cast(&mResourceManager, drawSch);
    mCurrentSwapChain = swapChain;

    if (mAcquireSwapChainInMakeCurrent) {
        acquireNextSwapchainImage();
    }
}

void VulkanDriver::commit(Handle<HwSwapChain> sch) {
    FVK_SYSTRACE_SCOPE();

    auto swapChain = resource_ptr<VulkanSwapChain>::cast(&mResourceManager, sch);

    // Present the backbuffer after the most recent command buffer submission has finished.
    swapChain->present(*this);
}

void VulkanDriver::setPushConstant(backend::ShaderStage stage, uint8_t index,
        backend::PushConstantVariant value) {
    if (skipDueToEmptyRenderPass()) {
        return;
    }
    assert_invariant(mPipelineState.program && "Expect a program when writing to push constants");
    assert_invariant(mCurrentRenderPass.commandBuffer && "Should be called within a renderpass");
    mPipelineState.program->writePushConstant(mCurrentRenderPass.commandBuffer->buffer(),
            mPipelineState.pipelineLayout, stage, index, value);
}

void VulkanDriver::insertEventMarker(char const* string) {
    mCommands.insertEventMarker(string, strlen(string));
}

void VulkanDriver::pushGroupMarker(char const* string) {
    // Turns out all the markers are 0-terminated, so we can just pass it without len.
    mCommands.pushGroupMarker(string);
    FVK_ALWAYS_ON_SYSTRACE_CONTEXT();
    FVK_ALWAYS_ON_SYSTRACE_START(string);
}

void VulkanDriver::popGroupMarker(int) {
    mCommands.popGroupMarker();
    FVK_ALWAYS_ON_SYSTRACE_CONTEXT();
    FVK_ALWAYS_ON_SYSTRACE_END();
}

void VulkanDriver::startCapture(int) {}

void VulkanDriver::stopCapture(int) {}

void VulkanDriver::readPixels(Handle<HwRenderTarget> src, uint32_t x, uint32_t y, uint32_t width,
        uint32_t height, PixelBufferDescriptor&& pbd) {
    auto srcTarget = resource_ptr<VulkanRenderTarget>::cast(&mResourceManager, src);
    bool const isDepthStencil = pbd.format == PixelDataFormat::DEPTH_COMPONENT ||
            pbd.format == PixelDataFormat::DEPTH_STENCIL;
    // If readPixels targets an acquired swapchain color image that has not yet been transitioned
    // into a renderable layout (e.g. early acquire -> readPixels before render, or after an
    // earlier offscreen flush already consumed imageReadySemaphore) or still has an unconsumed
    // acquire semaphore with nothing recorded, pre-transition to TRANSFER_SRC on mCommands with
    // minSrcStage = TRANSFER_BIT so endCommandRecording() chains with either the widened acquire
    // wait or mLastSubmit's TRANSFER_BIT wait before VulkanReadPixels runs.
    if (srcTarget == mDefaultRenderTarget && !isDepthStencil && srcTarget->isSwapchainBound()) {
        VulkanAttachment srcAttachment = srcTarget->getColor(0);
        VulkanLayout const oldLayout = srcAttachment.getLayout();
        if (oldLayout == VulkanLayout::UNDEFINED || oldLayout == VulkanLayout::PRESENT ||
                (mCommands.hasInjectedDependency() && !mCommands.isRecording())) {
            if (mCommands.hasInjectedDependency()) {
                mCommands.widenInjectedDependencyWaitStage(VK_PIPELINE_STAGE_TRANSFER_BIT);
            }
            VulkanCommandBuffer& cmd =
                    srcTarget->isProtected() ? mCommands.getProtected() : mCommands.get();
            srcAttachment.texture->transitionLayout(&cmd, srcAttachment.getSubresourceRange(),
                    VulkanLayout::TRANSFER_SRC, VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
    }
    endCommandRecording();
    mReadPixels.run(srcTarget, x, y, width, height, std::move(pbd));
}

void VulkanDriver::readTexture(Handle<HwTexture> src, uint8_t level, uint16_t layer, uint32_t x,
        uint32_t y, uint32_t width, uint32_t height, PixelBufferDescriptor&& pbd) {
    auto srcTexture = resource_ptr<VulkanTexture>::cast(&mResourceManager, src);

    // Currently, we don't support 3D textures since pbd doesn't support it.
    assert_invariant(srcTexture->target != SamplerType::SAMPLER_3D);

    endCommandRecording();
    mReadPixels.run(srcTexture, level, layer, x, y, width, height, std::move(pbd));
}

void VulkanDriver::readBufferSubData(backend::BufferObjectHandle boh,
        uint32_t offset, uint32_t size, backend::BufferDescriptor&& p) {
    // TODO: implement readBufferSubData
    scheduleDestroy(std::move(p));
}

void VulkanDriver::resolve(
        Handle<HwTexture> dst, uint8_t srcLevel, uint8_t srcLayer,
        Handle<HwTexture> src, uint8_t dstLevel, uint8_t dstLayer) {
    FVK_SYSTRACE_SCOPE();

    FILAMENT_CHECK_PRECONDITION(!mCurrentRenderPass.renderPass)
            << "resolve() cannot be invoked inside a render pass.";

    auto srcTexture = resource_ptr<VulkanTexture>::cast(&mResourceManager, src);
    auto dstTexture = resource_ptr<VulkanTexture>::cast(&mResourceManager, dst);

    assert_invariant(srcTexture);
    assert_invariant(dstTexture);

    FILAMENT_CHECK_PRECONDITION(
            dstTexture->width == srcTexture->width && dstTexture->height == srcTexture->height)
            << "invalid resolve: src and dst sizes don't match";

    FILAMENT_CHECK_PRECONDITION(srcTexture->samples > 1 && dstTexture->samples == 1)
            << "invalid resolve: src.samples=" << +srcTexture->samples
            << ", dst.samples=" << +dstTexture->samples;

    FILAMENT_CHECK_PRECONDITION(srcTexture->format == dstTexture->format)
            << "src and dst texture format don't match";

    FILAMENT_CHECK_PRECONDITION(!isDepthFormat(srcTexture->format))
            << "can't resolve depth formats";

    FILAMENT_CHECK_PRECONDITION(!isStencilFormat(srcTexture->format))
            << "can't resolve stencil formats";

    FILAMENT_CHECK_PRECONDITION(any(dstTexture->usage & TextureUsage::BLIT_DST))
            << "texture doesn't have BLIT_DST";

    FILAMENT_CHECK_PRECONDITION(any(srcTexture->usage & TextureUsage::BLIT_SRC))
            << "texture doesn't have BLIT_SRC";

    mBlitter.resolve(
            { .texture = dstTexture, .level = dstLevel, .layer = dstLayer },
            { .texture = srcTexture, .level = srcLevel, .layer = srcLayer });
}

void VulkanDriver::blit(
        Handle<HwTexture> dst, uint8_t srcLevel, uint8_t srcLayer, math::uint2 dstOrigin,
        Handle<HwTexture> src, uint8_t dstLevel, uint8_t dstLayer, math::uint2 srcOrigin,
        math::uint2 size) {
    FVK_SYSTRACE_SCOPE();

    FILAMENT_CHECK_PRECONDITION(!mCurrentRenderPass.renderPass)
            << "blit() cannot be invoked inside a render pass.";

    auto srcTexture = resource_ptr<VulkanTexture>::cast(&mResourceManager, src);
    auto dstTexture = resource_ptr<VulkanTexture>::cast(&mResourceManager, dst);

    FILAMENT_CHECK_PRECONDITION(any(dstTexture->usage & TextureUsage::BLIT_DST))
            << "texture doesn't have BLIT_DST";

    FILAMENT_CHECK_PRECONDITION(any(srcTexture->usage & TextureUsage::BLIT_SRC))
            << "texture doesn't have BLIT_SRC";

    FILAMENT_CHECK_PRECONDITION(srcTexture->format == dstTexture->format)
            << "src and dst texture format don't match";

    // The Y inversion below makes it so that Vk matches GL and Metal.

    auto const srcLeft   = int32_t(srcOrigin.x);
    auto const dstLeft   = int32_t(dstOrigin.x);
    auto const srcTop    = int32_t(srcTexture->height - (srcOrigin.y + size.y));
    auto const dstTop    = int32_t(dstTexture->height - (dstOrigin.y + size.y));
    auto const srcRight  = int32_t(srcOrigin.x + size.x);
    auto const dstRight  = int32_t(dstOrigin.x + size.x);
    auto const srcBottom = int32_t(srcTop + size.y);
    auto const dstBottom = int32_t(dstTop + size.y);
    VkOffset3D const srcOffsets[2] = { { srcLeft, srcTop, 0 }, { srcRight, srcBottom, 1 }};
    VkOffset3D const dstOffsets[2] = { { dstLeft, dstTop, 0 }, { dstRight, dstBottom, 1 }};

    // no scaling guaranteed
    mBlitter.blit(VK_FILTER_NEAREST,
            { .texture = dstTexture, .level = dstLevel, .layer = dstLayer }, dstOffsets,
            { .texture = srcTexture, .level = srcLevel, .layer = srcLayer }, srcOffsets);
}

void VulkanDriver::blitDEPRECATED(TargetBufferFlags buffers,
        Handle<HwRenderTarget> dst, Viewport dstRect,
        Handle<HwRenderTarget> src, Viewport srcRect,
        SamplerMagFilter filter) {
    FVK_SYSTRACE_SCOPE();

    // Note: blitDEPRECATED is only used for Renderer::copyFrame()

    FILAMENT_CHECK_PRECONDITION(!mCurrentRenderPass.renderPass)
            << "blitDEPRECATED() cannot be invoked inside a render pass.";

    FILAMENT_CHECK_PRECONDITION(buffers == TargetBufferFlags::COLOR0)
            << "blitDEPRECATED only supports COLOR0";

    FILAMENT_CHECK_PRECONDITION(
            srcRect.left >= 0 && srcRect.bottom >= 0 && dstRect.left >= 0 && dstRect.bottom >= 0)
            << "Source and destination rects must be positive.";

    auto dstTarget = resource_ptr<VulkanRenderTarget>::cast(&mResourceManager, dst);
    auto srcTarget = resource_ptr<VulkanRenderTarget>::cast(&mResourceManager, src);

    // This is a valid use of the api.  We need to make sure that the swapchain image has been
    // acquired and associated with the default render target. It's okay to call
    // acquireNextSwapchainImage() even if a swapchain image has already been bound to the default
    // render target.
    VkPipelineStageFlags dstMinSrcStage = 0;
    if (dstTarget == mDefaultRenderTarget) {
        if (!acquireNextSwapchainImage()) {
            return;
        }
        // Swapchain acquire waits at COLOR_ATTACHMENT_OUTPUT_BIT by default, so widen the wait
        // stage and chain the transition with TRANSFER_BIT when blitting directly into it.
        mCommands.widenInjectedDependencyWaitStage(VK_PIPELINE_STAGE_TRANSFER_BIT);
        dstMinSrcStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }

    VkFilter const vkfilter = (filter == SamplerMagFilter::NEAREST) ?
            VK_FILTER_NEAREST : VK_FILTER_LINEAR;

    // The Y inversion below makes it so that Vk matches GL and Metal.

    VkExtent2D const srcExtent = srcTarget->getExtent();
    VkExtent2D const dstExtent = dstTarget->getExtent();

    auto const dstLeft   = int32_t(dstRect.left);
    auto const srcLeft   = int32_t(srcRect.left);
    auto const dstTop    = int32_t(dstExtent.height - (dstRect.bottom + dstRect.height));
    auto const srcTop    = int32_t(srcExtent.height - (srcRect.bottom + srcRect.height));
    auto const dstRight  = int32_t(dstRect.left + dstRect.width);
    auto const srcRight  = int32_t(srcRect.left + srcRect.width);
    auto const dstBottom = int32_t(dstTop + dstRect.height);
    auto const srcBottom = int32_t(srcTop + srcRect.height);
    VkOffset3D const srcOffsets[2] = { { srcLeft, srcTop, 0 }, { srcRight, srcBottom, 1 }};
    VkOffset3D const dstOffsets[2] = { { dstLeft, dstTop, 0 }, { dstRight, dstBottom, 1 }};

    auto const& dstAttachment = dstTarget->getColor(0);
    auto const& srcAttachment = srcTarget->getColor(0);

    if (srcAttachment.texture->samples > 1) {
        mBlitter.resolve(dstAttachment, srcAttachment, dstMinSrcStage);
    } else {
        mBlitter.blit(vkfilter, dstAttachment, dstOffsets, srcAttachment, srcOffsets,
                dstMinSrcStage);
    }
}

void VulkanDriver::bindPipeline(PipelineState const& pipelineState) {
    // This resets all of the pipeline states; the most relevant (needing reset) is .bindInDraw.
    mPipelineState = {};

    auto& setLayouts = pipelineState.pipelineLayout.setLayout;
    DescriptorSetLayoutHandleList layoutHandles;
    uint8_t layoutCount = 0;
    std::transform(setLayouts.begin(), setLayouts.end(), layoutHandles.begin(),
            [&](auto const& handle) -> resource_ptr<VulkanDescriptorSetLayout> {
                if (!handle) {
                    return {};
                }
                layoutCount++;
                return resource_ptr<VulkanDescriptorSetLayout>::cast(&mResourceManager, handle);
            });

    constexpr uint8_t descriptorSetMaskTable[5] = {0x0, 0x1, 0x3, 0x7, 0xF};
    static_assert(MAX_DESCRIPTOR_SET_COUNT + 1 == sizeof(descriptorSetMaskTable));
    fvkutils::DescriptorSetMask const descriptorSetMask =
            fvkutils::DescriptorSetMask(descriptorSetMaskTable[layoutCount]);

    if (mAppState.hasExternalSamplers()) {
        auto const haveExternalSamplers = [&](auto layoutHandle) {
            if (!layoutHandle) {
                return false;
            }
            return layoutHandle->hasExternalSamplers();
        };
        if (std::any_of(layoutHandles.begin(), layoutHandles.end(), haveExternalSamplers)) {
            BindInDrawBundle bundle = {
                .pipelineState = pipelineState,
                .descriptorSetMask = descriptorSetMask,
            };
            mPipelineState.bindInDraw = { true, bundle };
            return;
        }
    }

    // The normal, non-external sampler path
    using VkDescriptorSetLayoutArray = VulkanPipelineLayoutCache::DescriptorSetLayoutArray;
    VkDescriptorSetLayoutArray vkLayouts;
    std::transform(layoutHandles.begin(), layoutHandles.end(), vkLayouts.begin(),
            [](auto const& layout) -> VkDescriptorSetLayout {
                if (!layout) {
                    return VK_NULL_HANDLE;
                }
                return layout->getVkLayout();
            });
    auto program = resource_ptr<VulkanProgram>::cast(&mResourceManager, pipelineState.program);
    auto pipelineLayout = mPipelineLayoutCache.getLayout(vkLayouts, program);
    bindPipelineImpl(pipelineState, pipelineLayout, descriptorSetMask);
}

void VulkanDriver::bindPipelineImpl(PipelineState const& pipelineState,
        VkPipelineLayout pipelineLayout, fvkutils::DescriptorSetMask descriptorSetMask) {
    FVK_SYSTRACE_SCOPE();
    if (skipDueToEmptyRenderPass()) {
        return;
    }

    auto commands = mCurrentRenderPass.commandBuffer;
    auto vbi = resource_ptr<VulkanVertexBufferInfo>::cast(&mResourceManager,
            pipelineState.vertexBufferInfo);

    RasterState const& rasterState = pipelineState.rasterState;
    PolygonOffset const& depthOffset = pipelineState.polygonOffset;

    auto program = resource_ptr<VulkanProgram>::cast(&mResourceManager, pipelineState.program);
    commands->acquire(program);

    // Update the VK raster state.
    auto rt = mCurrentRenderPass.renderTarget;

    VulkanPipelineCache::RasterState const vulkanRasterState{
        .cullMode = fvkutils::getCullMode(rasterState.culling),
        .frontFace = fvkutils::getFrontFace(rasterState.inverseFrontFaces),
        .depthBiasEnable = (depthOffset.constant || depthOffset.slope) ? true : false,
        .blendEnable = rasterState.hasBlending(),
        .depthWriteEnable = rasterState.depthWrite,
        .alphaToCoverageEnable = rasterState.alphaToCoverage,
        .srcColorBlendFactor = fvkutils::getBlendFactor(rasterState.blendFunctionSrcRGB),
        .dstColorBlendFactor = fvkutils::getBlendFactor(rasterState.blendFunctionDstRGB),
        .srcAlphaBlendFactor = fvkutils::getBlendFactor(rasterState.blendFunctionSrcAlpha),
        .dstAlphaBlendFactor = fvkutils::getBlendFactor(rasterState.blendFunctionDstAlpha),
        .colorWriteMask = (VkColorComponentFlags) (rasterState.colorWrite ? 0xf : 0x0),
        .rasterizationSamples = rt->getSamples(),
        .depthClamp = rasterState.depthClamp,
        .colorTargetCount = rt->getColorTargetCount(mCurrentRenderPass),
        .colorBlendOp = rasterState.blendEquationRGB,
        .alphaBlendOp = rasterState.blendEquationAlpha,
        .depthCompareOp = rasterState.depthFunc,
        .depthBiasConstantFactor = depthOffset.constant,
        .depthBiasSlopeFactor = depthOffset.slope,
    };

    // unfortunately in Vulkan the topology is per pipeline
    VkPrimitiveTopology const topology =
            fvkutils::getPrimitiveTopology(pipelineState.primitiveType);

    // Declare fixed-size arrays that get passed to the pipeCache and to vkCmdBindVertexBuffers.
    VkVertexInputAttributeDescription const* attribDesc = vbi->getAttribDescriptions();
    VkVertexInputBindingDescription const* bufferDesc =  vbi->getBufferDescriptions();

    // Push state changes to the VulkanPipelineCache instance. This is fast and does not make VK calls.
    mPipelineCache.bindProgram(program);
    mPipelineCache.bindRasterState(vulkanRasterState);
    mPipelineCache.bindStencilState(pipelineState.stencilState);
    mPipelineCache.bindPrimitiveTopology(topology);
    mPipelineCache.bindVertexArray(attribDesc, bufferDesc, vbi->getAttributeCount());

    // Note that we cannot reinit mPipeline because the .bindInDraw metadata that needs to carry
    // over even on bind.
    mPipelineState.program = program;
    mPipelineState.pipelineLayout = pipelineLayout;
    mPipelineState.descriptorSetMask = descriptorSetMask;

    mPipelineCache.bindLayout(pipelineLayout);
    mPipelineCache.bindPipeline(mCurrentRenderPass.commandBuffer);
}

void VulkanDriver::bindRenderPrimitive(Handle<HwRenderPrimitive> rph) {
    FVK_SYSTRACE_SCOPE();

    mRenderPrimitiveState.bound = false;
    if (UTILS_VERY_UNLIKELY(skipDueToEmptyRenderPass())) {
        return;
    }

    auto prim = resource_ptr<VulkanRenderPrimitive>::cast(&mResourceManager, rph);

    if (UTILS_VERY_UNLIKELY(!prim->vertexBuffer->isValid())) {
        return;
    }
    // This determines whether a draw call will be made or not.
    mRenderPrimitiveState.bound = true;

    VulkanCommandBuffer* commands = mCurrentRenderPass.commandBuffer;
    VkCommandBuffer cmdbuffer = commands->buffer();
    commands->acquire(prim);

    // Record that this command buffer reads the vertex and index buffers. This keeps their memory
    // alive while the command buffer is in flight, and tells loadFromCpu() not to memcpy into them
    // (and to issue a barrier) until the command buffer is done.
    auto const& ageCounter = mCommands.getAgeCounter();
    prim->vertexBuffer->referencedBy(*commands, ageCounter);
    if (prim->indexBuffer) {
        prim->indexBuffer->referencedBy(*commands, ageCounter);
    }

    // This *must* match the VulkanVertexBufferInfo that was bound in bindPipeline(). But we want
    // to allow to call this before bindPipeline(), so the validation can only happen in draw()
    auto vbi = prim->vertexBuffer->vbi;

    uint32_t const bufferCount = vbi->getAttributeCount();
    VkDeviceSize const* offsets = vbi->getOffsets();
    VkBuffer const* buffers = prim->vertexBuffer->getVkBuffers();

    // Next bind the vertex buffers and index buffer. One potential performance improvement is to
    // avoid rebinding these if they are already bound, but since we do not (yet) support subranges
    // it would be rare for a client to make consecutive draw calls with the same render primitive.
    // Both bindings are conditional: attribute-less primitives have 0 vertex buffers, and
    // non-indexed primitives have no IndexBuffer at all.
    if (bufferCount > 0) {
        vkCmdBindVertexBuffers(cmdbuffer, 0, bufferCount, buffers, offsets);
    }
    if (prim->indexBuffer) {
        vkCmdBindIndexBuffer(cmdbuffer, prim->indexBuffer->getVkBuffer(), 0,
                prim->indexBuffer->indexType);
    }
}

void VulkanDriver::bindDescriptorSet(
        backend::DescriptorSetHandle dsh,
        backend::descriptor_set_t setIndex,
        backend::DescriptorSetOffsetArray&& offsets) {
    if (dsh) {
        auto set = resource_ptr<VulkanDescriptorSet>::cast(&mResourceManager, dsh);

        // If the set has binded texture that requires an immutable sampler,
        // a new DescriptorSetLayout must be created otherwise use the default layout.
        if (set->isLayoutDirty) {
            mExternalImageManager.updateSetAndLayout(set);
            set->isLayoutDirty = false;
        }
        mDescriptorSetCache.bind(setIndex, set, std::move(offsets));

        if (set->isAnExternalSamplerBound) {
            auto const& bindInDrawBundle = mPipelineState.bindInDraw.second;
            // The set index being bound has already been bound or will be bound. If it's already
            // been bound and this set has external samplers, we do the doBindindraw block in
            // draw2() again. Because this set might potentially cause a new pipelineLayout
            // (therefore pipeline) to be bound.
            if (bindInDrawBundle.descriptorSetMask[setIndex]) {
                // TODO: Only do bindInDraw if the previous bounded layout at `setIndex` is the
                // different.
                mPipelineState.bindInDraw.first = true;
            }
        }
    } else {
        mDescriptorSetCache.unbind(setIndex);
    }
}

void VulkanDriver::prepareDraw() {
    if (skipDueToEmptyRenderPass()) {
        return;
    }

    auto const& [doBindInDraw, bundle] = mPipelineState.bindInDraw;
    if (doBindInDraw) {
        // Create the new pipeline layout from the current bounded descriptor sets.
        // The layout of the descriptor sets at this point should have the final one taking into account
        // the external samplers.
        //
        // The final layouts of the descriptor sets are regenerated as needed at `bindDescriptorSet`.
        VulkanDescriptorSetCache::DescriptorSetArray const& stashedSets =
                mDescriptorSetCache.getStashedSets();
        VulkanDescriptorSetLayout::DescriptorSetLayoutArray vklayouts;
        for (size_t i = 0; i < stashedSets.size(); i++) {
            if (!stashedSets[i]) {
                vklayouts[i] = VK_NULL_HANDLE;
                continue;
            }

            vklayouts[i] = stashedSets[i]->boundLayout;
        }
        auto program =
                resource_ptr<VulkanProgram>::cast(&mResourceManager, bundle.pipelineState.program);
        VkPipelineLayout const pipelineLayout = mPipelineLayoutCache.getLayout(vklayouts, program);
        if (pipelineLayout != mPipelineState.pipelineLayout) {
            bindPipelineImpl(bundle.pipelineState, pipelineLayout, bundle.descriptorSetMask);
            // Any push constants received while the layout was null were not written out. They were
            // added to a list of pending constants, so we'll flush them now.
            // Further push constant updates after the pipeline is bound will immediately set
            // the constants because the layout is non-null (see VulkanProgram::writePushConstant).
            program->flushPushConstants(pipelineLayout);
        }
        mPipelineState.bindInDraw.first = false;
    }
    VulkanCommandBuffer* commands = mCurrentRenderPass.commandBuffer;
    mDescriptorSetCache.commit(commands, mPipelineState.pipelineLayout,
            mPipelineState.descriptorSetMask);
}

void VulkanDriver::draw2(uint32_t indexOffset, uint32_t indexCount, uint32_t instanceCount) {
    FVK_SYSTRACE_SCOPE();

    // Don't draw if no render primitive has been bound
    if (UTILS_VERY_UNLIKELY(!mRenderPrimitiveState.bound)) {
        return;
    }

    prepareDraw();

    // Finally, make the actual draw call. TODO: support subranges
    uint32_t const firstIndex = indexOffset;
    constexpr int32_t vertexOffset = 0;
    constexpr uint32_t firstInstId = 0;
    VkCommandBuffer cmdbuffer = mCurrentRenderPass.commandBuffer->buffer();

    vkCmdDrawIndexed(cmdbuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstId);
}

void VulkanDriver::drawArrays(uint32_t vertexOffset, uint32_t vertexCount,
        uint32_t instanceCount) {
    FVK_SYSTRACE_SCOPE();
    prepareDraw();

    constexpr uint32_t firstInstId = 0;
    VkCommandBuffer cmdbuffer = mCurrentRenderPass.commandBuffer->buffer();

    vkCmdDraw(cmdbuffer, vertexCount, instanceCount, vertexOffset, firstInstId);
}

void VulkanDriver::draw(PipelineState state, Handle<HwRenderPrimitive> rph,
        uint32_t const indexOffset, uint32_t const indexCount, uint32_t const instanceCount) {
    auto rp = resource_ptr<VulkanRenderPrimitive>::cast(&mResourceManager, rph);
    state.primitiveType = rp->type;
    state.vertexBufferInfo = Handle<HwVertexBufferInfo>(rp->vertexBuffer->vbi.id());
    bindPipeline(state);
    bindRenderPrimitive(rph);
    draw2(indexOffset, indexCount, instanceCount);
}

void VulkanDriver::dispatchCompute(Handle<HwProgram> program, math::uint3 workGroupCount) {
    // FIXME: implement me
}

void VulkanDriver::scissor(Viewport scissorBox) {
    if (skipDueToEmptyRenderPass()) {
        return;
    }

    VkCommandBuffer cmdbuffer = mCurrentRenderPass.commandBuffer->buffer();

    // TODO: it's a common case that scissor() is called with (0, 0, maxint, maxint)
    //       we should maybe have a fast path for this and avoid vkCmdSetScissor() if possible

    // Set scissoring.
    // clamp left-bottom to 0,0 and avoid overflows
    constexpr int32_t maxvali  = std::numeric_limits<int32_t>::max();
    constexpr uint32_t maxvalu  = std::numeric_limits<int32_t>::max();
    int32_t l = scissorBox.left;
    int32_t b = scissorBox.bottom;
    uint32_t w = std::min(maxvalu, scissorBox.width);
    uint32_t h = std::min(maxvalu, scissorBox.height);
    int32_t r = (l > int32_t(maxvalu - w)) ? maxvali : l + int32_t(w);
    int32_t t = (b > int32_t(maxvalu - h)) ? maxvali : b + int32_t(h);
    l = std::max(0, l);
    b = std::max(0, b);
    assert_invariant(r >= l && t >= b);
    VkRect2D scissor{
            .offset = { l, b },
            .extent = { uint32_t(r - l), uint32_t(t - b) }
    };

    auto rt = mCurrentRenderPass.renderTarget;
    rt->transformClientRectToPlatform(&scissor);
    vkCmdSetScissor(cmdbuffer, 0, 1, &scissor);
}

void VulkanDriver::beginTimerQuery(Handle<HwTimerQuery> tqh) {
    if (!tqh) {
        return;
    }
    auto vtq = resource_ptr<VulkanTimerQuery>::cast(&mResourceManager, tqh);
    mQueryManager.beginQuery(&(mCommands.get()), vtq);
}

void VulkanDriver::endTimerQuery(Handle<HwTimerQuery> tqh) {
    if (!tqh) {
        return;
    }
    auto vtq = resource_ptr<VulkanTimerQuery>::cast(&mResourceManager, tqh);
    mQueryManager.endQuery(&(mCommands.get()), vtq);
}

void VulkanDriver::queueCommandAsyncR(AsyncCallId jobId, utils::Invocable<void()>&& command,
        CallbackHandler* handler, AsyncCallback const callback, void* user) {
    assert_invariant(getJobQueue());
    getJobQueue()->push([command = std::move(command),
            completion = AsyncCompletion(this, handler, callback, user)]() mutable {
        if (command) {
            command();
        }
        completion.schedule(AsyncCallStatus::COMPLETED);
    }, jobId);
}

bool VulkanDriver::cancelAsyncJob(AsyncCallId jobId) {
    assert_invariant(getJobQueue());
    return getJobQueue()->cancel(jobId);
}

void VulkanDriver::debugCommandBegin(CommandStream* cmds, bool synchronous, const char* methodName) noexcept {
    DriverBase::debugCommandBegin(cmds, synchronous, methodName);
#ifndef NDEBUG
    static const std::set<std::string_view> OUTSIDE_COMMANDS = {
        "loadUniformBuffer",
        "updateBufferObject",
        "updateIndexBuffer",
        "update3DImage",
    };
    static const std::string_view BEGIN_COMMAND = "beginRenderPass";
    static const std::string_view END_COMMAND = "endRenderPass";
    static bool inRenderPass = false; // for debug only
    const std::string_view command{ methodName };
    if (command == BEGIN_COMMAND) {
        assert_invariant(!inRenderPass);
        inRenderPass = true;
    } else if (command == END_COMMAND) {
        assert_invariant(inRenderPass);
        inRenderPass = false;
    } else if (inRenderPass && OUTSIDE_COMMANDS.find(command) != OUTSIDE_COMMANDS.end()) {
        FVK_LOGE << command.data() << " issued inside a render pass.";
    }
#endif
}

void VulkanDriver::resetState(int) {
}

void VulkanDriver::endCommandRecording() {
    mCommands.flush();
    invalidateBoundState();
}

void VulkanDriver::invalidateBoundState() {
    mPipelineCache.resetBoundPipeline();
    mDescriptorSetCache.resetCachedState();
}

void VulkanDriver::flushPendingSampledTransitions(resource_ptr<VulkanRenderTarget> const& rt) {
    if (UTILS_LIKELY(mPendingSampledTransitions.empty())) {
        return;
    }

    VulkanRenderTarget const* activeRt = rt ? rt.get() : nullptr;
    size_t writeIdx = 0;
    for (size_t i = 0, count = mPendingSampledTransitions.size(); i < count; ++i) {
        auto& tex = mPendingSampledTransitions[i];
        // Drop unreferenced textures (only held by this queue) without recording barriers.
        if (tex->getCount() == 1) {
            tex->setPendingSampledTransition(false);
            continue;
        }

        bool deferredAny = false;
        VulkanLayout const samplerLayout = tex->getSamplerLayout();
        if (samplerLayout != VulkanLayout::UNDEFINED) {
            auto const& range = tex->getPrimaryViewRange();
            if (tex->hasUndefinedSubresources(range)) {
                tex->transitionUndefinedSubresources(mCommands, range, samplerLayout, activeRt,
                        &deferredAny);
            }
        }

        if (deferredAny) {
            // At least one UNDEFINED subresource overlaps an active attachment of `rt`; keep
            // queued until a pass where it is no longer attached.
            if (writeIdx != i) {
                mPendingSampledTransitions[writeIdx] = std::move(tex);
            }
            writeIdx++;
            continue;
        }

        tex->setPendingSampledTransition(false);
        tex->setPrimaryViewInitialized(true);
    }
    mPendingSampledTransitions.resize(writeIdx);
}

bool VulkanDriver::pruneDeadPendingSampledTransitions() {
    if (UTILS_LIKELY(mPendingSampledTransitions.empty())) {
        return false;
    }
    size_t writeIdx = 0;
    bool pruned = false;
    for (size_t i = 0, count = mPendingSampledTransitions.size(); i < count; ++i) {
        auto& tex = mPendingSampledTransitions[i];
        if (tex->getCount() == 1) {
            tex->setPendingSampledTransition(false);
            pruned = true;
            continue;
        }
        if (writeIdx != i) {
            mPendingSampledTransitions[writeIdx] = std::move(tex);
        }
        writeIdx++;
    }
    mPendingSampledTransitions.resize(writeIdx);
    return pruned;
}

bool VulkanDriver::acquireNextSwapchainImage() {
    assert_invariant(mCurrentSwapChain);
    assert_invariant(mDefaultRenderTarget);

    // Swapchain has already been bound to the default render target.  We just return.
    if (mDefaultRenderTarget->isSwapchainBound()) {
        // true means that the rendertarget has the right images attached.
        return true;
    }

    auto const [acquired, backingChanged] = mCurrentSwapChain->acquire();
    // Note that the swapchain releases its own framebuffers when its backing images change, so
    // the FBO cache does not need to be reset here.
    if (backingChanged && mPlatform->getCustomization().flushAndWaitOnWindowResize) {
        // In this scenario the command buffer was flushed, so we need
        // to set again the pipeline state and descriptor set state.
        invalidateBoundState();
    }
    // Note that ordering this after the above lines is necessary since we set the swapchain image
    // to the render target in bindSwapChain().

    if (acquired) {
        mDefaultRenderTarget->bindSwapChain(mCurrentSwapChain);
        return true;
    }
    mDefaultRenderTarget->releaseSwapchain();
    // We failed to acquire the next image in the swapchain.  The rendertarget is no longer valid
    // for use.
    return false;
}

// explicit instantiation of the Dispatcher
template class ConcreteDispatcher<VulkanDriver>;

} // namespace filament::backend

#if defined(__clang__)
#pragma clang diagnostic pop
#endif
