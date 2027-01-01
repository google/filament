/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "BackendTest.h"
#include "Lifetimes.h"
#include "Shader.h"
#include "TrianglePrimitive.h"

#if defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/Platform.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <private/utils/FeatureFlagManager.h>

#include <math/vec4.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

namespace {

constexpr size_t MIN_CMD_BUFFER_SIZE = 1 * 1024 * 1024;
constexpr size_t CMD_BUFFER_SIZE = 3 * MIN_CMD_BUFFER_SIZE;

// Helper that allocates a real device-local 2D VkImage + VkDeviceMemory on llvmpipe so mock
// swapchains can be rendered into and read back cleanly.
struct OwnedVkImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
};

OwnedVkImage createBackedImage(VkPhysicalDevice physicalDevice, VkDevice device,
        VkExtent2D extent, VkFormat format) {
    VkImageCreateInfo imageInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = { extent.width, extent.height, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    OwnedVkImage out{};
    VkResult res = bluevk::vkCreateImage(device, &imageInfo, nullptr, &out.image);
    EXPECT_EQ(res, VK_SUCCESS);

    VkMemoryRequirements memReqs{};
    bluevk::vkGetImageMemoryRequirements(device, out.image, &memReqs);

    VkPhysicalDeviceMemoryProperties memProps{};
    bluevk::vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((memReqs.memoryTypeBits & (1u << i)) != 0 &&
                (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0) {
            memType = i;
            break;
        }
    }
    EXPECT_NE(memType, UINT32_MAX);

    VkMemoryAllocateInfo allocInfo{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memType,
    };
    res = bluevk::vkAllocateMemory(device, &allocInfo, nullptr, &out.memory);
    EXPECT_EQ(res, VK_SUCCESS);
    res = bluevk::vkBindImageMemory(device, out.image, out.memory, 0);
    EXPECT_EQ(res, VK_SUCCESS);
    return out;
}

void destroyBackedImage(VkDevice device, OwnedVkImage& img) {
    if (img.image != VK_NULL_HANDLE) {
        bluevk::vkDestroyImage(device, img.image, nullptr);
        img.image = VK_NULL_HANDLE;
    }
    if (img.memory != VK_NULL_HANDLE) {
        bluevk::vkFreeMemory(device, img.memory, nullptr);
        img.memory = VK_NULL_HANDLE;
    }
}

// =================================================================================================
// BlueVK WSI Hook Harness for exercising the real VulkanPlatformSurfaceSwapChain on llvmpipe
// =================================================================================================

struct FakeWsiState {
    VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;

    VkSurfaceCapabilitiesKHR caps{
        .minImageCount = 2,
        .maxImageCount = 4,
        .currentExtent = { 64, 32 },
        .minImageExtent = { 1, 1 },
        .maxImageExtent = { 4096, 4096 },
        .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR |
                VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
                VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR |
                VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };

    VkResult nextCapsResult = VK_SUCCESS;
    VkResult nextAcquireResult = VK_SUCCESS;
    VkResult subsequentAcquireResult = VK_SUCCESS;
    bool changeExtentOnSuboptimalAcquire = false;
    VkExtent2D extentAfterSuboptimalAcquire = { 96, 48 };
    bool consumeSuboptimalResultOnce = false;

    int createSwapchainCount = 0;
    int destroySwapchainCount = 0;
    int acquireCount = 0;
    int nullSwapchainAcquireCalls = 0;
    int presentCount = 0;
    int capsQueryCount = 0;
    int copyImageToBufferCount = 0;
    int blitImageCount = 0;

    VkSwapchainCreateInfoKHR lastCreateInfo{};
    std::vector<VkSwapchainCreateInfoKHR> allCreateInfos;

    // Track semaphores signaled by VK_SUBOPTIMAL_KHR acquires that triggered recreation to assert
    // they are destroyed and never reused.
    std::unordered_set<VkSemaphore> suboptimalSignaledSemaphores;
    std::unordered_set<VkSemaphore> destroyedSemaphores;
    bool reusedSuboptimalSemaphore = false;

    uint64_t nextSwapchainHandle = 0x1000;
    struct FakeSwapchain {
        VkSwapchainKHR handle = VK_NULL_HANDLE;
        std::vector<OwnedVkImage> images;
        uint32_t nextImageIndex = 0;
    };
    std::vector<FakeSwapchain> swapchains;

    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR origGetCaps = nullptr;
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR origGetFormats = nullptr;
    PFN_vkGetPhysicalDeviceSurfacePresentModesKHR origGetPresentModes = nullptr;
    PFN_vkCreateSwapchainKHR origCreateSwapchain = nullptr;
    PFN_vkDestroySwapchainKHR origDestroySwapchain = nullptr;
    PFN_vkGetSwapchainImagesKHR origGetSwapchainImages = nullptr;
    PFN_vkAcquireNextImageKHR origAcquireNextImage = nullptr;
    PFN_vkQueuePresentKHR origQueuePresent = nullptr;
    PFN_vkDestroySurfaceKHR origDestroySurface = nullptr;
    PFN_vkDestroySemaphore origDestroySemaphore = nullptr;
    PFN_vkCmdCopyImageToBuffer origCmdCopyImageToBuffer = nullptr;
    PFN_vkCmdBlitImage origCmdBlitImage = nullptr;
};

FakeWsiState* gWsi = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL hookGetSurfaceCapabilities(
        VkPhysicalDevice, VkSurfaceKHR, VkSurfaceCapabilitiesKHR* pCaps) {
    ++gWsi->capsQueryCount;
    if (gWsi->nextCapsResult != VK_SUCCESS) {
        // Poison *pCaps with garbage to prove callers do not read it on error.
        memset(pCaps, 0xA5, sizeof(*pCaps));
        return gWsi->nextCapsResult;
    }
    *pCaps = gWsi->caps;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL hookGetSurfaceFormats(
        VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkSurfaceFormatKHR* pFormats) {
    if (!pFormats) {
        *pCount = 1;
        return VK_SUCCESS;
    }
    if (*pCount >= 1) {
        pFormats[0] = { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
        *pCount = 1;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL hookGetSurfacePresentModes(
        VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkPresentModeKHR* pModes) {
    if (!pModes) {
        *pCount = 1;
        return VK_SUCCESS;
    }
    if (*pCount >= 1) {
        pModes[0] = VK_PRESENT_MODE_FIFO_KHR;
        *pCount = 1;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL hookCreateSwapchain(VkDevice device,
        VkSwapchainCreateInfoKHR const* pCreateInfo, VkAllocationCallbacks const*,
        VkSwapchainKHR* pSwapchain) {
    ++gWsi->createSwapchainCount;
    gWsi->lastCreateInfo = *pCreateInfo;
    gWsi->allCreateInfos.push_back(*pCreateInfo);

    FakeWsiState::FakeSwapchain sc;
    sc.handle = reinterpret_cast<VkSwapchainKHR>(gWsi->nextSwapchainHandle++);
    uint32_t const count = pCreateInfo->minImageCount;
    sc.images.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        sc.images.push_back(createBackedImage(
                gWsi->physicalDevice, device, pCreateInfo->imageExtent, pCreateInfo->imageFormat));
    }
    *pSwapchain = sc.handle;
    gWsi->swapchains.push_back(std::move(sc));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL hookDestroySwapchain(
        VkDevice device, VkSwapchainKHR swapchain, VkAllocationCallbacks const*) {
    ++gWsi->destroySwapchainCount;
    for (auto it = gWsi->swapchains.begin(); it != gWsi->swapchains.end(); ++it) {
        if (it->handle == swapchain) {
            for (auto& img : it->images) {
                destroyBackedImage(device, img);
            }
            gWsi->swapchains.erase(it);
            return;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hookGetSwapchainImages(
        VkDevice, VkSwapchainKHR swapchain, uint32_t* pCount, VkImage* pImages) {
    for (auto const& sc : gWsi->swapchains) {
        if (sc.handle == swapchain) {
            if (!pImages) {
                *pCount = static_cast<uint32_t>(sc.images.size());
                return VK_SUCCESS;
            }
            uint32_t const n = std::min(*pCount, static_cast<uint32_t>(sc.images.size()));
            for (uint32_t i = 0; i < n; ++i) {
                pImages[i] = sc.images[i].image;
            }
            *pCount = n;
            return VK_SUCCESS;
        }
    }
    *pCount = 0;
    return VK_ERROR_SURFACE_LOST_KHR;
}

VKAPI_ATTR VkResult VKAPI_CALL hookAcquireNextImage(VkDevice, VkSwapchainKHR swapchain, uint64_t,
        VkSemaphore semaphore, VkFence, uint32_t* pImageIndex) {
    ++gWsi->acquireCount;
    if (swapchain == VK_NULL_HANDLE) {
        ++gWsi->nullSwapchainAcquireCalls;
        return VK_ERROR_OUT_OF_DATE_KHR;
    }
    if (semaphore != VK_NULL_HANDLE && gWsi->suboptimalSignaledSemaphores.count(semaphore) != 0) {
        gWsi->reusedSuboptimalSemaphore = true;
    }

    for (auto& sc : gWsi->swapchains) {
        if (sc.handle == swapchain) {
            *pImageIndex = sc.nextImageIndex;
            sc.nextImageIndex = (sc.nextImageIndex + 1) % static_cast<uint32_t>(sc.images.size());
            break;
        }
    }

    VkResult const res = gWsi->nextAcquireResult;
    if (res == VK_SUBOPTIMAL_KHR && gWsi->changeExtentOnSuboptimalAcquire) {
        gWsi->caps.currentExtent = gWsi->extentAfterSuboptimalAcquire;
        gWsi->changeExtentOnSuboptimalAcquire = false;
        if (semaphore != VK_NULL_HANDLE) {
            gWsi->suboptimalSignaledSemaphores.insert(semaphore);
        }
    }
    if (gWsi->consumeSuboptimalResultOnce) {
        gWsi->nextAcquireResult = gWsi->subsequentAcquireResult;
        gWsi->consumeSuboptimalResultOnce = false;
    }
    // Signal the binary semaphore on the queue just as a real WSI presentation engine does when
    // returning VK_SUCCESS or VK_SUBOPTIMAL_KHR, so llvmpipe's vkQueueSubmit wait can proceed.
    if ((res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR) &&
            semaphore != VK_NULL_HANDLE && gWsi->queue != VK_NULL_HANDLE) {
        VkSubmitInfo const signalSubmit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .signalSemaphoreCount = 1,
            .pSignalSemaphores = &semaphore,
        };
        bluevk::vkQueueSubmit(gWsi->queue, 1, &signalSubmit, VK_NULL_HANDLE);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL hookQueuePresent(VkQueue queue, VkPresentInfoKHR const* pPresentInfo) {
    ++gWsi->presentCount;
    if (pPresentInfo && pPresentInfo->waitSemaphoreCount > 0 && queue != VK_NULL_HANDLE) {
        std::vector<VkPipelineStageFlags> stages(
                pPresentInfo->waitSemaphoreCount, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
        VkSubmitInfo const waitSubmit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .waitSemaphoreCount = pPresentInfo->waitSemaphoreCount,
            .pWaitSemaphores = pPresentInfo->pWaitSemaphores,
            .pWaitDstStageMask = stages.data(),
        };
        bluevk::vkQueueSubmit(queue, 1, &waitSubmit, VK_NULL_HANDLE);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL hookDestroySurface(
        VkInstance, VkSurfaceKHR, VkAllocationCallbacks const*) {}

VKAPI_ATTR void VKAPI_CALL hookDestroySemaphore(
        VkDevice device, VkSemaphore semaphore, VkAllocationCallbacks const* alloc) {
    if (semaphore != VK_NULL_HANDLE) {
        gWsi->destroyedSemaphores.insert(semaphore);
    }
    gWsi->origDestroySemaphore(device, semaphore, alloc);
}

VKAPI_ATTR void VKAPI_CALL hookCmdCopyImageToBuffer(VkCommandBuffer commandBuffer,
        VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer,
        uint32_t regionCount, VkBufferImageCopy const* pRegions) {
    ++gWsi->copyImageToBufferCount;
    gWsi->origCmdCopyImageToBuffer(
            commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount, pRegions);
}

VKAPI_ATTR void VKAPI_CALL hookCmdBlitImage(VkCommandBuffer commandBuffer, VkImage srcImage,
        VkImageLayout srcImageLayout, VkImage dstImage, VkImageLayout dstImageLayout,
        uint32_t regionCount, VkImageBlit const* pRegions, VkFilter filter) {
    ++gWsi->blitImageCount;
    gWsi->origCmdBlitImage(commandBuffer, srcImage, srcImageLayout, dstImage, dstImageLayout,
            regionCount, pRegions, filter);
}

class ScopedWsiHooks {
public:
    explicit ScopedWsiHooks(FakeWsiState& state) : mState(state) {
        gWsi = &mState;
        mState.origGetCaps = bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
        mState.origGetFormats = bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR;
        mState.origGetPresentModes = bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR;
        mState.origCreateSwapchain = bluevk::vkCreateSwapchainKHR;
        mState.origDestroySwapchain = bluevk::vkDestroySwapchainKHR;
        mState.origGetSwapchainImages = bluevk::vkGetSwapchainImagesKHR;
        mState.origAcquireNextImage = bluevk::vkAcquireNextImageKHR;
        mState.origQueuePresent = bluevk::vkQueuePresentKHR;
        mState.origDestroySurface = bluevk::vkDestroySurfaceKHR;
        mState.origDestroySemaphore = bluevk::vkDestroySemaphore;
        mState.origCmdCopyImageToBuffer = bluevk::vkCmdCopyImageToBuffer;
        mState.origCmdBlitImage = bluevk::vkCmdBlitImage;

        bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR = hookGetSurfaceCapabilities;
        bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR = hookGetSurfaceFormats;
        bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR = hookGetSurfacePresentModes;
        bluevk::vkCreateSwapchainKHR = hookCreateSwapchain;
        bluevk::vkDestroySwapchainKHR = hookDestroySwapchain;
        bluevk::vkGetSwapchainImagesKHR = hookGetSwapchainImages;
        bluevk::vkAcquireNextImageKHR = hookAcquireNextImage;
        bluevk::vkQueuePresentKHR = hookQueuePresent;
        bluevk::vkDestroySurfaceKHR = hookDestroySurface;
        bluevk::vkDestroySemaphore = hookDestroySemaphore;
        bluevk::vkCmdCopyImageToBuffer = hookCmdCopyImageToBuffer;
        bluevk::vkCmdBlitImage = hookCmdBlitImage;
    }

    ~ScopedWsiHooks() {
        bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR = mState.origGetCaps;
        bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR = mState.origGetFormats;
        bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR = mState.origGetPresentModes;
        bluevk::vkCreateSwapchainKHR = mState.origCreateSwapchain;
        bluevk::vkDestroySwapchainKHR = mState.origDestroySwapchain;
        bluevk::vkGetSwapchainImagesKHR = mState.origGetSwapchainImages;
        bluevk::vkAcquireNextImageKHR = mState.origAcquireNextImage;
        bluevk::vkQueuePresentKHR = mState.origQueuePresent;
        bluevk::vkDestroySurfaceKHR = mState.origDestroySurface;
        bluevk::vkDestroySemaphore = mState.origDestroySemaphore;
        bluevk::vkCmdCopyImageToBuffer = mState.origCmdCopyImageToBuffer;
        bluevk::vkCmdBlitImage = mState.origCmdBlitImage;
        gWsi = nullptr;
    }

private:
    FakeWsiState& mState;
};

// Surface platform that returns a non-null fake VkSurfaceKHR so VulkanPlatform::createSwapChain
// constructs the real VulkanPlatformSurfaceSwapChain backed by our BlueVK WSI hooks.
class HookedSurfaceVulkanPlatform : public VulkanPlatform {
protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { reinterpret_cast<VkSurfaceKHR>(uintptr_t(0xCAFE)), VkExtent2D{ 64, 32 } };
    }
};

// Custom VulkanPlatform subclass for testing VulkanSwapChain::acquire() behavior directly (e.g.
// persistent VK_SUBOPTIMAL_KHR even after recreate, and rotated SwapChainBundle rendering).
class MockSwapChainVulkanPlatform : public VulkanPlatform {
public:
    struct MockSwapChain : public Platform::SwapChain {
        SwapChainBundle bundle;
        std::vector<OwnedVkImage> ownedImages;
        uint32_t nextIndex = 0;
    };

    VkExtent2D physicalExtent = { 64, 32 };
    VkSurfaceTransformFlagBitsKHR preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    VkResult acquireResult = VK_SUCCESS;
    bool reportResizedOnce = false;
    bool reportResizedAfterFirstAcquire = false;
    int acquireCalls = 0;
    int recreateCalls = 0;
    int presentCalls = 0;
    VkImage lastPresentedImage = VK_NULL_HANDLE;

    SwapChainPtr createSwapChain(void*, uint64_t, VkExtent2D) override {
        auto* sc = new MockSwapChain();
        populate(sc);
        return sc;
    }

    SwapChainBundle getSwapChainBundle(SwapChainPtr handle) override {
        return static_cast<MockSwapChain*>(handle)->bundle;
    }

    VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        ++acquireCalls;
        outImageSyncData->imageIndex = sc->nextIndex;
        outImageSyncData->imageReadySemaphore = VK_NULL_HANDLE;
        sc->nextIndex = (sc->nextIndex + 1) % static_cast<uint32_t>(sc->bundle.colors.size());
        return acquireResult;
    }

    VkResult present(SwapChainPtr handle, uint32_t index, VkSemaphore) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        if (index < sc->bundle.colors.size()) {
            lastPresentedImage = sc->bundle.colors[index];
        }
        ++presentCalls;
        return VK_SUCCESS;
    }

    bool hasResized(SwapChainPtr) override {
        if (reportResizedOnce) {
            reportResizedOnce = false;
            return true;
        }
        if (reportResizedAfterFirstAcquire && acquireCalls == 1) {
            reportResizedAfterFirstAcquire = false;
            return true;
        }
        return false;
    }

    bool isProtected(SwapChainPtr) override { return false; }

    VkResult recreate(SwapChainPtr handle) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        ++recreateCalls;
        freeImages(sc);
        populate(sc);
        return VK_SUCCESS;
    }

    void destroy(SwapChainPtr handle) override {
        auto* sc = static_cast<MockSwapChain*>(handle);
        freeImages(sc);
        delete sc;
    }

protected:
    ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

    SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
        return { VK_NULL_HANDLE, VkExtent2D{} };
    }

private:
    void populate(MockSwapChain* sc) {
        sc->ownedImages.clear();
        sc->bundle.colors.clear();
        sc->bundle.colors.reserve(2);
        for (int i = 0; i < 2; ++i) {
            OwnedVkImage img = createBackedImage(
                    getPhysicalDevice(), getDevice(), physicalExtent, VK_FORMAT_R8G8B8A8_UNORM);
            sc->bundle.colors.push_back(img.image);
            sc->ownedImages.push_back(img);
        }
        sc->bundle.depth = VK_NULL_HANDLE;
        sc->bundle.colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
        sc->bundle.depthFormat = VK_FORMAT_UNDEFINED;
        sc->bundle.extent = physicalExtent;
        sc->bundle.layerCount = 1;
        sc->bundle.isProtected = false;
        sc->bundle.preTransform = preTransform;
        sc->bundle.colorUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        sc->nextIndex = 0;
    }

    void freeImages(MockSwapChain* sc) {
        bluevk::vkDeviceWaitIdle(getDevice());
        for (auto& img : sc->ownedImages) {
            destroyBackedImage(getDevice(), img);
        }
        sc->ownedImages.clear();
        sc->bundle.colors.clear();
    }
};

struct StandaloneDriverRunner {
    CommandBufferQueue queue{ MIN_CMD_BUFFER_SIZE, CMD_BUFFER_SIZE, false };
    Driver* driver = nullptr;
    std::unique_ptr<CommandStream> api;

    StandaloneDriverRunner(VulkanPlatform& platform, Platform::DriverConfig const& cfg) {
        driver = platform.createDriver(nullptr, cfg);
        EXPECT_NE(driver, nullptr);
        api = std::make_unique<CommandStream>(*driver, queue.getCircularBuffer());
    }

    ~StandaloneDriverRunner() {
        terminate();
    }

    void terminate() {
        if (driver) {
            flushAndWait();
            driver->terminate();
            delete driver;
            driver = nullptr;
            api.reset();
        }
    }

    void executeCommands() {
        queue.flush();
        auto buffers = queue.waitForCommands();
        for (auto& item : buffers) {
            if (item.begin) {
                api->execute(item.begin);
                queue.releaseBuffer(item);
            }
        }
    }

    void flushAndWait() {
        api->finish();
        executeCommands();
        driver->purge();
    }
};

// Copy raw RGBA8 bytes directly from a physical VkImage (in PRESENT_SRC_KHR layout after
// commit) into CPU memory so tests can verify the physical pre-rotated framebuffer bytes directly.
std::vector<uint8_t> readRawVkImage(VkPhysicalDevice physicalDevice, VkDevice device,
        VkQueue queue, uint32_t queueFamilyIndex, VkImage image, uint32_t width, uint32_t height) {
    size_t const byteSize = size_t(width) * height * 4;
    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VkBufferCreateInfo const bufInfo{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = byteSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    EXPECT_EQ(bluevk::vkCreateBuffer(device, &bufInfo, nullptr, &stagingBuffer), VK_SUCCESS);

    VkMemoryRequirements memReqs{};
    bluevk::vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);
    VkPhysicalDeviceMemoryProperties memProps{};
    bluevk::vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
    uint32_t memType = UINT32_MAX;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((memReqs.memoryTypeBits & (1u << i)) != 0 &&
                (memProps.memoryTypes[i].propertyFlags &
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            memType = i;
            break;
        }
    }
    EXPECT_NE(memType, UINT32_MAX);

    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    VkMemoryAllocateInfo const allocInfo{
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = memReqs.size,
        .memoryTypeIndex = memType,
    };
    EXPECT_EQ(bluevk::vkAllocateMemory(device, &allocInfo, nullptr, &stagingMemory), VK_SUCCESS);
    EXPECT_EQ(bluevk::vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0), VK_SUCCESS);

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo const poolInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = queueFamilyIndex,
    };
    EXPECT_EQ(bluevk::vkCreateCommandPool(device, &poolInfo, nullptr, &pool), VK_SUCCESS);

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo const cmdAlloc{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    EXPECT_EQ(bluevk::vkAllocateCommandBuffers(device, &cmdAlloc, &cmd), VK_SUCCESS);

    VkCommandBufferBeginInfo const beginInfo{
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    bluevk::vkBeginCommandBuffer(cmd, &beginInfo);

    VkImageMemoryBarrier toTransfer{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    bluevk::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toTransfer);

    VkBufferImageCopy const region{
        .bufferRowLength = width,
        .bufferImageHeight = height,
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageOffset = { 0, 0, 0 },
        .imageExtent = { width, height, 1 },
    };
    bluevk::vkCmdCopyImageToBuffer(
            cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuffer, 1, &region);

    VkImageMemoryBarrier toPresent = toTransfer;
    toPresent.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toPresent.dstAccessMask = 0;
    toPresent.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    bluevk::vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &toPresent);

    bluevk::vkEndCommandBuffer(cmd);

    VkSubmitInfo const submitInfo{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    EXPECT_EQ(bluevk::vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE), VK_SUCCESS);
    bluevk::vkQueueWaitIdle(queue);

    std::vector<uint8_t> out(byteSize, 0);
    void* mapped = nullptr;
    EXPECT_EQ(bluevk::vkMapMemory(device, stagingMemory, 0, byteSize, 0, &mapped), VK_SUCCESS);
    memcpy(out.data(), mapped, byteSize);
    bluevk::vkUnmapMemory(device, stagingMemory);

    bluevk::vkDestroyCommandPool(device, pool, nullptr);
    bluevk::vkDestroyBuffer(device, stagingBuffer, nullptr);
    bluevk::vkFreeMemory(device, stagingMemory, nullptr);
    return out;
}

// Undo the app's Vulkan preTransform (matching AOSP SurfaceFlinger's InvertTransformToNative) on a
// raw physical swapchain image (top-left origin, physW x physH RGBA8) to reconstruct the upright
// display image (logicalW x logicalH RGBA8).
std::vector<uint8_t> applyPresentationTransform(std::vector<uint8_t> const& raw,
        uint32_t physW, uint32_t physH, VkSurfaceTransformFlagBitsKHR preTransform,
        uint32_t logicalW, uint32_t logicalH) {
    std::vector<uint8_t> out(size_t(logicalW) * logicalH * 4, 0);
    for (uint32_t py = 0; py < physH; ++py) {
        for (uint32_t px = 0; px < physW; ++px) {
            uint32_t col = 0;
            uint32_t row = 0;
            switch (preTransform) {
                case VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR:
                    // App pre-rotated 90 deg CW; compositor undoes 90 deg CCW.
                    col = py;
                    row = (logicalH - 1) - px;
                    break;
                case VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR:
                    col = (logicalW - 1) - px;
                    row = (logicalH - 1) - py;
                    break;
                case VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR:
                    // App pre-rotated 270 deg CW (90 deg CCW); compositor undoes 90 deg CW.
                    col = (logicalW - 1) - py;
                    row = px;
                    break;
                case VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR:
                default:
                    col = px;
                    row = py;
                    break;
            }
            size_t const srcOff = (size_t(py) * physW + px) * 4;
            size_t const dstOff = (size_t(row) * logicalW + col) * 4;
            for (int c = 0; c < 4; ++c) {
                out[dstOff + c] = raw[srcOff + c];
            }
        }
    }
    return out;
}

} // anonymous namespace

TEST(VulkanSwapChainPreTransformTest, ImageUsageGatesTransferSrcAndMasksSupportedUsage) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;

    // 1. Default flags (no SWAP_CHAIN_CONFIG_READABLE): TRANSFER_SRC must NOT be requested.
    wsi.caps.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    auto scDefault = runner.api->createSwapChain(&dummyWindow, 0);
    runner.flushAndWait();
    ASSERT_EQ(wsi.createSwapchainCount, 1);
    EXPECT_NE(wsi.lastCreateInfo.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0u);
    EXPECT_NE(wsi.lastCreateInfo.imageUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0u);
    EXPECT_EQ(wsi.lastCreateInfo.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0u);
    runner.api->destroySwapChain(scDefault);
    runner.flushAndWait();

    // 2. With SWAP_CHAIN_CONFIG_READABLE: TRANSFER_SRC must be requested when supported.
    auto scReadable = runner.api->createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_READABLE);
    runner.flushAndWait();
    ASSERT_EQ(wsi.createSwapchainCount, 2);
    EXPECT_NE(wsi.lastCreateInfo.imageUsage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0u);
    EXPECT_NE(wsi.lastCreateInfo.imageUsage & VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0u);
    EXPECT_NE(wsi.lastCreateInfo.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT, 0u);
    runner.api->destroySwapChain(scReadable);
    runner.flushAndWait();

    // 3. Supported usage flags masking: unsupported TRANSFER_SRC / TRANSFER_DST must be masked out.
    wsi.caps.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    auto scMasked = runner.api->createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_READABLE);
    runner.flushAndWait();
    ASSERT_EQ(wsi.createSwapchainCount, 3);
    EXPECT_EQ(wsi.lastCreateInfo.imageUsage, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    runner.api->destroySwapChain(scMasked);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, SuboptimalAcquireUnchangedExtentSkipsRecreate) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    wsi.caps.currentExtent = { 64, 32 };
    wsi.caps.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
    // Simulate Android WSI returning VK_SUBOPTIMAL_KHR on every acquire while preTransform is
    // IDENTITY != currentTransform and the surface extent is unchanged.
    wsi.nextAcquireResult = VK_SUBOPTIMAL_KHR;
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_READABLE);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.api->makeCurrent(sc, sc);

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.0, 1.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    // Render and commit 3 frames; every frame must succeed with 0 recreations and 0 frame drops.
    for (int frame = 0; frame < 3; ++frame) {
        runner.api->makeCurrent(sc, sc);
        runner.api->beginFrame(0, 0, frame);
        runner.api->beginRenderPass(rt, params);
        runner.api->endRenderPass();
        runner.api->commit(sc);
        runner.api->endFrame(frame);
        runner.flushAndWait();
    }

    EXPECT_EQ(wsi.createSwapchainCount, 1);
    EXPECT_EQ(wsi.destroySwapchainCount, 0);
    EXPECT_EQ(wsi.acquireCount, 3);
    EXPECT_EQ(wsi.presentCount, 3);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, SuboptimalAcquireChangedExtentRecreatesSafely) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    wsi.caps.currentExtent = { 64, 32 };
    // Simulate a resize racing with acquire: hasResized() sees 64x32 initially, then
    // vkAcquireNextImageKHR returns VK_SUBOPTIMAL_KHR and caps.currentExtent becomes 96x48.
    wsi.nextAcquireResult = VK_SUBOPTIMAL_KHR;
    wsi.subsequentAcquireResult = VK_SUCCESS;
    wsi.changeExtentOnSuboptimalAcquire = true;
    wsi.extentAfterSuboptimalAcquire = { 96, 48 };
    wsi.consumeSuboptimalResultOnce = true;
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.api->makeCurrent(sc, sc);

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.25, 0.5, 0.75, 1.0 };
    params.viewport = { 0, 0, 96, 48 };

    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_EQ(wsi.createSwapchainCount, 2);
    EXPECT_EQ(wsi.destroySwapchainCount, 1);
    EXPECT_EQ(wsi.acquireCount, 2);
    EXPECT_EQ(wsi.presentCount, 1);
    EXPECT_EQ(wsi.lastCreateInfo.imageExtent.width, 96u);
    EXPECT_EQ(wsi.lastCreateInfo.imageExtent.height, 48u);

    // Every semaphore signaled by the suboptimal acquire must have been destroyed during recreate
    // and never reused on the subsequent acquire.
    EXPECT_FALSE(wsi.suboptimalSignaledSemaphores.empty());
    EXPECT_FALSE(wsi.reusedSuboptimalSemaphore);
    for (VkSemaphore sem : wsi.suboptimalSignaledSemaphores) {
        EXPECT_NE(wsi.destroyedSemaphores.count(sem), 0u);
    }

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, PersistentSuboptimalAfterRecreateStillPresents) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    MockSwapChainVulkanPlatform platform;
    platform.acquireResult = VK_SUBOPTIMAL_KHR;
    platform.reportResizedAfterFirstAcquire = true;

    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.api->makeCurrent(sc, sc);

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 1.0, 0.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    // Frame 1: acquire returns VK_SUBOPTIMAL_KHR with hasResized() == true -> recreates once ->
    // re-acquire STILL returns VK_SUBOPTIMAL_KHR -> must still present (no frame drop!).
    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_EQ(platform.recreateCalls, 1);
    EXPECT_EQ(platform.acquireCalls, 2);
    EXPECT_EQ(platform.presentCalls, 1);

    // Frame 2: acquire returns VK_SUBOPTIMAL_KHR with hasResized() == false -> 0 recreates, 1 present.
    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 1);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(1);
    runner.flushAndWait();

    EXPECT_EQ(platform.recreateCalls, 1);
    EXPECT_EQ(platform.acquireCalls, 3);
    EXPECT_EQ(platform.presentCalls, 2);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.flushAndWait();
}

