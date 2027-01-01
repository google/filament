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

#ifndef TNT_FILAMENT_BACKEND_PLATFORMS_VULKANPLATFORM_H
#define TNT_FILAMENT_BACKEND_PLATFORMS_VULKANPLATFORM_H

#include <backend/CallbackHandler.h>
#include <backend/DriverEnums.h>
#include <backend/Platform.h>

#include <bluevk/BlueVK.h>

#include <utils/compiler.h>
#include <utils/CString.h>
#include <utils/FixedCapacityVector.h>
#include <utils/Hash.h>
#include <utils/ImmutableCString.h>
#include <utils/PrivateImplementation.h>

#include <cstddef>
#include <cstring>
#include <functional>
#include <tuple>

#include <stddef.h>
#include <stdint.h>

namespace filament::backend {

using SwapChain = Platform::SwapChain;

/**
 * Private implementation details for the provided vulkan platform.
 */
struct VulkanPlatformPrivate;

// Forward declare the fence status that will be maintained by the command
// buffer manager.
struct VulkanCmdFence;

/**
 * A Platform interface that creates a Vulkan backend.
 */
class UTILS_SHARED_LINKING VulkanPlatform : public Platform,
                                            utils::PrivateImplementation<VulkanPlatformPrivate> {
public:
    /**
     * Encapsulates information required to instantiate a known external format,
     * typically for the purpose of preloading a pipeline cache for materials using
     * external formats for samplers.
     */
    struct ExternalYcbcrFormat {
        uint64_t externalFormat;
        VkSamplerYcbcrModelConversion ycbcrModelConversion;
        VkSamplerYcbcrRange ycbcrRange;
    };

    // Utility for managing device or instance extensions during initialization.
    using ExtensionSet = utils::FixedCapacityVector<utils::ImmutableCString>;

    /**
     * A collection of handles to objects and metadata that comprises a Vulkan context. The client
     * can instantiate this struct and pass to Engine::Builder::sharedContext if they wishes to
     * share their vulkan context. This is specifically necessary if the client wishes to override
     * the swapchain API.
     */
    struct VulkanSharedContext {
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice logicalDevice = VK_NULL_HANDLE;
        uint32_t graphicsQueueFamilyIndex = 0xFFFFFFFF;
        // In the usual case, the client needs to allocate at least one more graphics queue
        // for Filament, and this index is the param to pass into vkGetDeviceQueue. In the case
        // where the gpu only has one graphics queue. Then the client needs to ensure that no
        // concurrent access can occur.
        uint32_t graphicsQueueIndex = 0xFFFFFFFF;
        bool debugUtilsEnabled = false;
        bool debugMarkersSupported = false;
        bool multiviewSupported = false;
    };

    /**
     * Shorthand for the pointer to the Platform SwapChain struct, we use it also as a handle (i.e.
     * identifier for the swapchain).
     */
    using SwapChainPtr = Platform::SwapChain*;

    /**
     * Collection of images, formats, and extent (width/height) that defines the swapchain.
     */
    struct SwapChainBundle {
        utils::FixedCapacityVector<VkImage> colors;
        VkImage depth = VK_NULL_HANDLE;
        VkFormat colorFormat = VK_FORMAT_UNDEFINED;
        VkFormat depthFormat = VK_FORMAT_UNDEFINED;
        VkExtent2D extent = {0, 0};
        uint32_t layerCount = 1;
        bool isProtected = false;
    };

    struct ImageSyncData {
        static constexpr uint32_t INVALID_IMAGE_INDEX = UINT32_MAX;

        // The index of the next image as returned by vkAcquireNextImage or equivalent.
        uint32_t imageIndex = INVALID_IMAGE_INDEX;

        // Semaphore to be signaled once the image is available.
        VkSemaphore imageReadySemaphore = VK_NULL_HANDLE;
    };

    VulkanPlatform();

    ~VulkanPlatform() override;

    Driver* createDriver(void* sharedContext,
            Platform::DriverConfig const& driverConfig) override;

    int getOSVersion() const noexcept override {
        return 0;
    }

    utils::CString getDeviceInfo(DeviceInfoType infoType, Driver* driver) const override;

    // ----------------------------------------------------
    // ---------- Platform Customization options ----------
    struct Customization {
        /**
         * The client can specify the GPU (i.e. VkDevice) for the platform. We allow the
         * following preferences:
         *     1) A substring to match against `VkPhysicalDeviceProperties.deviceName`. Empty string
         *        by default.
         *     2) Index of the device in the list as returned by
         *        `vkEnumeratePhysicalDevices`. -1 by default to indicate no preference.
         */
        struct GPUPreference {
            utils::CString deviceName;
            int8_t index = -1;
        } gpu;

        /**
         * Whether the platform supports sRGB swapchain. Default is true.
         */
        bool isSRGBSwapChainSupported = true;

        /**
         * When the platform window is resized, we will flush and wait on the command queues
         * before recreating the swapchain. Default is true.
         */
        bool flushAndWaitOnWindowResize = true;

        /**
         * Whether the swapchain image should be transitioned to a layout suitable for
         * presentation. Default is true.
         */
        bool transitionSwapChainImageLayoutForPresent = true;

        /**
         * The number of frames before an unused framebuffer is evicted from the cache.
         * Default is 3.
         */
        uint32_t timeBeforeEvictionFbo = 3;
    };

    /**
     * Client can override to indicate customized behavior or parameter for their platform.
     * @return            `Customization` struct that indicates the client's platform
     *                    customizations.
     */
    virtual Customization getCustomization() const noexcept {
        return {};
    }

    // -------- End platform customization options --------
    // ----------------------------------------------------

    /**
     * Get the images handles and format of the memory backing the swapchain. This should be called
     * after createSwapChain() or after recreateIfResized().
     * @param swapchain   The handle returned by createSwapChain()
     * @return            An array of VkImages
     */
    virtual SwapChainBundle getSwapChainBundle(SwapChainPtr handle);

    /**
     * Acquire the next image for rendering. The `index` will be written with an non-negative
     * integer that the backend can use to index into the `SwapChainBundle.colors` array. The
     * corresponding VkImage will be used as the output color attachment. The client should signal
     * the `clientSignal` semaphore when the image is ready to be used by the backend.
     * @param handle         The handle returned by createSwapChain()
     * @param outImageSyncData The synchronization data used for image readiness
     * @return               Result of acquire
     */
    virtual VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData);

