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
#include "Skip.h"
#include "TrianglePrimitive.h"

#include "vulkan/platform/VulkanPlatformSwapChainImpl.h"
#include "vulkan/utils/Image.h"
#include "vulkan/VulkanContext.h"
#include "vulkan/VulkanDriver.h"
#include "vulkan/VulkanReadPixels.h"
#include "vulkan/VulkanSwapChain.h"
#include "vulkan/VulkanTexture.h"

#include <private/backend/CommandBufferQueue.h>
#include <private/backend/CommandStream.h>

#include <backend/DriverEnums.h>
#include <backend/PixelBufferDescriptor.h>
#include <backend/platforms/VulkanPlatform.h>

#include <bluevk/BlueVK.h>

#include <utils/Panic.h>

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace test {

using namespace filament;
using namespace filament::backend;

struct VulkanSwapChainMemoryTestPeer {
    static VulkanContext& getContext(VulkanDriver& driver) {
        return driver.mContext;
    }

    static fvkmemory::ResourceManager* getResourceManager(VulkanDriver& driver) {
        return &driver.mResourceManager;
    }

    static VmaAllocator getAllocator(VulkanDriver& driver) {
        return driver.mAllocator;
    }

    static VulkanCommands* getCommands(VulkanDriver& driver) {
        return &driver.mCommands;
    }

    static VulkanStagePool& getStagePool(VulkanDriver& driver) {
        return driver.mStagePool;
    }

    static VulkanReadPixels& getReadPixels(VulkanDriver& driver) {
        return driver.mReadPixels;
    }

    static fvkmemory::resource_ptr<VulkanSwapChain> getCurrentSwapChain(VulkanDriver& driver) {
        return driver.mCurrentSwapChain;
    }

    static fvkmemory::resource_ptr<VulkanRenderTarget> getDefaultRenderTarget(
            VulkanDriver& driver) {
        return driver.mDefaultRenderTarget;
    }

    struct ScopedDepthFormatsOverride {
        VulkanContext& ctx;
        fvkutils::VkFormatList saved;

        ScopedDepthFormatsOverride(VulkanContext& c, VkFormat forcedFormat)
            : ctx(c), saved(c.mDepthStencilFormats) {
            ctx.mDepthStencilFormats = fvkutils::VkFormatList(1);
            ctx.mDepthStencilFormats[0] = forcedFormat;
        }

        ~ScopedDepthFormatsOverride() {
            ctx.mDepthStencilFormats = std::move(saved);
        }

        ScopedDepthFormatsOverride(ScopedDepthFormatsOverride const&) = delete;
        ScopedDepthFormatsOverride& operator=(ScopedDepthFormatsOverride const&) = delete;
    };

    struct ScopedLazyMemoryOverride {
        VulkanContext& ctx;
        VkPhysicalDeviceMemoryProperties savedProps;
        bool savedLazySupported;
        uint32_t deviceLocalType = VK_MAX_MEMORY_TYPES;
        uint32_t lazyType = VK_MAX_MEMORY_TYPES;

        explicit ScopedLazyMemoryOverride(VulkanContext& c)
            : ctx(c),
              savedProps(c.mMemoryProperties),
              savedLazySupported(c.mLazilyAllocatedMemorySupported) {
            VulkanContext const lazy = makeLazyMemoryContext(c, deviceLocalType, lazyType);
            ctx.mMemoryProperties = lazy.mMemoryProperties;
            ctx.mLazilyAllocatedMemorySupported = true;
        }

        ~ScopedLazyMemoryOverride() {
            ctx.mMemoryProperties = savedProps;
            ctx.mLazilyAllocatedMemorySupported = savedLazySupported;
        }

        ScopedLazyMemoryOverride(ScopedLazyMemoryOverride const&) = delete;
        ScopedLazyMemoryOverride& operator=(ScopedLazyMemoryOverride const&) = delete;
    };

    // Builds a synthetic VulkanContext with a DEVICE_LOCAL | LAZILY_ALLOCATED memory type at
    // `outLazyTypeIndex` while keeping a valid real DEVICE_LOCAL type at `outDeviceLocalTypeIndex`.
    static VulkanContext makeLazyMemoryContext(VulkanContext const& base,
            uint32_t& outDeviceLocalTypeIndex, uint32_t& outLazyTypeIndex) {
        VulkanContext ctx;
        ctx.mMemoryProperties = base.mMemoryProperties;
        ctx.mDepthStencilFormats = base.mDepthStencilFormats;
        ctx.mBlittableDepthStencilFormats = base.mBlittableDepthStencilFormats;
        ctx.mLazilyAllocatedMemorySupported = true;

        outDeviceLocalTypeIndex = VK_MAX_MEMORY_TYPES;
        for (uint32_t i = 0; i < ctx.mMemoryProperties.memoryTypeCount; ++i) {
            VkMemoryPropertyFlags const flags = ctx.mMemoryProperties.memoryTypes[i].propertyFlags;
            if ((flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                    !(flags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) {
                outDeviceLocalTypeIndex = i;
                break;
            }
        }
        assert_invariant(outDeviceLocalTypeIndex < VK_MAX_MEMORY_TYPES);

        outLazyTypeIndex = VK_MAX_MEMORY_TYPES;
        for (uint32_t i = 0; i < ctx.mMemoryProperties.memoryTypeCount; ++i) {
            VkMemoryPropertyFlags const flags = ctx.mMemoryProperties.memoryTypes[i].propertyFlags;
            if ((flags & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                 VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) ==
                    (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                            VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) {
                outLazyTypeIndex = i;
                break;
            }
        }
        if (outLazyTypeIndex >= VK_MAX_MEMORY_TYPES) {
            assert_invariant(ctx.mMemoryProperties.memoryTypeCount < VK_MAX_MEMORY_TYPES);
            outLazyTypeIndex = ctx.mMemoryProperties.memoryTypeCount++;
            ctx.mMemoryProperties.memoryTypes[outLazyTypeIndex] = {
                .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                        VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT,
                .heapIndex = ctx.mMemoryProperties.memoryTypes[outDeviceLocalTypeIndex].heapIndex,
            };
        }
        return ctx;
    }
};

namespace {

constexpr uint32_t kSize = 64;

// Covers the center pixel (32, 32) at depth 0.25 while leaving corner (0, 0) untouched.
std::string const kCenterDepthVertexShader(R"(#version 450 core
layout(location = 0) in vec4 mesh_position;
void main() {
    gl_Position = vec4(mesh_position.xy * 0.5 + vec2(0.25, 0.25), 0.25, 1.0);
}
)");

std::string const kSolidGreenFragmentShader(R"(#version 450 core
layout(location = 0) out vec4 fragColor;
void main() {
    fragColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)");

template<typename Handle>
Handle makeFakeVkHandle(uintptr_t value) noexcept {
    if constexpr (std::is_pointer_v<Handle>) {
        return reinterpret_cast<Handle>(value);
    } else {
        return static_cast<Handle>(value);
    }
}

template<typename FnPtr>
struct ScopedBlueVkHook {
    FnPtr& slot;
    FnPtr saved;

    ScopedBlueVkHook(FnPtr& slotRef, FnPtr replacement) noexcept : slot(slotRef), saved(slotRef) {
        slot = replacement;
    }

    ~ScopedBlueVkHook() {
        slot = saved;
    }

    ScopedBlueVkHook(ScopedBlueVkHook const&) = delete;
    ScopedBlueVkHook& operator=(ScopedBlueVkHook const&) = delete;
};

struct ImageCreateRecord {
    VkImage image = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageUsageFlags usage = 0;
};

struct RenderPassCreateRecord {
    bool hasDepth = false;
    bool hasStencil = false;
    VkAttachmentStoreOp depthStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkAttachmentStoreOp stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
};

struct PipelineBarrierRecord {
    VkPipelineStageFlags srcStageMask = 0;
    VkPipelineStageFlags dstStageMask = 0;
    VkImage image = VK_NULL_HANDLE;
    VkAccessFlags srcAccessMask = 0;
    VkAccessFlags dstAccessMask = 0;
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout newLayout = VK_IMAGE_LAYOUT_UNDEFINED;
};

// Shared hook state for BlueVK interceptors (single-threaded backend test execution).
struct HookState {
    PFN_vkCreateImage origCreateImage = nullptr;
    PFN_vkDestroyImage origDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements origGetImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory origAllocateMemory = nullptr;
    PFN_vkCreateRenderPass origCreateRenderPass = nullptr;
    PFN_vkCmdPipelineBarrier origCmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyImageToBuffer origCmdCopyImageToBuffer = nullptr;

    std::vector<ImageCreateRecord> createdImages;
    std::vector<VkImage> destroyedImages;
    std::vector<uint32_t> allocatedMemoryTypes;
    std::vector<RenderPassCreateRecord> createdRenderPasses;
    std::vector<PipelineBarrierRecord> imageBarriers;
    uint32_t copyImageToBufferCount = 0;

    // Synthetic lazy memory simulation controls.
    bool simulateLazyMemory = false;
    bool allowLazyForDepth = false;
    uint32_t syntheticLazyTypeIndex = VK_MAX_MEMORY_TYPES;
    uint32_t fallbackDeviceLocalTypeIndex = VK_MAX_MEMORY_TYPES;
    VkImage trackedTransientDepthImage = VK_NULL_HANDLE;

    // Synthetic surface / swapchain controls.
    VkSurfaceCapabilitiesKHR fakeSurfaceCaps = {};
    uint32_t lastSwapchainMinImageCount = 0;
    VkImage fakeSwapchainImages[4] = {
        makeFakeVkHandle<VkImage>(0x1001),
        makeFakeVkHandle<VkImage>(0x1002),
        makeFakeVkHandle<VkImage>(0x1003),
        makeFakeVkHandle<VkImage>(0x1004),
    };
    uint32_t fakeSwapchainImageCount = 0;
    bool swapchainCreated = false;
    bool swapchainDestroyed = false;
    bool surfaceDestroyed = false;
};

HookState* gHook = nullptr;

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateImage(VkDevice device,
        VkImageCreateInfo const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkImage* pImage) {
    VkImageCreateInfo actualInfo = *pCreateInfo;
    bool const requestedTransient =
            (pCreateInfo->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0;
    if (gHook->simulateLazyMemory && requestedTransient) {
        // llvmpipe does not support TRANSIENT_ATTACHMENT with real non-lazy memory if validation
        // were active, or may ignore it; keep the real usage clean when simulating lazy memory.
        actualInfo.usage &= ~VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    }
    VkResult const res = gHook->origCreateImage(device, &actualInfo, pAllocator, pImage);
    if (res == VK_SUCCESS) {
        gHook->createdImages.push_back({
            .image = *pImage,
            .format = pCreateInfo->format,
            .usage = pCreateInfo->usage,
        });
        if (gHook->simulateLazyMemory && requestedTransient &&
                (fvkutils::isVkDepthFormat(pCreateInfo->format) ||
                        fvkutils::isVkStencilFormat(pCreateInfo->format))) {
            gHook->trackedTransientDepthImage = *pImage;
        }
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL hookedDestroyImage(VkDevice device, VkImage image,
        VkAllocationCallbacks const* pAllocator) {
    gHook->destroyedImages.push_back(image);
    if (image == gHook->trackedTransientDepthImage) {
        gHook->trackedTransientDepthImage = VK_NULL_HANDLE;
    }
    gHook->origDestroyImage(device, image, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL hookedGetImageMemoryRequirements(VkDevice device, VkImage image,
        VkMemoryRequirements* pMemoryRequirements) {
    gHook->origGetImageMemoryRequirements(device, image, pMemoryRequirements);
    if (gHook->simulateLazyMemory && image == gHook->trackedTransientDepthImage) {
        uint32_t const lazyBit = 1u << gHook->syntheticLazyTypeIndex;
        if (gHook->allowLazyForDepth) {
            pMemoryRequirements->memoryTypeBits |= lazyBit;
        } else {
            pMemoryRequirements->memoryTypeBits &= ~lazyBit;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL hookedAllocateMemory(VkDevice device,
        VkMemoryAllocateInfo const* pAllocateInfo, VkAllocationCallbacks const* pAllocator,
        VkDeviceMemory* pMemory) {
    gHook->allocatedMemoryTypes.push_back(pAllocateInfo->memoryTypeIndex);
    VkMemoryAllocateInfo actualInfo = *pAllocateInfo;
    if (gHook->simulateLazyMemory &&
            actualInfo.memoryTypeIndex == gHook->syntheticLazyTypeIndex) {
        actualInfo.memoryTypeIndex = gHook->fallbackDeviceLocalTypeIndex;
    }
    return gHook->origAllocateMemory(device, &actualInfo, pAllocator, pMemory);
}

VKAPI_ATTR VkResult VKAPI_CALL hookedCreateRenderPass(VkDevice device,
        VkRenderPassCreateInfo const* pCreateInfo, VkAllocationCallbacks const* pAllocator,
        VkRenderPass* pRenderPass) {
    RenderPassCreateRecord rec;
    for (uint32_t i = 0; i < pCreateInfo->attachmentCount; ++i) {
        VkAttachmentDescription const& att = pCreateInfo->pAttachments[i];
        bool const isDepth = fvkutils::isVkDepthFormat(att.format);
        bool const isStencil = fvkutils::isVkStencilFormat(att.format);
        if (isDepth || isStencil) {
            rec.hasDepth = isDepth;
            rec.hasStencil = isStencil;
            rec.depthStoreOp = att.storeOp;
            rec.stencilStoreOp = att.stencilStoreOp;
        }
    }
    gHook->createdRenderPasses.push_back(rec);
    return gHook->origCreateRenderPass(device, pCreateInfo, pAllocator, pRenderPass);
}

VKAPI_ATTR void VKAPI_CALL hookedCmdPipelineBarrier(VkCommandBuffer commandBuffer,
        VkPipelineStageFlags srcStageMask, VkPipelineStageFlags dstStageMask,
        VkDependencyFlags dependencyFlags, uint32_t memoryBarrierCount,
        VkMemoryBarrier const* pMemoryBarriers, uint32_t bufferMemoryBarrierCount,
        VkBufferMemoryBarrier const* pBufferMemoryBarriers, uint32_t imageMemoryBarrierCount,
        VkImageMemoryBarrier const* pImageMemoryBarriers) {
    for (uint32_t i = 0; i < imageMemoryBarrierCount; ++i) {
        VkImageMemoryBarrier const& b = pImageMemoryBarriers[i];
        gHook->imageBarriers.push_back({
            .srcStageMask = srcStageMask,
            .dstStageMask = dstStageMask,
            .image = b.image,
            .srcAccessMask = b.srcAccessMask,
            .dstAccessMask = b.dstAccessMask,
            .oldLayout = b.oldLayout,
            .newLayout = b.newLayout,
        });
    }
    gHook->origCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
            memoryBarrierCount, pMemoryBarriers, bufferMemoryBarrierCount, pBufferMemoryBarriers,
            imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL hookedCmdCopyImageToBuffer(VkCommandBuffer commandBuffer,
        VkImage srcImage, VkImageLayout srcImageLayout, VkBuffer dstBuffer, uint32_t regionCount,
        VkBufferImageCopy const* pRegions) {
    ++gHook->copyImageToBufferCount;
    gHook->origCmdCopyImageToBuffer(commandBuffer, srcImage, srcImageLayout, dstBuffer, regionCount,
            pRegions);
}

VKAPI_ATTR VkResult VKAPI_CALL fakeGetSurfaceCapabilities(VkPhysicalDevice, VkSurfaceKHR,
        VkSurfaceCapabilitiesKHR* pCaps) {
    *pCaps = gHook->fakeSurfaceCaps;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeGetSurfaceFormats(VkPhysicalDevice, VkSurfaceKHR,
        uint32_t* pCount, VkSurfaceFormatKHR* pFormats) {
    if (!pFormats) {
        *pCount = 1;
        return VK_SUCCESS;
    }
    if (*pCount >= 1) {
        pFormats[0] = {
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
        };
        *pCount = 1;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeGetSurfacePresentModes(VkPhysicalDevice, VkSurfaceKHR,
        uint32_t* pCount, VkPresentModeKHR* pModes) {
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

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateSwapchain(VkDevice,
        VkSwapchainCreateInfoKHR const* pCreateInfo, VkAllocationCallbacks const*,
        VkSwapchainKHR* pSwapchain) {
    gHook->swapchainCreated = true;
    gHook->lastSwapchainMinImageCount = pCreateInfo->minImageCount;
    gHook->fakeSwapchainImageCount = std::min(pCreateInfo->minImageCount, 4u);
    *pSwapchain = makeFakeVkHandle<VkSwapchainKHR>(0x2001);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeGetSwapchainImages(VkDevice, VkSwapchainKHR,
        uint32_t* pCount, VkImage* pImages) {
    if (!pImages) {
        *pCount = gHook->fakeSwapchainImageCount;
        return VK_SUCCESS;
    }
    uint32_t const n = std::min(*pCount, gHook->fakeSwapchainImageCount);
    for (uint32_t i = 0; i < n; ++i) {
        pImages[i] = gHook->fakeSwapchainImages[i];
    }
    *pCount = n;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroySwapchain(VkDevice, VkSwapchainKHR,
        VkAllocationCallbacks const*) {
    gHook->swapchainDestroyed = true;
}

VKAPI_ATTR void VKAPI_CALL fakeDestroySurface(VkInstance, VkSurfaceKHR,
        VkAllocationCallbacks const*) {
    gHook->surfaceDestroyed = true;
}

} // anonymous namespace

// Pure unit tests for VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount().
TEST(VulkanSwapChainImageCountTest, DefaultHeuristicCapsAtThree) {
    // Customization defaults to 0 (automatic heuristic).
    VulkanPlatform::Customization const defaults;
    EXPECT_EQ(defaults.swapChainImageCount, 0u);

    // minImageCount < 3 requests minImageCount + 1, clamped by maxImageCount when non-zero.
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 1, 0), 2u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 1, 1), 1u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 1, 3), 2u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 2, 0), 3u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 2, 2), 2u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 2, 3), 3u);

    // minImageCount >= 3 stays at minImageCount rather than allocating an extra 4th+ buffer.
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 3, 0), 3u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 3, 4), 3u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 3, 8), 3u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 4, 0), 4u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(0, 4, 6), 4u);
}

TEST(VulkanSwapChainImageCountTest, ExplicitOverrideClampedToSurfaceRange) {
    // Explicit override honored when within [minImageCount, maxImageCount].
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(4, 3, 0), 4u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(4, 3, 6), 4u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(2, 2, 4), 2u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(3, 1, 0), 3u);

    // Clamped up to minImageCount when below minimum.
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(1, 3, 5), 3u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(2, 3, 0), 3u);

    // Clamped down to maxImageCount (not dropped to minImageCount) when above maximum.
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(6, 2, 4), 4u);
    EXPECT_EQ(VulkanPlatformSurfaceSwapChain::selectSwapChainImageCount(5, 2, 3), 3u);
}

TEST(VulkanSwapChainLayoutTest, FitsHandleAllocatorBucket) {
    // HandleAllocatorVK largest bucket is 312 bytes.
    EXPECT_LE(sizeof(VulkanSwapChain), 312u);
}

class VulkanSwapChainMemoryTest : public BackendTest {
protected:
    static RenderPassParams makePass(TargetBufferFlags clear, TargetBufferFlags discardStart,
            TargetBufferFlags discardEnd, math::double4 clearColor = { 0.0, 0.0, 0.0, 1.0 }) {
        RenderPassParams params = {};
        params.flags.clear = clear;
        params.flags.discardStart = discardStart;
        params.flags.discardEnd = discardEnd;
        params.clearColor = clearColor;
        params.clearDepth = 1.0;
        params.clearStencil = 0;
        params.viewport = { 0, 0, kSize, kSize };
        return params;
    }
};

// Verifies surface swapchain creation applies the capped default image count heuristic, honors
// Customization::swapChainImageCount overrides, and propagates SWAP_CHAIN_CONFIG_READABLE to
// SwapChainBundle and depth image usage flags.
TEST_F(VulkanSwapChainMemoryTest, SurfaceSwapChainAppliesImageCountAndFlags) {
    SKIP_IF_NOT(Backend::VULKAN, "Surface swapchain memory test is Vulkan-specific");

    flushAndWait();

    auto* platform = static_cast<VulkanPlatform*>(getPlatform());
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VulkanContext const& context = VulkanSwapChainMemoryTestPeer::getContext(vkDriver);

    HookState hook;
    hook.origCreateImage = bluevk::vkCreateImage;
    hook.fakeSurfaceCaps = {
        .minImageCount = 3,
        .maxImageCount = 6,
        .currentExtent = { kSize, kSize },
        .minImageExtent = { kSize, kSize },
        .maxImageExtent = { kSize, kSize },
        .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    gHook = &hook;

    ScopedBlueVkHook const hCaps(bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR,
            fakeGetSurfaceCapabilities);
    ScopedBlueVkHook const hFormats(bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR,
            fakeGetSurfaceFormats);
    ScopedBlueVkHook const hModes(bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR,
            fakeGetSurfacePresentModes);
    ScopedBlueVkHook const hCreateSw(bluevk::vkCreateSwapchainKHR, fakeCreateSwapchain);
    ScopedBlueVkHook const hGetImgs(bluevk::vkGetSwapchainImagesKHR, fakeGetSwapchainImages);
    ScopedBlueVkHook const hDestroySw(bluevk::vkDestroySwapchainKHR, fakeDestroySwapchain);
    ScopedBlueVkHook const hDestroySurf(bluevk::vkDestroySurfaceKHR, fakeDestroySurface);
    ScopedBlueVkHook const hCreateImg(bluevk::vkCreateImage, hookedCreateImage);

    VkSurfaceKHR const fakeSurface = makeFakeVkHandle<VkSurfaceKHR>(0x3001);

    // 1. Default desiredImageCount (0) with minImageCount=3 caps at 3 images and creates a
    // non-readable depth image without transfer flags.
    {
        hook.createdImages.clear();
        hook.swapchainCreated = false;
        VulkanPlatformSurfaceSwapChain sw(context, platform->getPhysicalDevice(),
                platform->getDevice(), platform->getGraphicsQueue(), platform->getInstance(),
                fakeSurface, { kSize, kSize }, nullptr, /*flags=*/0, /*desiredImageCount=*/0);
        EXPECT_TRUE(hook.swapchainCreated);
        EXPECT_EQ(hook.lastSwapchainMinImageCount, 3u);

        auto const bundle = sw.getSwapChainBundle();
        EXPECT_EQ(bundle.colors.size(), 3u);
        EXPECT_FALSE(bundle.isReadable);
        ASSERT_EQ(hook.createdImages.size(), 1u);
        EXPECT_EQ(hook.createdImages[0].image, bundle.depth);
        EXPECT_TRUE(hook.createdImages[0].usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        EXPECT_FALSE(hook.createdImages[0].usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        EXPECT_FALSE(hook.createdImages[0].usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    }

    // 2. Explicit desiredImageCount=4 with SWAP_CHAIN_CONFIG_READABLE requests 4 images and adds
    // TRANSFER_SRC to depth while excluding TRANSIENT_ATTACHMENT.
    {
        hook.createdImages.clear();
        hook.swapchainCreated = false;
        VulkanPlatformSurfaceSwapChain sw(context, platform->getPhysicalDevice(),
                platform->getDevice(), platform->getGraphicsQueue(), platform->getInstance(),
                fakeSurface, { kSize, kSize }, nullptr, backend::SWAP_CHAIN_CONFIG_READABLE,
                /*desiredImageCount=*/4);
        EXPECT_TRUE(hook.swapchainCreated);
        EXPECT_EQ(hook.lastSwapchainMinImageCount, 4u);

        auto const bundle = sw.getSwapChainBundle();
        EXPECT_EQ(bundle.colors.size(), 4u);
        EXPECT_TRUE(bundle.isReadable);
        EXPECT_FALSE(bundle.isDepthTransient);
        ASSERT_EQ(hook.createdImages.size(), 1u);
        EXPECT_EQ(hook.createdImages[0].image, bundle.depth);
        EXPECT_TRUE(hook.createdImages[0].usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        EXPECT_TRUE(hook.createdImages[0].usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        EXPECT_FALSE(hook.createdImages[0].usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
    }

    // 3. Explicit desiredImageCount=8 clamps to maxImageCount=6.
    {
        hook.createdImages.clear();
        hook.swapchainCreated = false;
        VulkanPlatformSurfaceSwapChain sw(context, platform->getPhysicalDevice(),
                platform->getDevice(), platform->getGraphicsQueue(), platform->getInstance(),
                fakeSurface, { kSize, kSize }, nullptr, /*flags=*/0, /*desiredImageCount=*/8);
        EXPECT_TRUE(hook.swapchainCreated);
        EXPECT_EQ(hook.lastSwapchainMinImageCount, 6u);
    }

    gHook = nullptr;
}

// Verifies VulkanPlatform::createSwapChain() forwards Customization::swapChainImageCount to
// VulkanPlatformSurfaceSwapChain.
TEST(VulkanSwapChainCustomizationTest, PlatformForwardsSwapChainImageCount) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    class CustomImageCountPlatform final : public VulkanPlatform {
    public:
        explicit CustomImageCountPlatform(uint32_t imageCount, VkSurfaceKHR fakeSurface) noexcept
            : mImageCount(imageCount),
              mFakeSurface(fakeSurface) {}

        Customization getCustomization() const noexcept override {
            Customization c;
            c.swapChainImageCount = mImageCount;
            return c;
        }

    protected:
        ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

        SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
            return { mFakeSurface, VkExtent2D{ kSize, kSize } };
        }

    private:
        uint32_t mImageCount;
        VkSurfaceKHR mFakeSurface;
    };

    VkSurfaceKHR const fakeSurface = makeFakeVkHandle<VkSurfaceKHR>(0x3002);
    CustomImageCountPlatform customPlatform(/*imageCount=*/4, fakeSurface);
    Platform::DriverConfig const driverConfig;
    Driver* const driver = customPlatform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    HookState hook;
    hook.fakeSurfaceCaps = {
        .minImageCount = 3,
        .maxImageCount = 6,
        .currentExtent = { kSize, kSize },
        .minImageExtent = { kSize, kSize },
        .maxImageExtent = { kSize, kSize },
        .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    gHook = &hook;

    {
        ScopedBlueVkHook const hCaps(bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR,
                fakeGetSurfaceCapabilities);
        ScopedBlueVkHook const hFormats(bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR,
                fakeGetSurfaceFormats);
        ScopedBlueVkHook const hModes(bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR,
                fakeGetSurfacePresentModes);
        ScopedBlueVkHook const hCreateSw(bluevk::vkCreateSwapchainKHR, fakeCreateSwapchain);
        ScopedBlueVkHook const hGetImgs(bluevk::vkGetSwapchainImagesKHR, fakeGetSwapchainImages);
        ScopedBlueVkHook const hDestroySw(bluevk::vkDestroySwapchainKHR, fakeDestroySwapchain);
        ScopedBlueVkHook const hDestroySurf(bluevk::vkDestroySurfaceKHR, fakeDestroySurface);

        int dummyWindow = 0;
        VulkanPlatform::SwapChainPtr const sw = customPlatform.createSwapChain(&dummyWindow, 0);
        ASSERT_NE(sw, nullptr);
        EXPECT_TRUE(hook.swapchainCreated);
        EXPECT_EQ(hook.lastSwapchainMinImageCount, 4u);
        customPlatform.destroy(sw);
        EXPECT_TRUE(hook.swapchainDestroyed);
        EXPECT_TRUE(hook.surfaceDestroyed);
    }

    gHook = nullptr;
    driver->terminate();
    delete driver;
}

// Verifies headless swapchains allocate a single color image, emit explicit WAW barriers on
// reused color and depth attachments across back-to-back frames without intermediate finish() or
// readPixels(), and produce accurate final pixel output.
TEST_F(VulkanSwapChainMemoryTest, HeadlessIsSingleBufferedAndEmitsWawBarriers) {
    SKIP_IF_NOT(Backend::VULKAN, "Headless swapchain WAW barrier test is Vulkan-specific");

    EXPECT_EQ(VulkanPlatformHeadlessSwapChain::HEADLESS_SWAPCHAIN_SIZE, 1u);

    flushAndWait();

    DriverApi& api = getDriverApi();

    HookState hook;
    hook.origCreateImage = bluevk::vkCreateImage;
    hook.origDestroyImage = bluevk::vkDestroyImage;
    hook.origCmdPipelineBarrier = bluevk::vkCmdPipelineBarrier;
    gHook = &hook;

    VkImage colorImage = VK_NULL_HANDLE;
    VkImage depthImage = VK_NULL_HANDLE;
    Handle<HwSwapChain> swapChain;
    {
        ScopedBlueVkHook const hCreateImg(bluevk::vkCreateImage, hookedCreateImage);
        ScopedBlueVkHook const hDestroyImg(bluevk::vkDestroyImage, hookedDestroyImage);
        swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, 0));
        flushAndWait();
    }

    // Count surviving color and depth images (excluding any destroyed transient-fallback attempts).
    uint32_t survivingColorCount = 0;
    uint32_t survivingDepthCount = 0;
    for (ImageCreateRecord const& rec : hook.createdImages) {
        bool const destroyed = std::find(hook.destroyedImages.begin(), hook.destroyedImages.end(),
                                       rec.image) != hook.destroyedImages.end();
        if (destroyed) {
            continue;
        }
        if (fvkutils::isVkDepthFormat(rec.format) || fvkutils::isVkStencilFormat(rec.format)) {
            ++survivingDepthCount;
            depthImage = rec.image;
            EXPECT_TRUE(rec.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
            EXPECT_FALSE(rec.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            EXPECT_FALSE(rec.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        } else {
            ++survivingColorCount;
            colorImage = rec.image;
            EXPECT_TRUE(rec.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            EXPECT_TRUE(rec.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            EXPECT_TRUE(rec.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        }
    }
    EXPECT_EQ(survivingColorCount, 1u);
    EXPECT_EQ(survivingDepthCount, 1u);
    ASSERT_NE(colorImage, VK_NULL_HANDLE);
    ASSERT_NE(depthImage, VK_NULL_HANDLE);

    api.makeCurrent(swapChain, swapChain);
    Handle<HwRenderTarget> const defaultRT = addCleanup(api.createDefaultRenderTarget());
    flushAndWait();

    // Render 4 consecutive frames without intermediate finish() or readPixels().
    constexpr uint32_t kFrameCount = 4;
    math::double4 const kColors[kFrameCount] = {
        { 1.0, 0.0, 0.0, 1.0 },
        { 0.0, 1.0, 0.0, 1.0 },
        { 0.0, 0.0, 1.0, 1.0 },
        { 1.0, 1.0, 0.0, 1.0 },
    };

    {
        ScopedBlueVkHook const hBarrier(bluevk::vkCmdPipelineBarrier, hookedCmdPipelineBarrier);
        for (uint32_t f = 0; f < kFrameCount; ++f) {
            api.makeCurrent(swapChain, swapChain);
            RenderFrame frame(api);
            auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                    TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                    kColors[f]);
            api.beginRenderPass(defaultRT, pass);
            api.endRenderPass();
            api.commit(swapChain);
        }
        flushAndWait();
    }

    uint32_t colorInitTransitions = 0;
    uint32_t colorWawBarriers = 0;
    uint32_t depthInitTransitions = 0;
    uint32_t depthWawBarriers = 0;
    for (PipelineBarrierRecord const& b : hook.imageBarriers) {
        if (b.image == colorImage) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                ++colorInitTransitions;
            } else if (b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                EXPECT_EQ(b.srcStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                EXPECT_EQ(b.dstStageMask, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                EXPECT_EQ(b.srcAccessMask, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                EXPECT_EQ(b.dstAccessMask,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                ++colorWawBarriers;
            }
        } else if (b.image == depthImage) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                ++depthInitTransitions;
            } else if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                EXPECT_EQ(b.srcStageMask,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
                EXPECT_EQ(b.dstStageMask,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
                EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                EXPECT_EQ(b.dstAccessMask,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                ++depthWawBarriers;
            }
        }
    }

    // Frame 0 performs initial UNDEFINED -> attachment transitions; frames 1..3 emit WAW barriers.
    EXPECT_EQ(colorInitTransitions, 1u);
    EXPECT_EQ(colorWawBarriers, kFrameCount - 1);
    EXPECT_EQ(depthInitTransitions, 1u);
    EXPECT_EQ(depthWawBarriers, kFrameCount - 1);

    // Read back the color image and confirm the final frame's yellow clear (255, 255, 0, 255).
    std::vector<uint8_t> pixels(kSize * kSize * 4, 0);
    bool readDone = false;
    {
        api.makeCurrent(swapChain, swapChain);
        RenderFrame frame(api);
        auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                kColors[kFrameCount - 1]);
        api.beginRenderPass(defaultRT, pass);
        api.endRenderPass();

        PixelBufferDescriptor desc(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
        api.readPixels(defaultRT, 0, 0, kSize, kSize, std::move(desc));
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    EXPECT_EQ(pixels[0], 255u);
    EXPECT_EQ(pixels[1], 255u);
    EXPECT_EQ(pixels[2], 0u);
    EXPECT_EQ(pixels[3], 255u);

    gHook = nullptr;
}

// Verifies that desktop swapchain render passes emit STORE_OP_DONT_CARE for non-readable
// swapchain depth/stencil attachments even when RenderPassParams::flags.discardEnd is NONE, while
// SWAP_CHAIN_CONFIG_READABLE preserves STORE_OP_STORE.
TEST_F(VulkanSwapChainMemoryTest, SwapChainDepthStoreOpMatchesReadability) {
    SKIP_IF_NOT(Backend::VULKAN, "RenderPass storeOp inspection is Vulkan-specific");

    flushAndWait();
    DriverApi& api = getDriverApi();

    HookState hook;
    hook.origCreateRenderPass = bluevk::vkCreateRenderPass;
    gHook = &hook;

    auto defaultRT = addCleanup(api.createDefaultRenderTarget());

    auto runWithFlags = [&](uint64_t const flags, VkAttachmentStoreOp const expectedDepthStore,
                                bool const expectStencil,
                                VkAttachmentStoreOp const expectedStencilStore) {
        auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, flags));
        api.makeCurrent(swapChain, swapChain);
        flushAndWait();

        hook.createdRenderPasses.clear();
        {
            ScopedBlueVkHook const hRp(bluevk::vkCreateRenderPass, hookedCreateRenderPass);
            RenderFrame frame(api);
            // Explicitly pass discardEnd = NONE to verify VulkanDriver overrides it for
            // non-readable swapchains and preserves it for readable swapchains.
            auto const pass = makePass(
                    TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH |
                            (expectStencil ? TargetBufferFlags::STENCIL : TargetBufferFlags::NONE),
                    TargetBufferFlags::ALL, TargetBufferFlags::NONE);
            api.beginRenderPass(defaultRT, pass);
            api.endRenderPass();
            api.commit(swapChain);
            flushAndWait();
        }

        ASSERT_FALSE(hook.createdRenderPasses.empty());
        RenderPassCreateRecord const& rec = hook.createdRenderPasses.back();
        EXPECT_TRUE(rec.hasDepth);
        EXPECT_EQ(rec.depthStoreOp, expectedDepthStore);
        if (expectStencil) {
            EXPECT_TRUE(rec.hasStencil);
            EXPECT_EQ(rec.stencilStoreOp, expectedStencilStore);
        }
    };

    runWithFlags(/*flags=*/0, VK_ATTACHMENT_STORE_OP_DONT_CARE, /*expectStencil=*/false,
            VK_ATTACHMENT_STORE_OP_DONT_CARE);
    runWithFlags(backend::SWAP_CHAIN_HAS_STENCIL_BUFFER, VK_ATTACHMENT_STORE_OP_DONT_CARE,
            /*expectStencil=*/true, VK_ATTACHMENT_STORE_OP_DONT_CARE);
    runWithFlags(backend::SWAP_CHAIN_CONFIG_READABLE | backend::SWAP_CHAIN_HAS_STENCIL_BUFFER,
            VK_ATTACHMENT_STORE_OP_STORE, /*expectStencil=*/true, VK_ATTACHMENT_STORE_OP_STORE);

    gHook = nullptr;
}

// Verifies end-to-end depth readback from the default render target when SWAP_CHAIN_CONFIG_READABLE
// is set on the swapchain.
TEST_F(VulkanSwapChainMemoryTest, ReadableDefaultRenderTargetDepthReadback) {
    SKIP_IF_NOT(Backend::VULKAN, "Readable swapchain depth readback test is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(
            kSize, kSize, backend::SWAP_CHAIN_CONFIG_READABLE));
    api.makeCurrent(swapChain, swapChain);
    auto defaultRT = addCleanup(api.createDefaultRenderTarget());

    Shader shader(api, *mCleanup, ShaderConfig{
            .vertexShader = kCenterDepthVertexShader,
            .fragmentShader = kSolidGreenFragmentShader,
            .uniforms = {},
    });
    TrianglePrimitive triangle(api);

    PipelineState ps = getColorWritePipelineState();
    ps.rasterState.culling = CullingMode::NONE;
    ps.rasterState.depthWrite = true;
    ps.rasterState.depthFunc = RasterState::DepthFunc::L;
    shader.addProgramToPipelineState(ps);
    ps.primitiveType = PrimitiveType::TRIANGLES;
    ps.vertexBufferInfo = triangle.getVertexBufferInfo();

    std::vector<float> depthValues(kSize * kSize, -1.0f);
    bool readDone = false;
    {
        RenderFrame frame(api);
        auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                { 0.0, 0.0, 0.0, 1.0 });
        api.beginRenderPass(defaultRT, pass);
        api.bindPipeline(ps);
        api.bindRenderPrimitive(triangle.getRenderPrimitive());
        api.draw2(0, 3, 1);
        api.endRenderPass();

        PixelBufferDescriptor desc(depthValues.data(), depthValues.size() * sizeof(float),
                PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; }, &readDone);
        api.readPixels(defaultRT, 0, 0, kSize, kSize, std::move(desc));
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(readDone);
    // Corner pixel (0, 0) was cleared to 1.0 and untouched by the triangle.
    EXPECT_NEAR(depthValues[0], 1.0f, 1e-4f);
    // Center pixel (kSize/2, kSize/2) was written by the triangle at z = 0.25.
    EXPECT_NEAR(depthValues[(kSize / 2) * kSize + (kSize / 2)], 0.25f, 1e-4f);
}

// Simulates a device exposing VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT and verifies:
//   1. Non-readable swapchain depth uses TRANSIENT_ATTACHMENT + LAZILY_ALLOCATED memory.
//   2. When the depth format's memoryTypeBits excludes the lazy memory type, allocation falls back
//      safely to non-transient DEVICE_LOCAL memory and clears bundle.isDepthTransient.
//   3. Readable swapchain depth skips TRANSIENT_ATTACHMENT and sets TRANSFER_SRC_BIT.
//   4. VulkanTexture's allowTransient flag matches bundle.isDepthTransient, and VulkanReadPixels
//      rejects transient attachments via precondition check.
TEST_F(VulkanSwapChainMemoryTest, TransientDepthWithLazyMemoryAndFallback) {
    SKIP_IF_NOT(Backend::VULKAN, "Transient lazy-memory depth test is Vulkan-specific");

    flushAndWait();

    auto* platform = static_cast<VulkanPlatform*>(getPlatform());
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    VulkanContext const& realContext = VulkanSwapChainMemoryTestPeer::getContext(vkDriver);

    uint32_t deviceLocalType = VK_MAX_MEMORY_TYPES;
    uint32_t lazyType = VK_MAX_MEMORY_TYPES;
    VulkanContext const lazyContext = VulkanSwapChainMemoryTestPeer::makeLazyMemoryContext(
            realContext, deviceLocalType, lazyType);
    ASSERT_TRUE(lazyContext.isLazilyAllocatedMemorySupported());

    HookState hook;
    hook.origCreateImage = bluevk::vkCreateImage;
    hook.origDestroyImage = bluevk::vkDestroyImage;
    hook.origGetImageMemoryRequirements = bluevk::vkGetImageMemoryRequirements;
    hook.origAllocateMemory = bluevk::vkAllocateMemory;
    hook.simulateLazyMemory = true;
    hook.syntheticLazyTypeIndex = lazyType;
    hook.fallbackDeviceLocalTypeIndex = deviceLocalType;
    gHook = &hook;

    ScopedBlueVkHook const hCreateImg(bluevk::vkCreateImage, hookedCreateImage);
    ScopedBlueVkHook const hDestroyImg(bluevk::vkDestroyImage, hookedDestroyImage);
    ScopedBlueVkHook const hMemReqs(bluevk::vkGetImageMemoryRequirements,
            hookedGetImageMemoryRequirements);
    ScopedBlueVkHook const hAllocMem(bluevk::vkAllocateMemory, hookedAllocateMemory);

    // 1. Lazy memory supported and compatible with depth format -> transient depth + lazy memory.
    {
        hook.createdImages.clear();
        hook.destroyedImages.clear();
        hook.allocatedMemoryTypes.clear();
        hook.allowLazyForDepth = true;

        VulkanPlatformHeadlessSwapChain sw(lazyContext, platform->getDevice(),
                platform->getGraphicsQueue(), { kSize, kSize }, /*flags=*/0);
        auto const bundle = sw.getSwapChainBundle();
        EXPECT_FALSE(bundle.isReadable);
        EXPECT_TRUE(bundle.isDepthTransient);
        ASSERT_EQ(hook.createdImages.size(), 2u);
        EXPECT_EQ(hook.createdImages[1].image, bundle.depth);
        EXPECT_EQ(hook.createdImages[1].usage,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
        EXPECT_TRUE(hook.destroyedImages.empty());
        ASSERT_EQ(hook.allocatedMemoryTypes.size(), 2u);
        EXPECT_EQ(hook.allocatedMemoryTypes[1], lazyType);

        // Wrap in VulkanTexture with allowTransient = bundle.isDepthTransient (true) and confirm
        // isTransientAttachment() is true, and VulkanReadPixels rejects reading it back.
        auto transientTex = fvkmemory::resource_ptr<VulkanTexture>::construct(
                VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver), lazyContext,
                platform->getDevice(), VulkanSwapChainMemoryTestPeer::getAllocator(vkDriver),
                VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver),
                VulkanSwapChainMemoryTestPeer::getCommands(vkDriver), bundle.depth, VK_NULL_HANDLE,
                bundle.depthFormat, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                Platform::ExternalImageHandle(), /*levels=*/1, /*samples=*/1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT,
                VulkanSwapChainMemoryTestPeer::getStagePool(vkDriver),
                /*stagingBufferSize=*/0, /*stagingLogicalWidth=*/0, /*stagingLogicalHeight=*/0,
                /*allowTransient=*/bundle.isDepthTransient);
        ASSERT_TRUE(transientTex->isTransientAttachment());

#ifdef __EXCEPTIONS
        std::vector<float> dummy(kSize * kSize, 0.0f);
        PixelBufferDescriptor desc(dummy.data(), dummy.size() * sizeof(float),
                PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT);
        EXPECT_THROW(
                VulkanSwapChainMemoryTestPeer::getReadPixels(vkDriver).run(
                        transientTex, 0, 0, 0, 0, kSize, kSize, std::move(desc)),
                utils::PreconditionPanic);
#endif
        transientTex = {};
        VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver)->gc();
    }

    // 2. Lazy memory unsupported for this depth format -> fallback destroys transient image and
    // recreates non-transient depth image on DEVICE_LOCAL memory.
    {
        hook.createdImages.clear();
        hook.destroyedImages.clear();
        hook.allocatedMemoryTypes.clear();
        hook.allowLazyForDepth = false;

        VulkanPlatformHeadlessSwapChain sw(lazyContext, platform->getDevice(),
                platform->getGraphicsQueue(), { kSize, kSize }, /*flags=*/0);
        auto const bundle = sw.getSwapChainBundle();
        EXPECT_FALSE(bundle.isReadable);
        EXPECT_FALSE(bundle.isDepthTransient);

        // 1 color + 1 failed transient depth + 1 fallback non-transient depth = 3 createImage calls.
        ASSERT_EQ(hook.createdImages.size(), 3u);
        EXPECT_EQ(hook.createdImages[1].usage,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                        VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT);
        EXPECT_EQ(hook.createdImages[2].image, bundle.depth);
        EXPECT_EQ(hook.createdImages[2].usage, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        ASSERT_EQ(hook.destroyedImages.size(), 1u);
        EXPECT_EQ(hook.destroyedImages[0], hook.createdImages[1].image);
        ASSERT_EQ(hook.allocatedMemoryTypes.size(), 2u);
        EXPECT_NE(hook.allocatedMemoryTypes[1], lazyType);

        // Wrapping with allowTransient = bundle.isDepthTransient (false) keeps
        // isTransientAttachment() false even though lazyContext supports lazy memory.
        auto fallbackTex = fvkmemory::resource_ptr<VulkanTexture>::construct(
                VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver), lazyContext,
                platform->getDevice(), VulkanSwapChainMemoryTestPeer::getAllocator(vkDriver),
                VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver),
                VulkanSwapChainMemoryTestPeer::getCommands(vkDriver), bundle.depth, VK_NULL_HANDLE,
                bundle.depthFormat, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE,
                Platform::ExternalImageHandle(), /*levels=*/1, /*samples=*/1, kSize, kSize, 1,
                TextureUsage::DEPTH_ATTACHMENT,
                VulkanSwapChainMemoryTestPeer::getStagePool(vkDriver),
                /*stagingBufferSize=*/0, /*stagingLogicalWidth=*/0, /*stagingLogicalHeight=*/0,
                /*allowTransient=*/bundle.isDepthTransient);
        EXPECT_FALSE(fallbackTex->isTransientAttachment());
        fallbackTex = {};
        VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver)->gc();
    }

    // 3. SWAP_CHAIN_CONFIG_READABLE bypasses transient attachment and adds TRANSFER_SRC_BIT.
    {
        hook.createdImages.clear();
        hook.destroyedImages.clear();
        hook.allocatedMemoryTypes.clear();
        hook.allowLazyForDepth = true;

        VulkanPlatformHeadlessSwapChain sw(lazyContext, platform->getDevice(),
                platform->getGraphicsQueue(), { kSize, kSize },
                backend::SWAP_CHAIN_CONFIG_READABLE);
        auto const bundle = sw.getSwapChainBundle();
        EXPECT_TRUE(bundle.isReadable);
        EXPECT_FALSE(bundle.isDepthTransient);
        ASSERT_EQ(hook.createdImages.size(), 2u);
        EXPECT_EQ(hook.createdImages[1].image, bundle.depth);
        EXPECT_EQ(hook.createdImages[1].usage,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        EXPECT_TRUE(hook.destroyedImages.empty());
        ASSERT_EQ(hook.allocatedMemoryTypes.size(), 2u);
        EXPECT_NE(hook.allocatedMemoryTypes[1], lazyType);
    }

    gHook = nullptr;
}

// Verifies that reading depth from the default render target on a non-readable swapchain is
// rejected cleanly on desktop (where depth is non-transient but lacks TRANSFER_SRC and is
// discarded), while ordinary color readPixels on the same swapchain still succeeds.
TEST_F(VulkanSwapChainMemoryTest, NonReadableDesktopDepthReadbackRejected) {
    SKIP_IF_NOT(Backend::VULKAN, "Non-readable swapchain depth readback check is Vulkan-specific");

    DriverApi& api = getDriverApi();
    auto swapChain = addCleanup(api.createSwapChainHeadless(kSize, kSize, /*flags=*/0));
    api.makeCurrent(swapChain, swapChain);
    auto defaultRT = addCleanup(api.createDefaultRenderTarget());

    {
        RenderFrame frame(api);
        auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                { 0.0, 1.0, 0.0, 1.0 });
        api.beginRenderPass(defaultRT, pass);
        api.endRenderPass();
        api.commit(swapChain);
    }
    flushAndWait();

    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    HookState hook;
    hook.origCmdCopyImageToBuffer = bluevk::vkCmdCopyImageToBuffer;
    gHook = &hook;

#ifdef __EXCEPTIONS
    {
        ScopedBlueVkHook const hCopy(bluevk::vkCmdCopyImageToBuffer, hookedCmdCopyImageToBuffer);
        std::vector<float> depthBuf(kSize * kSize, -1.0f);

        // 1. Reject via VulkanDriver::readPixels() (dispatched through CommandStream) before any
        // transition or copy.
        constexpr size_t kSmallCmdBuf = 256 * 1024;
        CommandBufferQueue localQueue(kSmallCmdBuf, 3 * kSmallCmdBuf, false);
        CommandStream localApi(getDriver(), localQueue.getCircularBuffer());
        PixelBufferDescriptor desc1(depthBuf.data(), depthBuf.size() * sizeof(float),
                PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT);
        localApi.readPixels(defaultRT, 0, 0, kSize, kSize, std::move(desc1));
        localQueue.flush();
        auto const slices = localQueue.waitForCommands();
        EXPECT_THROW(
                {
                    for (auto const& slice : slices) {
                        if (slice.begin) {
                            try {
                                localApi.execute(slice.begin);
                            } catch (...) {
                                localQueue.releaseBuffer(slice);
                                throw;
                            }
                            localQueue.releaseBuffer(slice);
                        }
                    }
                },
                utils::PreconditionPanic);
        EXPECT_EQ(hook.copyImageToBufferCount, 0u);

        // 2. Reject via VulkanReadPixels::run(VulkanRenderTarget) directly too.
        PixelBufferDescriptor desc2(depthBuf.data(), depthBuf.size() * sizeof(float),
                PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT);
        auto rtPtr = VulkanSwapChainMemoryTestPeer::getDefaultRenderTarget(vkDriver);
        EXPECT_THROW(
                VulkanSwapChainMemoryTestPeer::getReadPixels(vkDriver).run(
                        rtPtr, 0, 0, kSize, kSize, std::move(desc2)),
                utils::PreconditionPanic);
        EXPECT_EQ(hook.copyImageToBufferCount, 0u);
    }
#endif

    // 3. Ordinary color readPixels on the same flags=0 swapchain still succeeds.
    std::vector<uint8_t> colorPixels(kSize * kSize * 4, 0);
    bool colorReadDone = false;
    {
        api.makeCurrent(swapChain, swapChain);
        RenderFrame frame(api);
        auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                { 0.0, 1.0, 0.0, 1.0 });
        api.beginRenderPass(defaultRT, pass);
        api.endRenderPass();

        PixelBufferDescriptor desc(colorPixels.data(), colorPixels.size(), PixelDataFormat::RGBA,
                PixelDataType::UBYTE,
                [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                &colorReadDone);
        api.readPixels(defaultRT, 0, 0, kSize, kSize, std::move(desc));
        api.commit(swapChain);
    }
    flushAndWait();

    ASSERT_TRUE(colorReadDone);
    EXPECT_EQ(colorPixels[0], 0u);
    EXPECT_EQ(colorPixels[1], 255u);
    EXPECT_EQ(colorPixels[2], 0u);
    EXPECT_EQ(colorPixels[3], 255u);

    gHook = nullptr;
}

// Verifies depth readback normalization when the swapchain uses a 24-bit depth format
// (VK_FORMAT_X8_D24_UNORM_PACK32 and VK_FORMAT_D24_UNORM_S8_UINT).
TEST_F(VulkanSwapChainMemoryTest, ReadableDefaultRenderTargetDepth24Readback) {
    SKIP_IF_NOT(Backend::VULKAN, "D24 depth readback test is Vulkan-specific");

    auto* platform = static_cast<VulkanPlatform*>(getPlatform());
    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    DriverApi& api = getDriverApi();

    auto defaultRT = addCleanup(api.createDefaultRenderTarget());

    auto testD24Format = [&](VkFormat const d24Format, uint64_t const extraFlags) -> bool {
        VkFormatProperties props = {};
        bluevk::vkGetPhysicalDeviceFormatProperties(
                platform->getPhysicalDevice(), d24Format, &props);
        if ((props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0) {
            return false;
        }

        flushAndWait();
        Handle<HwSwapChain> swapChain;
        {
            VulkanSwapChainMemoryTestPeer::ScopedDepthFormatsOverride const fmtOverride(
                    VulkanSwapChainMemoryTestPeer::getContext(vkDriver), d24Format);
            swapChain = addCleanup(api.createSwapChainHeadless(
                    kSize, kSize, backend::SWAP_CHAIN_CONFIG_READABLE | extraFlags));
            flushAndWait();
        }
        api.makeCurrent(swapChain, swapChain);

        Shader shader(api, *mCleanup, ShaderConfig{
                .vertexShader = kCenterDepthVertexShader,
                .fragmentShader = kSolidGreenFragmentShader,
                .uniforms = {},
        });
        TrianglePrimitive triangle(api);

        PipelineState ps = getColorWritePipelineState();
        ps.rasterState.culling = CullingMode::NONE;
        ps.rasterState.depthWrite = true;
        ps.rasterState.depthFunc = RasterState::DepthFunc::L;
        shader.addProgramToPipelineState(ps);
        ps.primitiveType = PrimitiveType::TRIANGLES;
        ps.vertexBufferInfo = triangle.getVertexBufferInfo();

        std::vector<float> depthValues(kSize * kSize, -1.0f);
        bool readDone = false;
        {
            RenderFrame frame(api);
            auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                    TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE);
            api.beginRenderPass(defaultRT, pass);
            api.bindPipeline(ps);
            api.bindRenderPrimitive(triangle.getRenderPrimitive());
            api.draw2(0, 3, 1);
            api.endRenderPass();

            PixelBufferDescriptor desc(depthValues.data(), depthValues.size() * sizeof(float),
                    PixelDataFormat::DEPTH_COMPONENT, PixelDataType::FLOAT,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDone);
            api.readPixels(defaultRT, 0, 0, kSize, kSize, std::move(desc));
            api.commit(swapChain);
        }
        flushAndWait();

        EXPECT_TRUE(readDone);
        // Must normalize by 2^24 - 1 (1.0 and 0.25), not by UINT32_MAX (which gives 1/256 scale).
        EXPECT_NEAR(depthValues[0], 1.0f, 1e-4f);
        EXPECT_NEAR(depthValues[(kSize / 2) * kSize + (kSize / 2)], 0.25f, 1e-4f);
        return true;
    };

    bool const testedX8D24 = testD24Format(VK_FORMAT_X8_D24_UNORM_PACK32, 0);
    bool const testedD24S8 =
            testD24Format(VK_FORMAT_D24_UNORM_S8_UINT, backend::SWAP_CHAIN_HAS_STENCIL_BUFFER);
    if (!testedX8D24 && !testedD24S8) {
        GTEST_SKIP() << "Physical device does not support 24-bit depth formats.";
    }
}

// Exercises real VulkanSwapChain::update() under a simulated lazily-allocated-memory context so
// that color non-transience (BLIT_SRC | BLIT_DST), normal transient depth, fallback non-transient
// depth (allowTransient = bundle.isDepthTransient), and readable depth are all verified end-to-end.
TEST_F(VulkanSwapChainMemoryTest, VulkanSwapChainUpdateWithSimulatedLazyMemory) {
    SKIP_IF_NOT(Backend::VULKAN, "VulkanSwapChain::update() lazy-memory test is Vulkan-specific");

    flushAndWait();

    auto& vkDriver = static_cast<VulkanDriver&>(getDriver());
    DriverApi& api = getDriverApi();
    auto defaultRT = addCleanup(api.createDefaultRenderTarget());

    VulkanSwapChainMemoryTestPeer::ScopedLazyMemoryOverride const lazyOverride(
            VulkanSwapChainMemoryTestPeer::getContext(vkDriver));

    HookState hook;
    hook.origCreateImage = bluevk::vkCreateImage;
    hook.origDestroyImage = bluevk::vkDestroyImage;
    hook.origGetImageMemoryRequirements = bluevk::vkGetImageMemoryRequirements;
    hook.origAllocateMemory = bluevk::vkAllocateMemory;
    hook.simulateLazyMemory = true;
    hook.syntheticLazyTypeIndex = lazyOverride.lazyType;
    hook.fallbackDeviceLocalTypeIndex = lazyOverride.deviceLocalType;
    gHook = &hook;

    ScopedBlueVkHook const hCreateImg(bluevk::vkCreateImage, hookedCreateImage);
    ScopedBlueVkHook const hDestroyImg(bluevk::vkDestroyImage, hookedDestroyImage);
    ScopedBlueVkHook const hMemReqs(bluevk::vkGetImageMemoryRequirements,
            hookedGetImageMemoryRequirements);
    ScopedBlueVkHook const hAllocMem(bluevk::vkAllocateMemory, hookedAllocateMemory);

    // 1. Normal lazy-memory swapchain: color must NOT be transient (so color readPixels still
    // works on tilers), while depth IS transient.
    {
        hook.createdImages.clear();
        hook.destroyedImages.clear();
        hook.allowLazyForDepth = true;

        auto swHandle = api.createSwapChainHeadless(kSize, kSize, /*flags=*/0);
        api.makeCurrent(swHandle, swHandle);
        flushAndWait();

        auto sw = VulkanSwapChainMemoryTestPeer::getCurrentSwapChain(vkDriver);
        ASSERT_TRUE(sw);
        EXPECT_FALSE(sw->isReadable());
        ASSERT_TRUE(sw->getCurrentColor());
        ASSERT_TRUE(sw->getDepth());
        EXPECT_FALSE(sw->getCurrentColor()->isTransientAttachment());
        EXPECT_TRUE(sw->getDepth()->isTransientAttachment());

        // Color readPixels must not trip the transient precondition on a tiler.
        std::vector<uint8_t> pixels(kSize * kSize * 4, 0);
        bool readDone = false;
        {
            RenderFrame frame(api);
            auto const pass = makePass(TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH,
                    TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH, TargetBufferFlags::NONE,
                    { 0.0, 0.0, 1.0, 1.0 });
            api.beginRenderPass(defaultRT, pass);
            api.endRenderPass();

            PixelBufferDescriptor desc(pixels.data(), pixels.size(), PixelDataFormat::RGBA,
                    PixelDataType::UBYTE,
                    [](void*, size_t, void* user) { *static_cast<bool*>(user) = true; },
                    &readDone);
            api.readPixels(defaultRT, 0, 0, kSize, kSize, std::move(desc));
            api.commit(swHandle);
        }
        flushAndWait();
        ASSERT_TRUE(readDone);
        EXPECT_EQ(pixels[2], 255u);
        sw = {};
        api.destroySwapChain(swHandle);
        flushAndWait();
    }

    // 2. Fallback when depth format lacks lazy memory: VulkanSwapChain::update() must propagate
    // bundle.isDepthTransient == false so mDepth->isTransientAttachment() is false.
    {
        hook.createdImages.clear();
        hook.destroyedImages.clear();
        hook.allowLazyForDepth = false;

        auto swHandle = api.createSwapChainHeadless(kSize, kSize, /*flags=*/0);
        api.makeCurrent(swHandle, swHandle);
        flushAndWait();

        auto sw = VulkanSwapChainMemoryTestPeer::getCurrentSwapChain(vkDriver);
        ASSERT_TRUE(sw);
        EXPECT_FALSE(sw->isReadable());
        EXPECT_FALSE(sw->getCurrentColor()->isTransientAttachment());
        EXPECT_FALSE(sw->getDepth()->isTransientAttachment());
        EXPECT_EQ(hook.destroyedImages.size(), 1u);
        sw = {};
        api.destroySwapChain(swHandle);
        flushAndWait();
    }

    // 3. Readable swapchain on tiler: neither color nor depth is transient, depth has BLIT_SRC.
    {
        hook.createdImages.clear();
        hook.destroyedImages.clear();
        hook.allowLazyForDepth = true;

        auto swHandle = api.createSwapChainHeadless(
                kSize, kSize, backend::SWAP_CHAIN_CONFIG_READABLE);
        api.makeCurrent(swHandle, swHandle);
        flushAndWait();

        auto sw = VulkanSwapChainMemoryTestPeer::getCurrentSwapChain(vkDriver);
        ASSERT_TRUE(sw);
        EXPECT_TRUE(sw->isReadable());
        EXPECT_FALSE(sw->getCurrentColor()->isTransientAttachment());
        EXPECT_FALSE(sw->getDepth()->isTransientAttachment());
        EXPECT_TRUE(any(sw->getDepth()->usage & TextureUsage::BLIT_SRC));
        sw = {};
        api.destroySwapChain(swHandle);
        flushAndWait();
    }

    gHook = nullptr;
}

// Verifies that non-headless (surface) swapchains also emit the same-layout depth WAW/RAW barrier
// when reusing their shared depth image across frames, while NOT emitting the headless-only color
// WAW barrier (surface color images transition through PRESENT).
TEST(VulkanSwapChainSurfaceBarrierTest, SurfaceSwapChainEmitsDepthWawBarrierOnly) {
    if (BackendTest::sBackend != Backend::VULKAN) {
        GTEST_SKIP() << "This test requires the Vulkan backend.";
    }

    class FakeSurfacePlatform final : public VulkanPlatform {
    public:
        explicit FakeSurfacePlatform(VkSurfaceKHR fakeSurface) noexcept
            : mFakeSurface(fakeSurface) {}

        VkResult acquire(SwapChainPtr, ImageSyncData* outImageSyncData) override {
            outImageSyncData->imageIndex = mNextIndex;
            outImageSyncData->imageReadySemaphore = VK_NULL_HANDLE;
            mNextIndex = (mNextIndex + 1) % 2;
            return VK_SUCCESS;
        }

        VkResult present(SwapChainPtr, uint32_t, VkSemaphore) override {
            return VK_SUCCESS;
        }

        bool hasResized(SwapChainPtr) override {
            return false;
        }

    protected:
        ExtensionSet getSwapchainInstanceExtensions() const override { return {}; }

        SurfaceBundle createVkSurfaceKHR(void*, VkInstance, uint64_t) const noexcept override {
            return { mFakeSurface, VkExtent2D{ kSize, kSize } };
        }

    private:
        VkSurfaceKHR mFakeSurface;
        uint32_t mNextIndex = 0;
    };

    VkSurfaceKHR const fakeSurface = makeFakeVkHandle<VkSurfaceKHR>(0x3003);
    FakeSurfacePlatform platform(fakeSurface);
    Platform::DriverConfig const driverConfig;
    Driver* const driver = platform.createDriver(nullptr, driverConfig);
    ASSERT_NE(driver, nullptr);

    // Allocate 2 real device-local color VkImages so llvmpipe can render into the fake surface
    // swapchain.
    VkDevice const device = platform.getDevice();
    auto& vkDriver = static_cast<VulkanDriver&>(*driver);
    VulkanContext const& ctx = VulkanSwapChainMemoryTestPeer::getContext(vkDriver);

    VkImage realColors[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkDeviceMemory realMemories[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    for (int i = 0; i < 2; ++i) {
        VkImageCreateInfo const info{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = { kSize, kSize, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        };
        ASSERT_EQ(bluevk::vkCreateImage(device, &info, nullptr, &realColors[i]), VK_SUCCESS);
        VkMemoryRequirements reqs = {};
        bluevk::vkGetImageMemoryRequirements(device, realColors[i], &reqs);
        uint32_t const memType =
                ctx.selectMemoryType(reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        ASSERT_LT(memType, VK_MAX_MEMORY_TYPES);
        VkMemoryAllocateInfo const allocInfo{
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = reqs.size,
            .memoryTypeIndex = memType,
        };
        ASSERT_EQ(bluevk::vkAllocateMemory(device, &allocInfo, nullptr, &realMemories[i]),
                VK_SUCCESS);
        ASSERT_EQ(bluevk::vkBindImageMemory(device, realColors[i], realMemories[i], 0),
                VK_SUCCESS);
    }

    HookState hook;
    hook.origCmdPipelineBarrier = bluevk::vkCmdPipelineBarrier;
    hook.fakeSurfaceCaps = {
        .minImageCount = 2,
        .maxImageCount = 2,
        .currentExtent = { kSize, kSize },
        .minImageExtent = { kSize, kSize },
        .maxImageExtent = { kSize, kSize },
        .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    };
    hook.fakeSwapchainImages[0] = realColors[0];
    hook.fakeSwapchainImages[1] = realColors[1];
    gHook = &hook;

    constexpr size_t kMinCmdBuf = 1 * 1024 * 1024;
    CommandBufferQueue queue(kMinCmdBuf, 3 * kMinCmdBuf, false);
    CommandStream api(*driver, queue.getCircularBuffer());

    auto flush = [&]() {
        queue.flush();
        auto const buffers = queue.waitForCommands();
        for (auto const& slice : buffers) {
            if (slice.begin) {
                api.execute(slice.begin);
                queue.releaseBuffer(slice);
            }
        }
    };

    VkImage depthImage = VK_NULL_HANDLE;
    {
        ScopedBlueVkHook const hCaps(bluevk::vkGetPhysicalDeviceSurfaceCapabilitiesKHR,
                fakeGetSurfaceCapabilities);
        ScopedBlueVkHook const hFormats(bluevk::vkGetPhysicalDeviceSurfaceFormatsKHR,
                fakeGetSurfaceFormats);
        ScopedBlueVkHook const hModes(bluevk::vkGetPhysicalDeviceSurfacePresentModesKHR,
                fakeGetSurfacePresentModes);
        ScopedBlueVkHook const hCreateSw(bluevk::vkCreateSwapchainKHR, fakeCreateSwapchain);
        ScopedBlueVkHook const hGetImgs(bluevk::vkGetSwapchainImagesKHR, fakeGetSwapchainImages);
        ScopedBlueVkHook const hDestroySw(bluevk::vkDestroySwapchainKHR, fakeDestroySwapchain);
        ScopedBlueVkHook const hDestroySurf(bluevk::vkDestroySurfaceKHR, fakeDestroySurface);
        ScopedBlueVkHook const hBarrier(bluevk::vkCmdPipelineBarrier, hookedCmdPipelineBarrier);

        int dummyWindow = 0;
        Handle<HwSwapChain> const swHandle = api.createSwapChain(&dummyWindow, /*flags=*/0);
        Handle<HwRenderTarget> const defaultRT = api.createDefaultRenderTarget();
        api.makeCurrent(swHandle, swHandle);
        flush();

        auto sw = VulkanSwapChainMemoryTestPeer::getCurrentSwapChain(vkDriver);
        ASSERT_TRUE(sw);
        EXPECT_FALSE(sw->isHeadless());
        ASSERT_TRUE(sw->getDepth());
        depthImage = sw->getDepth()->getVkImage();
        sw = {};

        RenderPassParams params = {};
        params.flags.clear = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        params.flags.discardStart = TargetBufferFlags::COLOR0 | TargetBufferFlags::DEPTH;
        params.flags.discardEnd = TargetBufferFlags::NONE;
        params.clearColor = { 0.0, 0.5, 1.0, 1.0 };
        params.clearDepth = 1.0;
        params.viewport = { 0, 0, kSize, kSize };

        for (int f = 0; f < 3; ++f) {
            api.makeCurrent(swHandle, swHandle);
            api.beginFrame(0, 0, 0);
            api.beginRenderPass(defaultRT, params);
            api.endRenderPass();
            api.commit(swHandle);
            api.endFrame(0);
        }
        api.finish();
        flush();

        api.destroyRenderTarget(defaultRT);
        api.destroySwapChain(swHandle);
        api.finish();
        flush();
        driver->purge();
        VulkanSwapChainMemoryTestPeer::getResourceManager(vkDriver)->gc();
    }

    uint32_t depthInitTransitions = 0;
    uint32_t depthWawBarriers = 0;
    uint32_t colorWawBarriers = 0;
    for (PipelineBarrierRecord const& b : hook.imageBarriers) {
        if (b.image == depthImage) {
            if (b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                ++depthInitTransitions;
            } else if (b.oldLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
                    b.newLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
                EXPECT_EQ(b.srcStageMask,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
                EXPECT_EQ(b.dstStageMask,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT);
                EXPECT_EQ(b.srcAccessMask, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                EXPECT_EQ(b.dstAccessMask,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                ++depthWawBarriers;
            }
        } else if ((b.image == realColors[0] || b.image == realColors[1]) &&
                b.oldLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL &&
                b.newLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
            ++colorWawBarriers;
        }
    }

    EXPECT_EQ(depthInitTransitions, 1u);
    EXPECT_EQ(depthWawBarriers, 2u);
    EXPECT_EQ(colorWawBarriers, 0u);

    gHook = nullptr;
    for (int i = 0; i < 2; ++i) {
        bluevk::vkDestroyImage(device, realColors[i], nullptr);
        bluevk::vkFreeMemory(device, realMemories[i], nullptr);
    }
    driver->terminate();
    delete driver;
}

} // namespace test