TEST(VulkanSwapChainPreTransformTest, PreTransformExtentSwapClampingAndHasResized) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    utils::FeatureFlagManager featureFlags;
    featureFlags.features.backend.vulkan.enable_swapchain_pre_transform = true;

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    cfg.featureFlagManager = &featureFlags;
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    // Logical extent is 800x400; swapped is 400x800; maxImageExtent clamps height to 600.
    wsi.caps.currentExtent = { 800, 400 };
    wsi.caps.minImageExtent = { 16, 16 };
    wsi.caps.maxImageExtent = { 500, 600 };
    wsi.caps.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.api->makeCurrent(sc, sc);
    runner.flushAndWait();

    ASSERT_EQ(wsi.createSwapchainCount, 1);
    EXPECT_EQ(wsi.lastCreateInfo.preTransform, VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR);
    // Swapped (400, 800) clamped to maxImageExtent (500, 600) -> (400, 600).
    EXPECT_EQ(wsi.lastCreateInfo.imageExtent.width, 400u);
    EXPECT_EQ(wsi.lastCreateInfo.imageExtent.height, 600u);
    EXPECT_EQ(runner.driver->getSwapChainPreTransform(sc), SurfaceTransform::ROTATE_90);

    // Render a frame while rotated at unchanged logical extent: hasResized() must NOT trigger recreate.
    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.0, 0.0, 1.0, 1.0 };
    params.viewport = { 0, 0, 600, 400 };

    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_EQ(wsi.createSwapchainCount, 1);
    EXPECT_EQ(wsi.presentCount, 1);

    // Rotate from ROTATE_90 to ROTATE_270 (same logical extent, different transform): must recreate!
    wsi.caps.currentTransform = VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 1);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(1);
    runner.flushAndWait();

    EXPECT_EQ(wsi.createSwapchainCount, 2);
    EXPECT_EQ(wsi.lastCreateInfo.preTransform, VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
    EXPECT_EQ(runner.driver->getSwapChainPreTransform(sc), SurfaceTransform::ROTATE_270);

    // Unsupported mirror transform must fall back cleanly to IDENTITY.
    wsi.caps.supportedTransforms |= VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR;
    wsi.caps.currentTransform = VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_BIT_KHR;
    wsi.caps.currentExtent = { 64, 32 };
    wsi.caps.maxImageExtent = { 4096, 4096 };
    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 2);
    params.viewport = { 0, 0, 64, 32 };
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(2);
    runner.flushAndWait();

    EXPECT_EQ(wsi.createSwapchainCount, 3);
    EXPECT_EQ(wsi.lastCreateInfo.preTransform, VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);
    EXPECT_EQ(wsi.lastCreateInfo.imageExtent.width, 64u);
    EXPECT_EQ(wsi.lastCreateInfo.imageExtent.height, 32u);
    EXPECT_EQ(runner.driver->getSwapChainPreTransform(sc), SurfaceTransform::IDENTITY);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, FourQuadrantPixelParityDirectDriverApi) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    // Non-square logical dimensions catch width/height swap bugs immediately.
    constexpr uint32_t kLogicalW = 64;
    constexpr uint32_t kLogicalH = 32;

    std::string const vsSource(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy, 0.0, 1.0);
}
)");

    auto makeSolidFs = [](float r, float g, float b) {
        return std::string("#version 450 core\nlayout(location = 0) out vec4 fragColor;\nvoid main() {\n"
                           "    fragColor = vec4(") +
                std::to_string(r) + ", " + std::to_string(g) + ", " + std::to_string(b) +
                ", 1.0);\n}\n";
    };

    auto renderWithTransform = [&](VkSurfaceTransformFlagBitsKHR transform) -> std::vector<uint8_t> {
        bool const swapped = (transform == VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR ||
                transform == VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR);
        uint32_t const physW = swapped ? kLogicalH : kLogicalW;
        uint32_t const physH = swapped ? kLogicalW : kLogicalH;

        MockSwapChainVulkanPlatform platform;
        platform.physicalExtent = { physW, physH };
        platform.preTransform = transform;

        Platform::DriverConfig cfg{};
        StandaloneDriverRunner runner(platform, cfg);
        DriverApi& api = *runner.api;
        Cleanup cleanup(api);

        int dummyWindow = 1;
        auto sc = cleanup.add(api.createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_READABLE));
        auto rt = cleanup.add(api.createDefaultRenderTarget());
        api.makeCurrent(sc, sc);

        // Full-screen quad (2 triangles covering [-1, 1]^2) so each draw fills its scissored
        // viewport completely regardless of clip-space orientation.
        constexpr float kQuadVerts[] = {
            -1.0f, -1.0f, 0.0f, 1.0f,
             3.0f, -1.0f, 0.0f, 1.0f,
            -1.0f,  3.0f, 0.0f, 1.0f,
        };
        constexpr uint16_t kQuadIndices[] = { 0, 1, 2 };
        AttributeArray attrs{};
        attrs[0] = { .offset = 0, .stride = 16, .buffer = 0, .type = ElementType::FLOAT4 };
        auto vbi = cleanup.add(api.createVertexBufferInfo(1, 1, attrs));
        auto vb = cleanup.add(api.createVertexBuffer(3, vbi));
        auto vbo = cleanup.add(api.createBufferObject(
                sizeof(kQuadVerts), BufferObjectBinding::VERTEX, BufferUsage::STATIC));
        auto ib = cleanup.add(api.createIndexBuffer(ElementType::USHORT, 3, BufferUsage::STATIC));
        void* vbCopy = malloc(sizeof(kQuadVerts));
        memcpy(vbCopy, kQuadVerts, sizeof(kQuadVerts));
        api.updateBufferObject(vbo, BufferDescriptor(vbCopy, sizeof(kQuadVerts),
                [](void* p, size_t, void*) { free(p); }), 0);
        void* ibCopy = malloc(sizeof(kQuadIndices));
        memcpy(ibCopy, kQuadIndices, sizeof(kQuadIndices));
        api.updateIndexBuffer(ib, BufferDescriptor(ibCopy, sizeof(kQuadIndices),
                [](void* p, size_t, void*) { free(p); }), 0);
        api.setVertexBufferObject(vb, 0, vbo);
        auto rp = cleanup.add(api.createRenderPrimitive(vb, ib, PrimitiveType::TRIANGLES));

        Shader redShader(api, cleanup, ShaderConfig{ .vertexShader = vsSource, .fragmentShader = makeSolidFs(1, 0, 0) });
        Shader greenShader(api, cleanup, ShaderConfig{ .vertexShader = vsSource, .fragmentShader = makeSolidFs(0, 1, 0) });
        Shader blueShader(api, cleanup, ShaderConfig{ .vertexShader = vsSource, .fragmentShader = makeSolidFs(0, 0, 1) });
        Shader yellowShader(api, cleanup, ShaderConfig{ .vertexShader = vsSource, .fragmentShader = makeSolidFs(1, 1, 0) });
        Shader magentaShader(api, cleanup, ShaderConfig{ .vertexShader = vsSource, .fragmentShader = makeSolidFs(1, 0, 1) });

        auto drawRect = [&](Shader& shader, Viewport const& vp, Viewport const& scissorBox,
                                bool clearFirst) {
            RenderPassParams params{};
            if (clearFirst) {
                params.flags.clear = TargetBufferFlags::COLOR0;
                params.flags.discardStart = TargetBufferFlags::ALL;
                params.clearColor = { 0.0, 0.0, 0.0, 1.0 };
            } else {
                params.flags.clear = TargetBufferFlags::NONE;
                params.flags.discardStart = TargetBufferFlags::NONE;
            }
            params.flags.discardEnd = TargetBufferFlags::NONE;
            params.viewport = vp;

            PipelineState ps{};
            ps.rasterState.colorWrite = true;
            ps.rasterState.depthWrite = false;
            ps.rasterState.depthFunc = RasterState::DepthFunc::A;
            ps.rasterState.culling = CullingMode::NONE;
            ps.primitiveType = PrimitiveType::TRIANGLES;
            ps.vertexBufferInfo = vbi;
            shader.addProgramToPipelineState(ps);

            api.beginRenderPass(rt, params);
            api.scissor(scissorBox);
            api.bindPipeline(ps);
            api.bindRenderPrimitive(rp);
            api.draw2(0, 3, 1);
            api.endRenderPass();
        };

        api.beginFrame(0, 0, 0);
        // 4 asymmetric quadrants in logical OpenGL (bottom-left origin) coordinates:
        // Top-Left (y=[16,32), x=[0,32)): Red
        drawRect(redShader, { 0, 16, 32, 16 }, { 0, 16, 32, 16 }, true);
        // Top-Right (y=[16,32), x=[32,64)): Green
        drawRect(greenShader, { 32, 16, 32, 16 }, { 32, 16, 32, 16 }, false);
        // Bottom-Left (y=[0,16), x=[0,32)): Blue
        drawRect(blueShader, { 0, 0, 32, 16 }, { 0, 0, 32, 16 }, false);
        // Bottom-Right (y=[0,16), x=[32,64)): Yellow
        drawRect(yellowShader, { 32, 0, 32, 16 }, { 32, 0, 32, 16 }, false);
        // Asymmetric magenta sub-rect inside Top-Left using full viewport + tight scissor:
        drawRect(magentaShader, { 0, 0, kLogicalW, kLogicalH }, { 4, 22, 8, 6 }, false);

        // 1. Verify logical readPixels() returns upright logical pixels directly.
        std::vector<uint8_t> logicalPixels(size_t(kLogicalW) * kLogicalH * 4, 0);
        bool readDone = false;
        PixelBufferDescriptor pbd(logicalPixels.data(), logicalPixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
        api.readPixels(rt, 0, 0, kLogicalW, kLogicalH, std::move(pbd));

        // 2. Verify logical 1x1 sub-rect readPixels(24, 27, 1, 1) -> logical Top-Left (col=24, row=4) = Red.
        uint8_t onePixel[4] = {};
        bool onePixelDone = false;
        PixelBufferDescriptor onePbd(onePixel, sizeof(onePixel), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &onePixelDone);
        api.readPixels(rt, 24, 27, 1, 1, std::move(onePbd));

        // 3. Verify logical sub-rect with pbd.left / pbd.top / pbd.stride (magenta rect: x=4, y=22, 8x6).
        constexpr uint32_t kBufW = 16;
        constexpr uint32_t kBufH = 16;
        std::vector<uint8_t> paddedBuf(size_t(kBufW) * kBufH * 4, 0x77);
        bool paddedDone = false;
        PixelBufferDescriptor paddedPbd(paddedBuf.data(), paddedBuf.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE, 1, 3, 2, kBufW,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &paddedDone);
        api.readPixels(rt, 4, 22, 8, 6, std::move(paddedPbd));

        api.commit(sc);
        api.endFrame(0);
        runner.flushAndWait();
        EXPECT_TRUE(readDone);
        EXPECT_TRUE(onePixelDone);
        EXPECT_TRUE(paddedDone);

        EXPECT_EQ((math::ubyte4{ onePixel[0], onePixel[1], onePixel[2], onePixel[3] }),
                (math::ubyte4{ 255, 0, 0, 255 }))
                << "1x1 logical sub-rect mismatch for preTransform=" << static_cast<uint32_t>(transform);

        // Verify padded sub-rect wrote exact magenta inside [3..10] x [2..7] and left borders 0x77.
        auto paddedPixel = [&](uint32_t cx, uint32_t cy) {
            size_t const off = (size_t(cy) * kBufW + cx) * 4;
            return math::ubyte4{ paddedBuf[off], paddedBuf[off + 1], paddedBuf[off + 2],
                paddedBuf[off + 3] };
        };
        EXPECT_EQ(paddedPixel(0, 0), (math::ubyte4{ 0x77, 0x77, 0x77, 0x77 }));
        EXPECT_EQ(paddedPixel(3, 2), (math::ubyte4{ 255, 0, 255, 255 }));
        EXPECT_EQ(paddedPixel(10, 7), (math::ubyte4{ 255, 0, 255, 255 }));
        EXPECT_EQ(paddedPixel(11, 7), (math::ubyte4{ 0x77, 0x77, 0x77, 0x77 }));

        // 4. Read raw physical VkImage directly and undo via AOSP presentation transform to prove
        //    the physical swapchain buffer itself is pre-rotated with exact Vulkan handedness.
        EXPECT_NE(platform.lastPresentedImage, VK_NULL_HANDLE);
        if (platform.lastPresentedImage == VK_NULL_HANDLE) {
            return {};
        }
        std::vector<uint8_t> const rawPhysical = readRawVkImage(platform.getPhysicalDevice(),
                platform.getDevice(), platform.getGraphicsQueue(),
                platform.getGraphicsQueueFamilyIndex(), platform.lastPresentedImage, physW, physH);
        std::vector<uint8_t> const presentedPhysical = applyPresentationTransform(
                rawPhysical, physW, physH, transform, kLogicalW, kLogicalH);
        EXPECT_EQ(logicalPixels, presentedPhysical)
                << "Logical readPixels vs raw physical presentation mismatch for preTransform="
                << static_cast<uint32_t>(transform);

        return presentedPhysical;
    };

    std::vector<uint8_t> const identity =
            renderWithTransform(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR);

    // Sanity check identity quadrants & magenta marker (top-left origin: row 0 is top).
    auto pixelAt = [&](std::vector<uint8_t> const& img, uint32_t col, uint32_t row) {
        size_t const off = (size_t(row) * kLogicalW + col) * 4;
        return math::ubyte4{ img[off], img[off + 1], img[off + 2], img[off + 3] };
    };
    EXPECT_EQ(pixelAt(identity, 20, 4), (math::ubyte4{ 255, 0, 0, 255 }));   // Top-Left: Red
    EXPECT_EQ(pixelAt(identity, 48, 4), (math::ubyte4{ 0, 255, 0, 255 }));   // Top-Right: Green
    EXPECT_EQ(pixelAt(identity, 16, 24), (math::ubyte4{ 0, 0, 255, 255 }));  // Bottom-Left: Blue
    EXPECT_EQ(pixelAt(identity, 48, 24), (math::ubyte4{ 255, 255, 0, 255 }));// Bottom-Right: Yellow
    // Magenta scissor rect: GL x=[4,12), y=[22,28) -> top-left row=[4,10), col=[4,12).
    EXPECT_EQ(pixelAt(identity, 6, 6), (math::ubyte4{ 255, 0, 255, 255 }));

    for (VkSurfaceTransformFlagBitsKHR const transform : {
                 VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR,
                 VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR }) {
        std::vector<uint8_t> const rotated = renderWithTransform(transform);
        EXPECT_EQ(rotated, identity) << "Mismatch for preTransform=" << static_cast<uint32_t>(transform);
    }
}