    /**
     * Present the image corresponding to `index` to the display. The client should wait on
     * `finishedDrawing` before presenting.
     * @param handle             The handle returned by createSwapChain()
     * @param index              Index that corresponding to an image in the
     *                           `SwapChainBundle.colors` array.
     * @param finishedDrawing    Backend passes in a semaphore that the client will signal to
     *                           indicate that the client may render into the image.
     * @return                   Result of present
     */
    virtual VkResult present(SwapChainPtr handle, uint32_t index, VkSemaphore finishedDrawing);

    /**
     * Check if the surface size has changed.
     * @param handle             The handle returned by createSwapChain()
     * @return                   Whether the swapchain has been resized
     */
    virtual bool hasResized(SwapChainPtr handle);

    /**
     * Check if the surface is protected.
     * @param handle             The handle returned by createSwapChain()
     * @return                   Whether the swapchain is protected
     */
    virtual bool isProtected(SwapChainPtr handle);

    /**
     * Carry out a recreation of the swapchain.
     * @param handle             The handle returned by createSwapChain()
     * @return                   Result of the recreation
     */
    virtual VkResult recreate(SwapChainPtr handle);

    /**
     * Create a swapchain given a platform window, or if given a null `nativeWindow`, then we
     * try to create a headless swapchain with the given `extent`.
     * @param flags     Optional parameters passed to the client as defined in
     *                  Filament::SwapChain.h.
     * @param extent    Optional width and height that indicates the size of the headless swapchain.
     * @return          Result of the operation
     */
    virtual SwapChainPtr createSwapChain(void* nativeWindow, uint64_t flags = 0,
            VkExtent2D extent = {0, 0});