TEST(VulkanSwapChainPreTransformTest, ReadPixelsAndBlitSkippedWhenTransferSrcUnsupported) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    // Surface supports ONLY COLOR_ATTACHMENT (no TRANSFER_SRC or TRANSFER_DST).
    wsi.caps.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    // Even though client requests SWAP_CHAIN_CONFIG_READABLE, surface caps mask TRANSFER_SRC out.
    auto sc = runner.api->createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_READABLE);
    auto rt = runner.api->createDefaultRenderTarget();
    auto offscreenTex = runner.api->createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 64, 32, 1, TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_DST);
    TargetBufferInfo offscreenColor{ offscreenTex };
    auto offscreenRt = runner.api->createRenderTarget(TargetBufferFlags::COLOR0, 64, 32, 1, 0,
            { offscreenColor }, {}, {});

    runner.api->makeCurrent(sc, sc);
    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 1.0, 0.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();

    std::vector<uint8_t> pixels(64 * 32 * 4, 0);
    bool readDone = false;
    PixelBufferDescriptor pbd(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
    runner.api->readPixels(rt, 0, 0, 64, 32, std::move(pbd));
    runner.api->blitDEPRECATED(TargetBufferFlags::COLOR0, offscreenRt, { 0, 0, 64, 32 }, rt,
            { 0, 0, 64, 32 }, SamplerMagFilter::NEAREST);

    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_TRUE(readDone);
    EXPECT_EQ(wsi.copyImageToBufferCount, 0);
    EXPECT_EQ(wsi.blitImageCount, 0);

    runner.api->destroyRenderTarget(offscreenRt);
    runner.api->destroyTexture(offscreenTex);
    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, SurfaceCapabilitiesErrorDoesNotSpuriouslyRecreate) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.flushAndWait();
    ASSERT_EQ(wsi.createSwapchainCount, 1);

    // Inject a non-SURFACE_LOST caps query error with poisoned output struct while acquire
    // returns VK_SUBOPTIMAL_KHR: must not read garbage caps or trigger spurious recreation.
    wsi.nextCapsResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    wsi.nextAcquireResult = VK_SUBOPTIMAL_KHR;

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.0, 0.5, 1.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_EQ(wsi.createSwapchainCount, 1);
    EXPECT_EQ(wsi.destroySwapchainCount, 0);
    EXPECT_EQ(wsi.presentCount, 1);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