    /**
     * Creates a Platform::Sync object, which tracks a fence and its status,
     * and allows conversion to an external sync.
     * @param fenceStatus   An object tracking the fence and its current state.
     * @return              A Platform::Sync object tracking the provided fence.
     */
    virtual Platform::Sync* createSync(std::shared_ptr<VulkanCmdFence> fenceStatus) noexcept;

    /**
     * Destroys a sync. If called with a sync not created by this platform
     * object, this will lead to undefined behavior.
     *
     * @param sync The sync to destroy, which was created by this platform
     *             instance.
     */
    virtual void destroySync(Platform::Sync* sync) noexcept;

    /**
     * Allows implementers to provide instance extensions that they'd like to include in the
     * instance creation.
     * @return          A set of extensions to enable for the instance.
     */
    virtual ExtensionSet getRequiredInstanceExtensions() { return {}; }

    /**
     * Destroy the swapchain.
     * @param handle    The handle returned by createSwapChain()
     */
    virtual void destroy(SwapChainPtr handle);

    /**
     * Clean up any resources owned by the Platform. For example, if the Vulkan instance handle was
     * generated by the platform, we need to clean it up in this method.
     */
    virtual void terminate();

    /**
     * @return The instance (VkInstance) for the Vulkan backend.
     */
    VkInstance getInstance() const noexcept;

    /**
     * @return The logical device (VkDevice) that was selected as the backend device.
     */
    VkDevice getDevice() const noexcept;

    /**
     * @return The physical device (i.e gpu) that was selected as the backend physical device.
     */
    VkPhysicalDevice getPhysicalDevice() const noexcept;

    /**
     * @return The family index of the graphics queue selected for the Vulkan backend.
     */
    uint32_t getGraphicsQueueFamilyIndex() const noexcept;

    /**
     * @return The index of the graphics queue (if there are multiple graphics queues)
     *         selected for the Vulkan backend.
     */
    uint32_t getGraphicsQueueIndex() const noexcept;

    /**
     * @return The queue that was selected for the Vulkan backend.
     */
    VkQueue getGraphicsQueue() const noexcept;

    /**
     * @return The family index of the async queue selected for the Vulkan backend.
    */
    uint32_t getAsyncQueueFamilyIndex() const noexcept;

    /**
     * @return The index of the async queue
     */
    uint32_t getAsyncQueueIndex() const noexcept;

    /**
     * @return The queue that was selected for the asynchronous backend operations.
     */
    VkQueue getAsyncQueue() const noexcept;
    /**
    * @return The family index of the protected graphics queue selected for the
    *          Vulkan backend.
    */
    uint32_t getProtectedGraphicsQueueFamilyIndex() const noexcept;

    /**
     * @return The index of the protected graphics queue (if there are multiple
     *          graphics queues) selected for the Vulkan backend.
     */
    uint32_t getProtectedGraphicsQueueIndex() const noexcept;

    /**
     * @return The protected queue that was selected for the Vulkan backend.
     */
    VkQueue getProtectedGraphicsQueue() const noexcept;

    struct ExternalImageMetadata {
        /**
         * The Filament texture format.
         */
        TextureFormat filamentFormat = TextureFormat::UNUSED;

        /**
         * The Filament texture usage.
         */
        TextureUsage filamentUsage = TextureUsage::NONE;

        /**
         * The width of the external image
         */
        uint32_t width = 0;

        /**
         * The height of the external image
         */
        uint32_t height = 0;

        /**
         * The number of mipmap levels of the external image
         */
        uint32_t mipLevels = 0;

        /**
         * The layer count of the external image
         */
        uint32_t layers = 0;

        /**
         * The numbers of samples per texel
         */
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;

        /**
         * The format of the external image
         */
        VkFormat format = VK_FORMAT_UNDEFINED;

        /**
         * The type of external format (opaque int) if used.
         */
        uint64_t externalFormat = 0;

        /**
         * Image usage
         */
        VkImageUsageFlags usage = 0;

        /**
         * Allocation size
         */
        VkDeviceSize allocationSize = 0;

        /**
         * Heap information
         */
        uint32_t memoryTypeBits = 0;

        /**
         * Ycbcr conversion components
         */
        VkComponentMapping ycbcrConversionComponents = {};

        /**
         * Ycbcr model
         */
        VkSamplerYcbcrModelConversion ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;

        /**
         * Ycbcr range
         */
        VkSamplerYcbcrRange ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;

        /**
         * Ycbcr x chroma offset
         */
        VkChromaLocation xChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;

        /**
         * Ycbcr y chroma offset
         */
        VkChromaLocation yChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;

        /*
         * YUV is software decoded (YV12 or 8Cb8Cr8_420) for use to
         * copy from staging to a GPU sampleable tiled YUV image
         */
        bool isStagingRequired = false;

        /*
         * Adding an explicit field for chroma conversion requirement. Per Vulkan requirement all
         * YUV textures require the creation of a VkSamplerYcbcrModelConversion.
         * https://docs.vulkan.org/refpages/latest/refpages/source/VkSamplerYcbcrModelConversion.html
         */
        bool isChromaConversionRequired = false;

        /**
         * The image must be created with VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
         */
        bool isCubeCompatible = false;

        inline bool valid() const noexcept {
            return width > 0 && height > 0 && mipLevels > 0 && layers > 0;
        }
    };


    // Note that the image metadata might change per-frame, hence we need a method for extracting
    // it.
    virtual ExternalImageMetadata extractExternalImageMetadata(ExternalImageHandleRef image) const {
        return {};
    }

    /**
     * Copies a CPU readable YUV 4:2:0 external image into dstData as NV12 (a Y plane followed by
     * an interleaved CbCr plane), for the YUV staging path. Both planes are padded to even
     * dimensions.
     *
     * @param image   the external image to read
     * @param dstData destination, at least dstSize bytes
     * @param dstSize size of dstData in bytes, at least the size of both padded planes
     * @param width   ImageData::Bundle::stagingWidth
     * @param height  ImageData::Bundle::stagingHeight
     * @return true if dstData was filled, false to leave the texture unchanged.
     */
    virtual bool copyExternalImageToMemoryYUV(ExternalImageHandleRef image, void* dstData,
            size_t dstSize, uint32_t width, uint32_t height) const {
        return false;
    }

    struct ImageData {
        struct Bundle {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory memory = VK_NULL_HANDLE;
            // Deprecated. The backend now manages the staging buffer of CPU decoded YUV images, so
            // these don't need to be set anymore. They are not used, other than to destroy them.
            VkBuffer stagingBuffer = VK_NULL_HANDLE;
            VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
            VkDeviceSize stagingBufferSize = 0;
            // CPU decoded YUV images are copied into `image` through a staging buffer that is
            // filled with copyExternalImageToMemoryYUV(). These are the dimensions of the picture
            // (before padding to even dimensions), and they must be 0 for all other images.
            uint32_t stagingWidth = 0;
            uint32_t stagingHeight = 0;

            inline bool valid() const noexcept {
                return image != VK_NULL_HANDLE;
            }

            inline bool isStagingRequired() const noexcept {
                return stagingWidth > 0 && stagingHeight > 0;
            }
        };
        // It's possible for the external image to also have a known VK format. We need to create an
        // image for that in case we are not looking to use an external "sampler" with this image.
        Bundle internal;

        // If we get a externalFormat in the metadata, then we should create an image with
        // VK_FORMAT_UNDEFINED
        Bundle external;
    };

    virtual ImageData createVkImageFromExternal(ExternalImageHandleRef image,
            uint32_t logicalWidth, uint32_t logicalHeight) const {
        return {};
    }