namespace {
struct SemWaitProbe {
    VkSemaphore target = VK_NULL_HANDLE;
    bool waited = false;
    bool waitedBeforeRecreate = false;
    bool failZeroCmdbufWaitOnce = false;
    VkResult zeroCmdbufWaitFailure = VK_ERROR_OUT_OF_HOST_MEMORY;
    int failedZeroCmdbufWaits = 0;
    bool failQueueWaitIdleOnce = false;
    VkResult queueWaitIdleFailure = VK_ERROR_OUT_OF_HOST_MEMORY;
    int failedQueueWaitIdles = 0;
    PFN_vkQueueSubmit origQueueSubmit = nullptr;
    PFN_vkQueueWaitIdle origQueueWaitIdle = nullptr;
};
SemWaitProbe* gSemProbe = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL hookProbeQueueSubmit(VkQueue queue, uint32_t submitCount,
        VkSubmitInfo const* pSubmits, VkFence fence) {
    if (gSemProbe && gSemProbe->target != VK_NULL_HANDLE) {
        for (uint32_t i = 0; i < submitCount; ++i) {
            for (uint32_t j = 0; j < pSubmits[i].waitSemaphoreCount; ++j) {
                if (pSubmits[i].pWaitSemaphores[j] == gSemProbe->target) {
                    if (gSemProbe->failZeroCmdbufWaitOnce &&
                            pSubmits[i].commandBufferCount == 0) {
                        gSemProbe->failZeroCmdbufWaitOnce = false;
                        ++gSemProbe->failedZeroCmdbufWaits;
                        return gSemProbe->zeroCmdbufWaitFailure;
                    }
                    gSemProbe->waited = true;
                }
            }
        }
    }
    return gSemProbe->origQueueSubmit(queue, submitCount, pSubmits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL hookProbeQueueWaitIdle(VkQueue queue) {
    if (gSemProbe && gSemProbe->waited && gSemProbe->failQueueWaitIdleOnce) {
        gSemProbe->failQueueWaitIdleOnce = false;
        ++gSemProbe->failedQueueWaitIdles;
        // Drain on llvmpipe so teardown stays clean while returning the injected error.
        gSemProbe->origQueueWaitIdle(queue);
        return gSemProbe->queueWaitIdleFailure;
    }
    return gSemProbe->origQueueWaitIdle(queue);
}
} // anonymous namespace

TEST(VulkanSwapChainPreTransformTest, CustomPlatformSuboptimalRecreateConsumesSignaledSemaphore) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    // Custom VulkanPlatform subclass that retains the same VkSemaphore across recreate().
    class RetainingSemPlatform : public MockSwapChainVulkanPlatform {
    public:
        VkSemaphore retainedSem = VK_NULL_HANDLE;

        SwapChainPtr createSwapChain(void* nw, uint64_t flags, VkExtent2D ext) override {
            VkSemaphoreCreateInfo const semInfo{ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            EXPECT_EQ(bluevk::vkCreateSemaphore(getDevice(), &semInfo, nullptr, &retainedSem),
                    VK_SUCCESS);
            return MockSwapChainVulkanPlatform::createSwapChain(nw, flags, ext);
        }

        VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
            VkResult const res = MockSwapChainVulkanPlatform::acquire(handle, outImageSyncData);
            outImageSyncData->imageReadySemaphore = retainedSem;
            // Signal the semaphore on the queue just like real WSI.
            VkSubmitInfo const signalSubmit{
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .signalSemaphoreCount = 1,
                .pSignalSemaphores = &retainedSem,
            };
            EXPECT_EQ(bluevk::vkQueueSubmit(getGraphicsQueue(), 1, &signalSubmit, VK_NULL_HANDLE),
                    VK_SUCCESS);
            return res;
        }

        VkResult recreate(SwapChainPtr handle) override {
            if (gSemProbe && gSemProbe->waited) {
                gSemProbe->waitedBeforeRecreate = true;
            }
            return MockSwapChainVulkanPlatform::recreate(handle);
        }

        void destroy(SwapChainPtr handle) override {
            MockSwapChainVulkanPlatform::destroy(handle);
            if (retainedSem != VK_NULL_HANDLE) {
                bluevk::vkDestroySemaphore(getDevice(), retainedSem, nullptr);
                retainedSem = VK_NULL_HANDLE;
            }
        }
    };

    RetainingSemPlatform platform;
    platform.acquireResult = VK_SUBOPTIMAL_KHR;
    platform.reportResizedAfterFirstAcquire = true;

    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.flushAndWait();

    SemWaitProbe probe{};
    probe.target = platform.retainedSem;
    probe.origQueueSubmit = bluevk::vkQueueSubmit;
    gSemProbe = &probe;
    bluevk::vkQueueSubmit = hookProbeQueueSubmit;

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.0, 1.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    bluevk::vkQueueSubmit = probe.origQueueSubmit;
    gSemProbe = nullptr;

    EXPECT_TRUE(probe.waited);
    EXPECT_TRUE(probe.waitedBeforeRecreate);
    EXPECT_EQ(platform.recreateCalls, 1);
    EXPECT_EQ(platform.presentCalls, 1);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, FailedSwapChainCreateNeverCallsAcquireWithNullSwapchain) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    // Inject transient OOM on caps query during initial swapchain creation.
    wsi.nextCapsResult = VK_ERROR_OUT_OF_HOST_MEMORY;
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.flushAndWait();
    EXPECT_EQ(wsi.createSwapchainCount, 0);

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.0, 1.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    // Frame 1: caps still fails -> recreate fails cleanly, vkAcquireNextImageKHR(NULL) NEVER called.
    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_EQ(wsi.nullSwapchainAcquireCalls, 0);
    EXPECT_EQ(wsi.acquireCount, 0);
    EXPECT_EQ(wsi.presentCount, 0);