    /**
     * Whether this platform can honor setPresentationTime().
     *
     * The default implementation returns true when the `VK_GOOGLE_display_timing` device
     * extension is enabled, which is what the swapchain implementation provided by Filament uses
     * to schedule the presentation. A platform that overrides setPresentationTime() to schedule
     * the presentation by other means must also override this method.
     *
     * @return true if setPresentationTime() is honored by this platform, false otherwise.
     * @see setPresentationTime()
     */
    virtual bool isPresentationTimeSupported() const noexcept;

    /**
     * On certain platforms, it is possible to set the time that the committed buffers should be
     * presented at. This affects all of the commited buffers across all swapchains provided to the
     * backend. Set to 0 if this behavior is not desired. This is only honored if
     * isPresentationTimeSupported() returns true.
     *
     * @param intended present time
     * @see isPresentationTimeSupported()
     */
    virtual void setPresentationTime(int64_t presentTime) noexcept;

protected:
    struct VulkanSync : public Sync {
        explicit VulkanSync(std::shared_ptr<VulkanCmdFence> fence) noexcept
            : fenceStatus(std::move(fence)) {}
        std::shared_ptr<VulkanCmdFence> fenceStatus;
    };

    /**
     * Creates the VkInstance used by Filament's Vulkan backend.
     *
     * This method can be overridden in subclasses to customize VkInstance creation, such as
     * adding application-specific layers or extensions.
     *
     * The provided `createInfo` contains layers and extensions required by Filament.
     * If you override this method and need to modify the `createInfo` struct, you must first
     * make a copy of it and modify the copy.
     *
     * @param createInfo The VkInstanceCreateInfo prepared by Filament.
     * @return The created VkInstance, or VK_NULL_HANDLE on failure.
     */
    virtual VkInstance createVkInstance(VkInstanceCreateInfo const& createInfo) noexcept;

    /**
     * Selects a VkPhysicalDevice (GPU) for Filament's Vulkan backend to use.
     *
     * This method can be overridden in subclasses to implement custom GPU selection logic.
     * For example, an application might override this to prefer a discrete GPU over an
     * integrated one based on device properties.
     *
     * The default implementation selects the first device that meets Filament's requirements.
     *
     * @param instance The VkInstance to enumerate devices from.
     * @return The selected VkPhysicalDevice, or VK_NULL_HANDLE if no suitable device is found.
     */
    virtual VkPhysicalDevice selectVkPhysicalDevice(VkInstance instance) noexcept;

    /**
     * Creates the VkDevice used by Filament's Vulkan backend.
     *
     * This method can be overridden in subclasses to customize VkDevice creation, such as
     * adding application-specific extensions or enabling features.
     *
     * The provided `createInfo` contains extensions and features required by Filament.
     * If you override this method and need to modify the `createInfo` struct, you must first
     * make a copy of it and modify the copy.
     *
     * @param createInfo The VkDeviceCreateInfo prepared by Filament.
     * @return The created VkDevice, or VK_NULL_HANDLE on failure.
     */
    virtual VkDevice createVkDevice(VkDeviceCreateInfo const& createInfo) noexcept;

    using SurfaceBundle = std::tuple<VkSurfaceKHR, VkExtent2D>;
    virtual ExtensionSet getSwapchainInstanceExtensions() const = 0;
    virtual SurfaceBundle createVkSurfaceKHR(void* nativeWindow, VkInstance instance,
            uint64_t flags) const noexcept = 0;

    virtual VkExternalFenceHandleTypeFlagBits getFenceExportFlags() const noexcept;

    /**
     * Query if transient attachments are supported by the backend.
     */
    bool isTransientAttachmentSupported() const noexcept;

    /**
     * Query if protected memory is supported by the backend.
     */
    bool isProtectedMemorySupported() const noexcept;

    /**
     * Query the selected physical device limits.
     */
    VkPhysicalDeviceLimits const& getPhysicalDeviceLimits() const noexcept;