    // Frame 2: caps recovers -> hasResized() sees mSwapchain == NULL, recreates and presents!
    wsi.nextCapsResult = VK_SUCCESS;
    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 1);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(1);
    runner.flushAndWait();

    EXPECT_EQ(wsi.nullSwapchainAcquireCalls, 0);
    EXPECT_EQ(wsi.createSwapchainCount, 1);
    EXPECT_EQ(wsi.acquireCount, 1);
    EXPECT_EQ(wsi.presentCount, 1);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, SurfaceLostUnboundSwapChainReadPixelsAndBlitDoNotCrash) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    HookedSurfaceVulkanPlatform platform;
    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    FakeWsiState wsi;
    wsi.physicalDevice = platform.getPhysicalDevice();
    wsi.device = platform.getDevice();
    wsi.queue = platform.getGraphicsQueue();
    ScopedWsiHooks hooks(wsi);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, SWAP_CHAIN_CONFIG_READABLE);
    auto rt = runner.api->createDefaultRenderTarget();
    auto offscreenTex = runner.api->createTexture(SamplerType::SAMPLER_2D, 1, TextureFormat::RGBA8,
            1, 64, 32, 1,
            TextureUsage::COLOR_ATTACHMENT | TextureUsage::BLIT_SRC | TextureUsage::BLIT_DST);
    TargetBufferInfo offscreenColor{ offscreenTex };
    auto offscreenRt = runner.api->createRenderTarget(TargetBufferFlags::COLOR0, 64, 32, 1, 0,
            { offscreenColor }, {}, {});
    runner.flushAndWait();

    // Lose the surface on acquire so mDefaultRenderTarget stays unbound.
    wsi.nextAcquireResult = VK_ERROR_SURFACE_LOST_KHR;

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 1.0, 0.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();

    std::vector<uint8_t> colorPixels(64 * 32 * 4, 0);
    bool colorDone = false;
    PixelBufferDescriptor colorPbd(colorPixels.data(), colorPixels.size(), PixelDataFormat::RGBA,
            PixelDataType::UBYTE,
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &colorDone);
    runner.api->readPixels(rt, 0, 0, 64, 32, std::move(colorPbd));

    std::vector<float> depthPixels(64 * 32, 0.0f);
    bool depthDone = false;
    PixelBufferDescriptor depthPbd(depthPixels.data(), depthPixels.size() * sizeof(float),
            PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
            [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &depthDone);
    runner.api->readPixels(rt, 0, 0, 64, 32, std::move(depthPbd));

    // Both swapchain-as-src and swapchain-as-dst blits must skip cleanly without crashing.
    runner.api->blitDEPRECATED(TargetBufferFlags::COLOR0, offscreenRt, { 0, 0, 64, 32 }, rt,
            { 0, 0, 64, 32 }, SamplerMagFilter::NEAREST);
    runner.api->blitDEPRECATED(TargetBufferFlags::COLOR0, rt, { 0, 0, 64, 32 }, offscreenRt,
            { 0, 0, 64, 32 }, SamplerMagFilter::NEAREST);

    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    EXPECT_TRUE(colorDone);
    EXPECT_TRUE(depthDone);
    EXPECT_EQ(wsi.copyImageToBufferCount, 0);
    EXPECT_EQ(wsi.blitImageCount, 0);

    runner.api->destroyRenderTarget(offscreenRt);
    runner.api->destroyTexture(offscreenTex);
    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, SuboptimalSemaphoreWaitOomDoesNotRecreateWithSignaledSemaphore) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    class RetainingSemPlatformOom : public MockSwapChainVulkanPlatform {
    public:
        VkSemaphore retainedSem = VK_NULL_HANDLE;

        SwapChainPtr createSwapChain(void* nw, uint64_t flags, VkExtent2D ext) override {
            VkSemaphoreCreateInfo const semInfo{ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            EXPECT_EQ(bluevk::vkCreateSemaphore(getDevice(), &semInfo, nullptr, &retainedSem),
                    VK_SUCCESS);
            return MockSwapChainVulkanPlatform::createSwapChain(nw, flags, ext);
        }

        VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
            VkResult const res = MockSwapChainVulkanPlatform::acquire(handle, outImageSyncData);
            outImageSyncData->imageReadySemaphore = retainedSem;
            VkSubmitInfo const signalSubmit{
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .signalSemaphoreCount = 1,
                .pSignalSemaphores = &retainedSem,
            };
            EXPECT_EQ(bluevk::vkQueueSubmit(getGraphicsQueue(), 1, &signalSubmit, VK_NULL_HANDLE),
                    VK_SUCCESS);
            return res;
        }

        void destroy(SwapChainPtr handle) override {
            MockSwapChainVulkanPlatform::destroy(handle);
            if (retainedSem != VK_NULL_HANDLE) {
                bluevk::vkDestroySemaphore(getDevice(), retainedSem, nullptr);
                retainedSem = VK_NULL_HANDLE;
            }
        }
    };

    RetainingSemPlatformOom platform;
    platform.acquireResult = VK_SUBOPTIMAL_KHR;
    platform.reportResizedAfterFirstAcquire = true;

    Platform::DriverConfig cfg{};
    StandaloneDriverRunner runner(platform, cfg);

    int dummyWindow = 1;
    auto sc = runner.api->createSwapChain(&dummyWindow, 0);
    auto rt = runner.api->createDefaultRenderTarget();
    runner.flushAndWait();

    SemWaitProbe probe{};
    probe.target = platform.retainedSem;
    probe.failZeroCmdbufWaitOnce = true;
    probe.origQueueSubmit = bluevk::vkQueueSubmit;
    gSemProbe = &probe;
    bluevk::vkQueueSubmit = hookProbeQueueSubmit;

    RenderPassParams params{};
    params.flags.clear = TargetBufferFlags::COLOR0;
    params.flags.discardStart = TargetBufferFlags::ALL;
    params.flags.discardEnd = TargetBufferFlags::NONE;
    params.clearColor = { 0.0, 1.0, 0.0, 1.0 };
    params.viewport = { 0, 0, 64, 32 };

    runner.api->makeCurrent(sc, sc);
    runner.api->beginFrame(0, 0, 0);
    runner.api->beginRenderPass(rt, params);
    runner.api->endRenderPass();
    runner.api->commit(sc);
    runner.api->endFrame(0);
    runner.flushAndWait();

    bluevk::vkQueueSubmit = probe.origQueueSubmit;
    gSemProbe = nullptr;

    // The 0-cmdbuf wait failed with OOM: must NOT recreate with the semaphore still signaled,
    // and must consume it via normal injectDependency() and present the acquired suboptimal image.
    EXPECT_EQ(probe.failedZeroCmdbufWaits, 1);
    EXPECT_EQ(platform.acquireCalls, 1);
    EXPECT_EQ(platform.recreateCalls, 0);
    EXPECT_TRUE(probe.waited);
    EXPECT_EQ(platform.presentCalls, 1);

    runner.api->destroyRenderTarget(rt);
    runner.api->destroySwapChain(sc);
    runner.terminate();
}

TEST(VulkanSwapChainPreTransformTest, SuboptimalSemaphoreWaitFatalOrIdleErrorDoesNotReacquire) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "Vulkan-only test.";
    }

    class RetainingSemPlatformFatal : public MockSwapChainVulkanPlatform {
    public:
        VkSemaphore retainedSem = VK_NULL_HANDLE;

        SwapChainPtr createSwapChain(void* nw, uint64_t flags, VkExtent2D ext) override {
            VkSemaphoreCreateInfo const semInfo{ .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            EXPECT_EQ(bluevk::vkCreateSemaphore(getDevice(), &semInfo, nullptr, &retainedSem),
                    VK_SUCCESS);
            return MockSwapChainVulkanPlatform::createSwapChain(nw, flags, ext);
        }

        VkResult acquire(SwapChainPtr handle, ImageSyncData* outImageSyncData) override {
            VkResult const res = MockSwapChainVulkanPlatform::acquire(handle, outImageSyncData);
            outImageSyncData->imageReadySemaphore = retainedSem;
            VkSubmitInfo const signalSubmit{
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .signalSemaphoreCount = 1,
                .pSignalSemaphores = &retainedSem,
            };
            EXPECT_EQ(bluevk::vkQueueSubmit(getGraphicsQueue(), 1, &signalSubmit, VK_NULL_HANDLE),
                    VK_SUCCESS);
            return res;
        }

        void destroy(SwapChainPtr handle) override {
            MockSwapChainVulkanPlatform::destroy(handle);
            if (retainedSem != VK_NULL_HANDLE) {
                bluevk::vkDestroySemaphore(getDevice(), retainedSem, nullptr);
                retainedSem = VK_NULL_HANDLE;
            }
        }
    };

    // Case A: VK_ERROR_DEVICE_LOST on the 0-cmdbuf vkQueueSubmit wait.
    // Case B: VK_ERROR_OUT_OF_HOST_MEMORY on vkQueueWaitIdle after the 0-cmdbuf wait succeeds.
    for (bool const failWaitIdle : { false, true }) {
        RetainingSemPlatformFatal platform;
        platform.acquireResult = VK_SUBOPTIMAL_KHR;
        platform.reportResizedAfterFirstAcquire = true;

        Platform::DriverConfig cfg{};
        StandaloneDriverRunner runner(platform, cfg);

        int dummyWindow = 1;
        auto sc = runner.api->createSwapChain(&dummyWindow, 0);
        auto rt = runner.api->createDefaultRenderTarget();
        runner.flushAndWait();

        SemWaitProbe probe{};
        probe.target = platform.retainedSem;
        probe.failZeroCmdbufWaitOnce = !failWaitIdle;
        probe.zeroCmdbufWaitFailure = VK_ERROR_DEVICE_LOST;
        probe.failQueueWaitIdleOnce = failWaitIdle;
        probe.queueWaitIdleFailure = VK_ERROR_OUT_OF_HOST_MEMORY;
        probe.origQueueSubmit = bluevk::vkQueueSubmit;
        probe.origQueueWaitIdle = bluevk::vkQueueWaitIdle;
        gSemProbe = &probe;
        bluevk::vkQueueSubmit = hookProbeQueueSubmit;
        bluevk::vkQueueWaitIdle = hookProbeQueueWaitIdle;

        RenderPassParams params{};
        params.flags.clear = TargetBufferFlags::COLOR0;
        params.flags.discardStart = TargetBufferFlags::ALL;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        params.clearColor = { 0.0, 1.0, 0.0, 1.0 };
        params.viewport = { 0, 0, 64, 32 };

        runner.api->makeCurrent(sc, sc);
        runner.api->beginFrame(0, 0, 0);
        runner.api->beginRenderPass(rt, params);
        runner.api->endRenderPass();
        runner.api->commit(sc);
        runner.api->endFrame(0);
        runner.flushAndWait();

        bluevk::vkQueueSubmit = probe.origQueueSubmit;
        bluevk::vkQueueWaitIdle = probe.origQueueWaitIdle;
        gSemProbe = nullptr;

        EXPECT_EQ(platform.acquireCalls, 1) << "failWaitIdle=" << failWaitIdle;
        EXPECT_EQ(platform.recreateCalls, 0) << "failWaitIdle=" << failWaitIdle;
        EXPECT_EQ(platform.presentCalls, 0) << "failWaitIdle=" << failWaitIdle;
        if (failWaitIdle) {
            EXPECT_EQ(probe.failedQueueWaitIdles, 1);
        } else {
            EXPECT_EQ(probe.failedZeroCmdbufWaits, 1);
        }

        runner.api->destroyRenderTarget(rt);
        runner.api->destroySwapChain(sc);
        runner.terminate();
    }
}

} // namespace test

#endif // defined(FILAMENT_DRIVER_SUPPORTS_VULKAN)