    /**
     * Query the selected physical device memory properties.
     */
    VkPhysicalDeviceMemoryProperties const& getPhysicalDeviceMemoryProperties() const noexcept;

    /**
     * Query if RenderDoc capture mode is enabled for the backend.
     */
    bool isRenderDocCaptureEnabled() const noexcept;

    /**
     * For pipeline cache prewarming, if external samplers are present, we need to build
     * the fake pipeline using the proper formats specified. Since there's no way to
     * get these at material build time, we allow the app to register them before
     * creating materials.
     *
     * @param format The format, containing the external format value which should be
     *               extracted from an AHardwareBuffer.
     */
    void registerPipelineCachePrewarmExternalFormat(const ExternalYcbcrFormat& format) noexcept;

public:
    /**
     * Same as createVkImageFromExternal() above, but with the metadata that has already been
     * extracted from the image, so that the platform doesn't need to do so a second time. This is
     * the version that the backend calls. The default implementation ignores the metadata and calls
     * the version above.
     *
     * @param image         the external image to import
     * @param logicalWidth  width of the picture, which may be smaller than the external image
     * @param logicalHeight height of the picture, which may be smaller than the external image
     * @param metadata      the valid metadata returned by extractExternalImageMetadata() for image
     * @see extractExternalImageMetadata()
     */
    virtual ImageData createVkImageFromExternal(ExternalImageHandleRef image, uint32_t logicalWidth,
            uint32_t logicalHeight, ExternalImageMetadata const& metadata) const;

private:
    /**
     * Contains information about features that should be requested
     * when calling vkCreateDevice, based on feature support from
     * vkGetPhysicalDeviceFeatures2.
     */
    struct MiscDeviceFeatures {
        /**
         * This allows creation of a VkGraphicsPipeline without a
         * render pass specified.
         */
        bool dynamicRendering;

        /**
         * Allows creation of a 2d image view, or 2d image view array,
         * to be created from a 3d VkImage.
         */
        bool imageView2Don3DImage;

        /**
         * Desired global priority value for all VkQueue at a system level.
         */
        Platform::GpuContextPriority gpuContextPriority = Platform::GpuContextPriority::DEFAULT;
    };

    /**
     * Internal helpers for transporting information about each queue family.
     */
    static constexpr uint32_t INVALID_VK_INDEX = 0xFFFFFFFF;

    struct QueueFamilyDescription {
        uint32_t count = 0;
        uint32_t protectedUsed = 0;
        uint32_t unprotectedUsed = 0;
        bool isGraphics = false;
        bool isProtected = false;
        bool isTransfer = false;
    };

    struct QueueIndices {
        uint32_t family = INVALID_VK_INDEX;
        uint32_t index = INVALID_VK_INDEX;
    };

    struct QueueAssignment {
        QueueIndices graphics {};
        QueueIndices prtctd {};
        QueueIndices async {};
        utils::FixedCapacityVector<QueueFamilyDescription> descriptions;
    };

    void createInstance(ExtensionSet const& requiredExts, bool enableRenderdoc) noexcept;

    void queryAndSetDeviceFeatures(Platform::DriverConfig const& driverConfig,
            ExtensionSet const& instExts, ExtensionSet const& deviceExts,
            void* sharedContext) noexcept;

    void createLogicalDeviceAndQueues(
            utils::FixedCapacityVector<QueueFamilyDescription> const& queueFamilies,
            ExtensionSet const& deviceExtensions,
            VkPhysicalDeviceFeatures const& features,
            VkPhysicalDeviceVulkan11Features const& vk11Features,
            MiscDeviceFeatures const& requestedFeatures) noexcept;

    QueueAssignment getQueueAssignment(VkPhysicalDevice physicalDevice,
            bool requestProtectedQueue, bool requestAsyncQueue) const;

    friend struct VulkanPlatformPrivate;
};

}// namespace filament::backend

#endif// TNT_FILAMENT_BACKEND_PLATFORMS_VULKANPLATFORM_H
